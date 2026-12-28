#include "runtime/client.h"
#include "codecs/images.h"
#include "codecs/decisions.h"
#include "codecs/endpoint.h"
#include "runtime/request_facts.h"
#include "codecs/batches_internal.h"
#include "runtime/testing.h"
#include "core/native.h"
#include "codecs/messages.h"
#include "codecs/responses.h"
#include "codecs/gemini.h"
#include "codecs/interactions.h"
#include "crypto/crypto.h"
#include "sp/build_config.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#if SP_BUILD_THREADS
#include <thread>
#endif
#include <type_traits>
#include <unordered_map>
#include <iterator>
#include <utility>

namespace sp::runtime::detail {
struct OperationState;
void run_operation(OperationState&) noexcept;
void fire_operation_timer(OperationState&, bool retry);
namespace {
bool prior_attempt_proves_no_usage(const Failure& failed) noexcept {
  const auto& attempt = failed.error.attempt;
  const auto& usage = failed.partial.usage;
  const auto& cost = usage.provider_cost;
  return failed.error.retry_safety == RetrySafety::NotSent &&
      !attempt.request_may_have_left && attempt.request_body_bytes == 0 &&
      !attempt.response_head_seen && attempt.transport_internal_resends == 0 &&
      failed.partial.messages.empty() && !failed.partial.stop && !failed.partial.wire_envelope &&
      failed.partial.raw_events.empty() && usage.stage == UsageStage::Missing &&
      usage.quality == UsageQuality::Consistent && !usage.input_total && !usage.output_total &&
      !usage.total && !usage.provider_reported_total && !usage.input_uncached &&
      !usage.cache_read && !usage.cache_write && !usage.reasoning && usage.extra.empty() && usage.conflicts.empty() &&
      !cost.total && !cost.upstream_total && !cost.upstream_input && !cost.upstream_output &&
      !cost.is_byok && cost.byok_status == CostStatus::Missing && cost.source == CostSource::None &&
      cost.quality == UsageQuality::Consistent &&
      std::all_of(cost.status.begin(), cost.status.end(), [](CostStatus status) { return status == CostStatus::Missing; });
}
thread_local unsigned runtime_depth = 0;
thread_local const void* pool_thread = nullptr;
struct RuntimeScope {
  RuntimeScope() { ++runtime_depth; }
  ~RuntimeScope() { --runtime_depth; }
};

Error error_for(ErrorKind kind, std::string_view reason = {}) {
  Error error{kind, std::string(safe_message(kind))};
  error.reason = reason;
  return error;
}
// The SSE framer's failure, as the reason the call reports.
std::string_view framer_reason(transport::SseError error) noexcept {
  switch (error) {
    case transport::SseError::ResourceLimit: return "sse.limit.exceeded";
    case transport::SseError::InvalidUtf8: return "sse.utf8.invalid";
    case transport::SseError::Misuse: return "sse.framer.misuse";
    case transport::SseError::None: break;
  }
  return {};
}
Result misuse_result() {
  static const Result result = std::make_shared<const Outcome>(Failure{error_for(ErrorKind::Misuse), {}});
  return result;
}
// The refusal of a blocking call, shared by every caller. Nothing was sent for the call.
Result blocked_result(bool host_pumped) {
  const auto make = [](std::string_view reason) {
    auto error = error_for(ErrorKind::Misuse, reason);
    error.retry_safety = RetrySafety::NotSent;
    return std::make_shared<const Outcome>(Failure{std::move(error), {}});
  };
  static const Result pumped = make(blocking_host_pumped_reason);
  static const Result in_thread = make(blocking_in_thread_reason);
  return host_pumped ? pumped : in_thread;
}

#if SP_BUILD_THREADS
// Workers own only Core, not the executor containing their thread handles. Thus a
// shutdown on a worker can detach those existing handles without a reaper thread.
class PoolExecutor final : public Executor {
  struct TimerHeap {
    struct Payload {
      std::weak_ptr<OperationState> op;
      bool retry = false;
      Task task;
    };
    struct Slot {
      SteadyTime at{};
      std::uint32_t gen = 1;
      std::size_t pos = kInvalidPos;
      bool active = false;
      bool retry = false;
      std::weak_ptr<OperationState> op;
      Task task;
    };
    static constexpr std::size_t kInvalidPos = std::numeric_limits<std::size_t>::max();
    std::vector<Slot> slots;
    std::vector<std::size_t> heap;
    std::vector<std::size_t> free_slots;

    static Timer make_id(std::size_t idx, std::uint32_t gen) noexcept {
      return (static_cast<Timer>(gen) << 32) | static_cast<Timer>(idx + 1);
    }
    bool less(std::size_t a, std::size_t b) const noexcept { return slots[a].at < slots[b].at; }
    void swap_pos(std::size_t pa, std::size_t pb) noexcept {
      std::swap(heap[pa], heap[pb]);
      slots[heap[pa]].pos = pa;
      slots[heap[pb]].pos = pb;
    }
    void sift_up(std::size_t p) noexcept {
      while (p > 0) {
        const std::size_t parent = (p - 1) / 2;
        if (!less(heap[p], heap[parent])) break;
        swap_pos(p, parent);
        p = parent;
      }
    }
    void sift_down(std::size_t p) noexcept {
      const std::size_t n = heap.size();
      for (;;) {
        std::size_t best = p;
        const std::size_t l = 2 * p + 1;
        const std::size_t r = l + 1;
        if (l < n && less(heap[l], heap[best])) best = l;
        if (r < n && less(heap[r], heap[best])) best = r;
        if (best == p) break;
        swap_pos(p, best);
        p = best;
      }
    }
    Timer schedule(SteadyTime at, Task task) {
      std::size_t idx = 0;
      if (!free_slots.empty()) {
        idx = free_slots.back();
        free_slots.pop_back();
      } else {
        idx = slots.size();
        slots.emplace_back();
      }
      Slot& s = slots[idx];
      s.at = at;
      s.retry = false;
      s.op.reset();
      s.task = std::move(task);
      s.active = true;
      s.pos = heap.size();
      heap.push_back(idx);
      sift_up(s.pos);
      return make_id(idx, s.gen);
    }
    Timer schedule_op(SteadyTime at, std::weak_ptr<OperationState> op, bool retry) {
      std::size_t idx = 0;
      if (!free_slots.empty()) {
        idx = free_slots.back();
        free_slots.pop_back();
      } else {
        idx = slots.size();
        slots.emplace_back();
      }
      Slot& s = slots[idx];
      s.at = at;
      s.retry = retry;
      s.op = std::move(op);
      s.task = nullptr;
      s.active = true;
      s.pos = heap.size();
      heap.push_back(idx);
      sift_up(s.pos);
      return make_id(idx, s.gen);
    }
    Payload cancel(Timer id) noexcept {
      Payload released;
      if (!id) return released;
      const std::size_t idx = static_cast<std::size_t>(id & 0xFFFFFFFFULL) - 1;
      const std::uint32_t gen = static_cast<std::uint32_t>(id >> 32);
      if (idx >= slots.size()) return released;
      Slot& s = slots[idx];
      if (!s.active || s.gen != gen) return released;
      const std::size_t p = s.pos;
      const std::size_t last = heap.size() - 1;
      if (p != last) swap_pos(p, last);
      heap.pop_back();
      if (p < heap.size()) {
        if (p > 0 && less(heap[p], heap[(p - 1) / 2])) sift_up(p);
        else sift_down(p);
      }
      s.active = false;
      s.pos = kInvalidPos;
      s.gen = (s.gen + 1) ? (s.gen + 1) : 1;
      released.op = std::move(s.op);
      released.retry = s.retry;
      released.task = std::move(s.task);
      s.op.reset();
      s.retry = false;
      s.task = nullptr;
      free_slots.push_back(idx);
      return released;
    }
    bool empty() const noexcept { return heap.empty(); }
    SteadyTime next_time() const noexcept { return slots[heap.front()].at; }
    Payload pop_top() noexcept {
      const std::size_t idx = heap.front();
      Slot& s = slots[idx];
      const std::size_t last = heap.size() - 1;
      if (last != 0) swap_pos(0, last);
      heap.pop_back();
      if (!heap.empty()) sift_down(0);
      s.active = false;
      s.pos = kInvalidPos;
      s.gen = (s.gen + 1) ? (s.gen + 1) : 1;
      Payload out;
      out.op = std::move(s.op);
      out.retry = s.retry;
      out.task = std::move(s.task);
      s.op.reset();
      s.retry = false;
      s.task = nullptr;
      free_slots.push_back(idx);
      return out;
    }
  };
  struct ReadyItem {
    std::shared_ptr<OperationState> op;
    Task task;
  };
  struct Sleeper {
    SteadyTime wake_at = SteadyTime::max();
    Sleeper* prev = nullptr;
    Sleeper* next = nullptr;
  };
  struct Core {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<ReadyItem> ready;
    TimerHeap timers;
    Sleeper* sleepers_head = nullptr;
    bool stopping = false;
  };
  std::shared_ptr<Core> core_ = std::make_shared<Core>();
  std::mutex shutdown_mutex_;
  std::vector<std::thread> threads_;

  static void run(const std::shared_ptr<Core>& core) {
    pool_thread = core.get();
    for (;;) {
      std::shared_ptr<OperationState> op;
      bool retry = false;
      bool is_timer = false;
      Task task;
      {
        std::unique_lock lock(core->mutex);
        for (;;) {
          if (!core->timers.empty() && core->timers.next_time() <= std::chrono::steady_clock::now()) {
            auto payload = core->timers.pop_top();
            if (payload.task) {
              task = std::move(payload.task);
            } else {
              op = payload.op.lock();
              retry = payload.retry;
              is_timer = true;
            }
            break;
          }
          if (!core->ready.empty()) {
            auto item = std::move(core->ready.front());
            core->ready.pop_front();
            op = std::move(item.op);
            task = std::move(item.task);
            break;
          }
          if (core->stopping) { pool_thread = nullptr; return; }
          Sleeper self;
          const bool has_timer = !core->timers.empty();
          self.wake_at = has_timer ? core->timers.next_time() : SteadyTime::max();
          self.prev = nullptr;
          self.next = core->sleepers_head;
          if (core->sleepers_head) core->sleepers_head->prev = &self;
          core->sleepers_head = &self;
          if (!has_timer) core->wake.wait(lock);
          else core->wake.wait_until(lock, self.wake_at);
          if (self.prev) self.prev->next = self.next;
          else core->sleepers_head = self.next;
          if (self.next) self.next->prev = self.prev;
        }
      }
      if (is_timer) {
        if (op) {
          try { fire_operation_timer(*op, retry); } catch (...) { /* An operation boundary owns error delivery. */ }
        }
      } else if (op) {
        run_operation(*op);
      } else if (task) {
        try { task(); } catch (...) { /* An operation boundary owns error delivery. */ }
      }
    }
  }
 public:
  explicit PoolExecutor(std::size_t count) {
    threads_.reserve(count);
    try {
      for (std::size_t i = 0; i < count; ++i)
        threads_.emplace_back([core = core_] { run(core); });
    } catch (...) { shutdown(); throw; }
  }
  ~PoolExecutor() override { shutdown(); }
  void post(Task task) override {
    bool wake;
    {
      std::lock_guard lock(core_->mutex);
      if (core_->stopping) return;
      core_->ready.push_back(ReadyItem{{}, std::move(task)});
      wake = core_->sleepers_head != nullptr;
    }
    // Wait admission and queue publication share the mutex: an active worker
    // cannot miss this task when it next checks the queue before sleeping.
    if (wake) core_->wake.notify_one();
  }
  void post_op(std::shared_ptr<OperationState> op) {
    bool wake;
    {
      std::lock_guard lock(core_->mutex);
      if (core_->stopping) return;
      core_->ready.push_back(ReadyItem{std::move(op), nullptr});
      wake = core_->sleepers_head != nullptr;
    }
    if (wake) core_->wake.notify_one();
  }
  Timer schedule(SteadyTime at, Task task) override {
    Timer id;
    bool wake = false;
    {
      std::lock_guard lock(core_->mutex);
      if (core_->stopping) return 0;
      id = core_->timers.schedule(at, std::move(task));
      // Wake only when at least one worker is asleep and none will wake by `at`.
      if (core_->sleepers_head != nullptr) {
        wake = true;
        for (Sleeper* s = core_->sleepers_head; s != nullptr; s = s->next) {
          if (s->wake_at <= at) { wake = false; break; }
        }
      }
    }
    if (wake) core_->wake.notify_one();
    return id;
  }
  Timer schedule_op(SteadyTime at, std::weak_ptr<OperationState> op, bool retry) {
    Timer id;
    bool wake = false;
    {
      std::lock_guard lock(core_->mutex);
      if (core_->stopping) return 0;
      id = core_->timers.schedule_op(at, std::move(op), retry);
      if (core_->sleepers_head != nullptr) {
        wake = true;
        for (Sleeper* s = core_->sleepers_head; s != nullptr; s = s->next) {
          if (s->wake_at <= at) { wake = false; break; }
        }
      }
    }
    if (wake) core_->wake.notify_one();
    return id;
  }
  void cancel(Timer id) noexcept override {
    // Destroy cancelled captures outside the queue lock; removing a timer can
    // never move the earliest remaining expiry earlier, so no wakeup is needed.
    TimerHeap::Payload released;
    {
      std::lock_guard lock(core_->mutex);
      released = core_->timers.cancel(id);
    }
    (void)released;
  }
  SteadyTime now() const noexcept override { return std::chrono::steady_clock::now(); }
  WallTime wall_now() const noexcept override { return std::chrono::system_clock::now(); }
  bool in_thread() const noexcept override { return pool_thread != nullptr || runtime_depth != 0; }
  void shutdown() noexcept override {
    std::vector<std::thread> threads;
    std::vector<TimerHeap::Slot> released;
    {
      std::lock_guard shutdown_lock(shutdown_mutex_);
      {
        std::lock_guard lock(core_->mutex);
        core_->stopping = true;
        released.swap(core_->timers.slots);
        core_->timers.heap.clear();
        core_->timers.free_slots.clear();
      }
      threads.swap(threads_);
    }
    core_->wake.notify_all();
    for (auto& thread : threads) {
      if (pool_thread == core_.get()) thread.detach();
      else thread.join();
    }
  }
};

#endif  // SP_BUILD_THREADS

class ScopedTimer {
 public:
  ScopedTimer() = default;
  ~ScopedTimer() { reset(); }
  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;
  // The OperationState's executor owner outlives both scoped timers.
  void arm(Executor& owner, SteadyTime at, Executor::Task task) {
    reset();
    owner_ = &owner;
    id_ = owner.schedule(at, std::move(task));
  }
#if SP_BUILD_THREADS
  void arm_op(PoolExecutor& owner, SteadyTime at, std::weak_ptr<OperationState> op, bool retry) {
    reset();
    owner_ = &owner;
    id_ = owner.schedule_op(at, std::move(op), retry);
  }
#endif
  void reset() noexcept {
    if (id_) owner_->cancel(std::exchange(id_, 0));
    owner_ = nullptr;
  }
 private:
  Executor* owner_ = nullptr;
  Executor::Timer id_ = 0;
};

bool equal_ascii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
    if (lower(static_cast<unsigned char>(a[i])) != lower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}
void validate(const descriptor::ValidatedDescriptor& descriptor, const Options& options) {
  if (!options.policy) throw descriptor::ConfigError{"/policy", "admitted runtime snapshot", 1, "runtime options rejected"};
  const auto& ceiling = options.policy->admission();
  auto reject = [](std::string pointer) {
    throw descriptor::ConfigError{std::move(pointer), "value within admitted runtime policy", 1, "runtime options rejected"};
  };
  if (options.workers == 0 || options.workers > ceiling.workers) reject("/workers");
  if (options.transport.io_threads == 0 || options.transport.io_threads > ceiling.io_threads) reject("/io_threads");
  if (options.transport.resolver_threads == 0 || options.transport.resolver_threads > ceiling.resolver_threads) reject("/resolver_threads");
  if (options.transport.max_host_connections < 0 || static_cast<std::uint64_t>(options.transport.max_host_connections) > ceiling.max_host_connections) reject("/max_host_connections");
  if (options.transport.connection_cache_size > ceiling.max_operations) reject("/connection_cache_size");
  if (options.transport.max_head_bytes == 0 || options.transport.max_head_bytes > ceiling.max_head_bytes) reject("/max_head_bytes");
  if (options.transport.dns_ttl.count() < 0 || static_cast<std::uint64_t>(options.transport.dns_ttl.count()) > ceiling.dns_ttl_seconds) reject("/dns_ttl_seconds");
  // The stall bounds are durations no longer than the longest admissible operation deadline, so
  // they share that ceiling; zero disables a bound.
  if (!detail::valid_stall_bound(options.transport.connect_timeout, ceiling.default_timeout_ms)) reject("/connect_timeout_ms");
  if (!detail::valid_stall_bound(options.transport.first_byte_timeout, ceiling.default_timeout_ms)) reject("/first_byte_timeout_ms");
  if (!detail::valid_stall_bound(options.transport.idle_timeout, ceiling.default_timeout_ms)) reject("/idle_timeout_ms");
  if (options.default_timeout.count() <= 0 || static_cast<std::uint64_t>(options.default_timeout.count()) > ceiling.default_timeout_ms) reject("/default_timeout_ms");
  if (options.slow_callback_threshold.count() < 0 || static_cast<std::uint64_t>(options.slow_callback_threshold.count()) > ceiling.slow_callback_threshold_ms) reject("/slow_callback_threshold_ms");
  if (options.retry_tokens > ceiling.retry_tokens) reject("/retry_tokens");
  if (!std::isfinite(options.retry_tokens_per_second) || options.retry_tokens_per_second < 0 || options.retry_tokens_per_second > ceiling.retry_tokens_per_second) reject("/retry_tokens_per_second");
  if (options.limits.max_operations == 0 || options.limits.max_operations > ceiling.max_operations) reject("/max_operations");
  if (options.limits.queued_body_chunks == 0 || options.limits.queued_body_chunks > ceiling.queued_body_chunks) reject("/queued_body_chunks");
  if (options.limits.queued_body_bytes == 0 || options.limits.queued_body_bytes > ceiling.queued_body_bytes) reject("/queued_body_bytes");
  if (options.limits.max_response_bytes == 0 || options.limits.max_response_bytes > ceiling.max_response_bytes) reject("/max_response_bytes");
  if (options.limits.max_error_bytes == 0 || options.limits.max_error_bytes > ceiling.max_error_bytes) reject("/max_error_bytes");
  if (options.limits.semantic.max_parts == 0 || options.limits.semantic.max_parts > ceiling.semantic_max_parts) reject("/semantic_max_parts");
  if (options.limits.semantic.max_content_bytes == 0 || options.limits.semantic.max_content_bytes > ceiling.semantic_max_content_bytes) reject("/semantic_max_content_bytes");
  if (options.limits.semantic.max_tool_bytes == 0 || options.limits.semantic.max_tool_bytes > ceiling.semantic_max_tool_bytes) reject("/semantic_max_tool_bytes");
  if (options.limits.semantic.max_json_depth == 0 || options.limits.semantic.max_json_depth > ceiling.semantic_max_json_depth) reject("/semantic_max_json_depth");
  if (options.limits.sse.max_line_bytes == 0 || options.limits.sse.max_line_bytes > ceiling.sse_max_line_bytes) reject("/sse_max_line_bytes");
  if (options.limits.sse.max_event_bytes == 0 || options.limits.sse.max_event_bytes > ceiling.sse_max_event_bytes) reject("/sse_max_event_bytes");
  if (options.limits.sse.max_total_bytes == 0 || options.limits.sse.max_total_bytes > ceiling.sse_max_total_bytes) reject("/sse_max_total_bytes");
  if (options.workers > ceiling.total_threads || options.transport.io_threads > ceiling.total_threads - options.workers ||
      options.transport.resolver_threads > ceiling.total_threads - options.workers - options.transport.io_threads) reject("/total_threads");
  if (options.api_key.size() > ceiling.api_key_bytes) reject("/api_key");
  for (unsigned char byte : options.api_key) if (byte < 32 || byte == 127) reject("/api_key");
  // With a key, a literal credential header of the descriptor would send a second credential: the key goes only in
  // the header of the call's scheme.
  if (!options.api_key.empty()) {
    for (const auto& header : descriptor.headers())
      if (descriptor::credential_header_name(header.first)) reject("/api_key");
  }
}

struct CallbackAbort {};
struct StopObserved {};
}  // namespace

// The Failure a blocking call returns at once instead of waiting, or null when the caller may wait. A wait needs work
// that another thread finishes: a thread of the runtime, or the one the executor runs a task on, would wait for itself,
// and a host-pumped executor runs only when the host's own loop does, which the waiting caller is blocking.
Result blocking_refused(const Executor* executor) {
  if (executor && executor->host_pumped()) return blocked_result(true);
  if (runtime_depth || pool_thread || sp::transport::on_io_thread() || (executor && executor->in_thread())) return blocked_result(false);
  return nullptr;
}

struct ClientState : std::enable_shared_from_this<ClientState> {
  const descriptor::ValidatedDescriptor descriptor;
  const Options options;
  const RetryPolicy default_retry;
  const std::variant<std::optional<std::pair<std::string, std::string>>, Error> cached_credential;
  std::string cached_buffered_url;
  std::string cached_streaming_url;
  std::shared_ptr<Executor> executor;
  std::shared_ptr<AttemptTransport> transport;
#if SP_BUILD_THREADS
  PoolExecutor* pool_executor = nullptr;
#endif
  DirectAttemptTransport* direct_transport = nullptr;
  std::mutex mutex;
  std::condition_variable drained;
  std::vector<std::shared_ptr<OperationState>> active;
  std::size_t prepared_operations = 0;
  TokenBucket bucket;
  std::function<double()> random01;
  bool stopping = false, asynchronous_shutdown = false, closing = false, closed = false;
  std::atomic<std::uint64_t> slow_callbacks{0}, callback_exceptions{0};

  void add_active(const std::shared_ptr<OperationState>& op);
  void erase_active(OperationState* op) noexcept;

  ClientState(descriptor::ValidatedDescriptor d, Options o, std::shared_ptr<Executor> e,
              std::shared_ptr<AttemptTransport> t, std::function<double()> random)
      : descriptor(std::move(d)), options(std::move(o)),
        default_retry(default_retry_policy(*options.policy)),
        cached_credential(endpoints::credential(descriptor::auth_scheme(descriptor), options.api_key)),
        executor(std::move(e)), transport(std::move(t)),
#if SP_BUILD_THREADS
        pool_executor(dynamic_cast<PoolExecutor*>(executor.get())),
#endif
        direct_transport(dynamic_cast<DirectAttemptTransport*>(transport.get())),
        bucket(options.retry_tokens, options.retry_tokens_per_second, executor->now()), random01(std::move(random)) {
    if (const auto p = descriptor.path(false); p.find('{') == std::string_view::npos)
      cached_buffered_url = std::string(descriptor.base_url()) + std::string(p);
    if (const auto p = descriptor.path(true); p.find('{') == std::string_view::npos)
      cached_streaming_url = std::string(descriptor.base_url()) + std::string(p);
    if (!random01) {
      random01 = [engine = std::mt19937_64(std::random_device{}())]() mutable {
        return std::generate_canonical<double, 53>(engine);
      };
    }
  }
  SteadyTime fast_now() const noexcept {
#if SP_BUILD_THREADS
    if (pool_executor) return std::chrono::steady_clock::now();
#endif
    return executor->now();
  }
  bool in_thread() const noexcept {
    return runtime_depth || pool_thread || sp::transport::on_io_thread() || executor->in_thread();
  }
  void shutdown() noexcept;
  void release(OperationState*);
  void close_resources() noexcept;
};

struct OperationState : std::enable_shared_from_this<OperationState> {
  enum class Stage { Initial, InFlight, Backoff, Terminal };
  struct Head {
    transport::ResponseHead value;
    SteadyTime received;
    WallTime wall_received;
    bool has_timestamps = false;
  };
  struct ChunkQueue {
    std::string first;
    bool has_first = false;
    std::unique_ptr<std::deque<std::string>> rest;

    bool empty() const noexcept { return !has_first; }
    std::size_t size() const noexcept { return (has_first ? 1u : 0u) + (rest ? rest->size() : 0u); }
    void emplace_back(std::string_view value) {
      if (!has_first) {
        first.assign(value.data(), value.size());
        has_first = true;
        return;
      }
      if (!rest) rest = std::make_unique<std::deque<std::string>>();
      rest->emplace_back(value);
    }
    std::string pop_front() {
      std::string out = std::move(first);
      if (rest && !rest->empty()) {
        first = std::move(rest->front());
        rest->pop_front();
      } else {
        first.clear();
        has_first = false;
      }
      return out;
    }
    void clear() noexcept {
      first.clear();
      has_first = false;
      rest.reset();
    }
  };
  using FamilyCodec = std::variant<std::monostate, chat::Codec, messages::Codec, responses::Codec,
                                   gemini::Codec, interactions::Codec>;
  std::shared_ptr<ClientState> client;
  // Retained after terminal delivery solely for worker-misuse detection.
  std::shared_ptr<Executor> executor;
#if SP_BUILD_THREADS
  PoolExecutor* pool_executor = nullptr;
#endif
  RunOptions options;
  Callbacks callbacks;
  SteadyTime deadline;
  transport::HttpRequest request;
  std::shared_ptr<const NativeContext> native_context;
  enum class Family { Chat, Messages, Responses, Gemini, Interactions, Endpoint };
  Family family = Family::Chat;
  // A non-chat endpoint call (D6): which codec reads it, and whether the provider charges once it accepts it.
  std::string endpoint;
  bool charge_on_accept = false, read_only = false;
  // The policy fact and operation it reaches and how the policy says it is billed.
  EndpointFacts endpoint_facts;
  // The endpoint fact's bound for a buffered response, used where it is above the client's; zero for none.
  std::uint64_t endpoint_response_bytes = 0;
  // What the decoder checks the answer against, and a value no journal may store; the prepared call shows neither.
  endpoints::Context codec_context;
  // A download written to a file as it arrives: the file, its byte limit, and the attempt's partial copy, which
  // is renamed to the file once the body is whole and the decoder accepted it, and removed when the call fails.
  // The file is never touched before then, so a failed download leaves what was there.
  std::string sink_path;
  std::uint64_t sink_limit = 0;
  std::FILE* sink_file = nullptr;
  std::uint64_t sink_bytes = 0;
  std::optional<crypto::Sha256> sink_hash;
  // An upload whose content is in memory: the SHA-256 (hex) of those bytes, which the body carries whole in every
  // attempt. A file slice's digest is the transport's, taken as the slice is read.
  std::string memory_upload_sha256;
  bool sink_whole = false;
  bool admitted = false;
  bool prepared = false;
  bool in_active = false;
  std::size_t active_idx = std::numeric_limits<std::size_t>::max();
  std::string prepared_model;
  std::optional<std::uint64_t> prepared_max_output_tokens;
  std::optional<std::uint64_t> prepared_model_invocation_limit;
  RequestFacts facts;
  CacheMarkReport prepared_cache_marks;

  mutable std::mutex mutex;
  std::condition_variable joined;
  std::uint32_t join_waiters = 0;
  bool ready = false, scheduled = false, finished = false, accepting = false;
  bool cancellation = false, deadline_fired = false, retry_fired = false, control_pending = false;
  std::atomic<bool> stop_signaled{false};
  bool head_received = false, done_received = false, paused = false;
  std::size_t paused_bytes = 0;
  std::uint64_t generation = 0;
  std::optional<Head> head_input;
  ChunkQueue body_input;
  std::optional<transport::Result> done_input;
  std::optional<ErrorKind> input_error;
  OperationStats statistics;
  Result result;
  struct StopCallback {
    std::weak_ptr<OperationState> operation;
    void operator()() const noexcept { if (auto state = operation.lock()) state->cancel(); }
  };
  std::optional<std::stop_callback<StopCallback>> stop_callback;
  // Fixed before activation; consumed by the first actor turn.
  std::optional<Error> initial_error;

  // Everything below is confined to the serialized actor.
  Stage stage = Stage::Initial;
  ScopedTimer deadline_timer, retry_timer;
  std::uint32_t attempts = 0;
  std::unique_ptr<Attempt> attempt;
  DirectAttemptHandle direct_attempt;
  std::optional<Accumulator> accumulator;
  FamilyCodec family_codec;
  std::unique_ptr<endpoints::Codec> endpoint_codec;
  std::unique_ptr<transport::SseFramer> framer;
  std::optional<Head> response;
  ResponseInfo response_info;
  bool head_inspected = false;
  std::string buffered;
  std::shared_ptr<const json::Document> observed_document;
  std::size_t response_bytes = 0;
  bool semantic_output = false;
  std::optional<Error> stopping_error;
  std::optional<transport::Result> terminal_wire;
  std::optional<Outcome> pending_failure;
  bool prior_usage_unknown = false;
  std::vector<RawWire> prior_raw_events;

  OperationState(std::shared_ptr<ClientState> c, RunOptions o, Callbacks cb, SteadyTime end)
      : client(std::move(c)), executor(client ? client->executor : nullptr),
#if SP_BUILD_THREADS
        pool_executor(client ? client->pool_executor : nullptr),
#endif
        options(std::move(o)), callbacks(std::move(cb)), deadline(end) {}
  ~OperationState() { if (sink_file) discard_sink(); }

  bool has_attempt() const noexcept { return static_cast<bool>(attempt) || static_cast<bool>(direct_attempt); }
  void cancel_attempt() noexcept {
    if (attempt) attempt->cancel();
    else if (direct_attempt) direct_attempt.cancel();
  }
  void resume_attempt() noexcept {
    if (attempt) attempt->resume();
    else if (direct_attempt) direct_attempt.resume();
  }
  void reset_attempt() noexcept {
    attempt.reset();
    direct_attempt.reset();
  }

  // What a response may total: the client's bound, or the endpoint fact's where that is higher (never above the
  // runtime policy's admission ceiling).
  std::size_t response_limit() const {
    const auto base = client->options.limits.max_response_bytes;
    if (endpoint_response_bytes <= base) return base;
    return static_cast<std::size_t>(std::min<std::uint64_t>(endpoint_response_bytes, client->options.policy->admission().max_response_bytes));
  }
  std::string sink_part() const { return sink_path + ".part"; }
  void discard_sink() {
    if (sink_file) { std::fclose(sink_file); sink_file = nullptr; }
    std::error_code ignored;
    if (!sink_path.empty()) std::filesystem::remove(sink_part(), ignored);
    sink_whole = false;
    sink_bytes = 0;
    sink_hash.reset();
  }
  void sink(std::string_view bytes) {
    if (bytes.size() > sink_limit - sink_bytes) { fail_semantic(ErrorKind::ResourceLimit, "runtime.sink.limit"); return; }
    if (!sink_file) {
      sink_file = std::fopen(sink_part().c_str(), "wb");
      if (!sink_file) { fail_semantic(ErrorKind::InvalidRequest, "runtime.sink.open_failed"); return; }
      sink_hash.emplace();
    }
    if (std::fwrite(bytes.data(), 1, bytes.size(), sink_file) != bytes.size()) { fail_semantic(ErrorKind::ResourceLimit, "runtime.sink.write_failed"); return; }
    sink_hash->update(bytes);
    sink_bytes += bytes.size();
  }
  // Closes the attempt's partial copy for the decoder to check; false when it could not be written whole.
  bool close_sink(endpoints::Sink& out) {
    const bool written = std::fflush(sink_file) == 0 && !std::ferror(sink_file);
    const bool closed = std::fclose(sink_file) == 0;
    sink_file = nullptr;
    if (!written || !closed) { discard_sink(); return false; }
    sink_whole = true;
    static constexpr char digits[] = "0123456789abcdef";
    out = {sink_path, sink_bytes, {}};
    for (const auto byte : sink_hash->finish()) { out.sha256 += digits[byte >> 4]; out.sha256 += digits[byte & 15]; }
    return true;
  }
  // Moves the checked copy to the file, replacing what was there; false when it could not.
  bool commit_sink() {
    std::error_code error;
    std::filesystem::rename(sink_part(), sink_path, error);
    if (error) { discard_sink(); return false; }
    sink_whole = false;
    return true;
  }

  bool mark_scheduled_locked() {
    if (!ready || scheduled || finished) return false;
    scheduled = true;
    return true;
  }
  void post_actor() {
#if SP_BUILD_THREADS
    if (pool_executor) {
      pool_executor->post_op(shared_from_this());
      return;
    }
#endif
    executor->post([self = shared_from_this()] { self->run(); });
  }
  void cancel() noexcept {
    bool post;
    {
      std::lock_guard lock(mutex);
      if (finished || cancellation) return;
      cancellation = true;
      stop_signaled.store(true, std::memory_order_release);
      control_pending = true;
      post = mark_scheduled_locked();
    }
    if (post) post_actor();
  }
  void timer(bool retry) {
    bool post;
    {
      std::lock_guard lock(mutex);
      if (finished) return;
      if (retry) retry_fired = true;
      else {
        deadline_fired = true;
        stop_signaled.store(true, std::memory_order_release);
        control_pending = true;
      }
      post = mark_scheduled_locked();
    }
    if (post) post_actor();
  }
  void arm_deadline_timer() {
#if SP_BUILD_THREADS
    if (pool_executor) {
      deadline_timer.arm_op(*pool_executor, deadline, weak_from_this(), false);
      return;
    }
#endif
    deadline_timer.arm(*executor, deadline, [weak = weak_from_this()] { if (auto self = weak.lock()) self->timer(false); });
  }
  void arm_retry_timer(SteadyTime at) {
#if SP_BUILD_THREADS
    if (pool_executor) {
      retry_timer.arm_op(*pool_executor, at, weak_from_this(), true);
      return;
    }
#endif
    retry_timer.arm(*executor, at, [weak = weak_from_this()] { if (auto self = weak.lock()) self->timer(true); });
  }
  void activate(SteadyTime now) {
#if SP_BUILD_THREADS
    const bool inline_ok = !initial_error &&
        !stop_signaled.load(std::memory_order_acquire) &&
        pool_executor != nullptr &&
        !options.stop_token.stop_requested() &&
        now < deadline;
#else
    const bool inline_ok = false;
#endif
    if (!inline_ok) {
      if (!initial_error && options.stop_token.stop_possible()) {
        stop_callback.emplace(options.stop_token, StopCallback{weak_from_this()});
      }
      bool post;
      {
        std::lock_guard lock(mutex);
        ready = true;
        post = mark_scheduled_locked();
      }
      if (post) post_actor();
      return;
    }
    {
      std::lock_guard lock(mutex);
      ready = true;
      scheduled = true;
    }
    if (options.stop_token.stop_possible()) {
      stop_callback.emplace(options.stop_token, StopCallback{weak_from_this()});
    }
    bool defer = false;
    const auto check_now =
        (stop_callback || !(client && client->direct_transport)) ? fast_now() : now;
    {
      std::lock_guard lock(mutex);
      defer = cancellation || deadline_fired || check_now >= deadline;
    }
    if (defer) {
      post_actor();
      return;
    }
    try {
      const bool transport_owns_deadline =
          client && client->direct_transport != nullptr && !options.retry->enabled;
      if (!transport_owns_deadline) arm_deadline_timer();
      dispatch(false, check_now);
    } catch (...) {
      post_actor();
      return;
    }
    bool again;
    {
      std::lock_guard lock(mutex);
      again = !finished && (head_input || !body_input.empty() || done_input || input_error ||
          control_pending || retry_fired);
      if (!again) scheduled = false;
    }
    if (again) post_actor();
  }
  static void direct_on_head(void* ctx, std::uint64_t epoch, transport::ResponseHead&& head) {
    static_cast<OperationState*>(ctx)->receive_head_move(epoch, std::move(head));
  }
  static bool direct_on_body(void* ctx, std::uint64_t epoch, std::string_view bytes) {
    return static_cast<OperationState*>(ctx)->receive_body(epoch, bytes);
  }
  static void direct_on_done(void* ctx, std::uint64_t epoch, transport::Result&& done) {
    static_cast<OperationState*>(ctx)->receive_done_move(epoch, std::move(done));
  }
  void receive_head(std::uint64_t epoch, const transport::ResponseHead& value) {
    receive_head_move(epoch, transport::ResponseHead(value));
  }
  SteadyTime fast_now() const noexcept {
#if SP_BUILD_THREADS
    if (pool_executor) return std::chrono::steady_clock::now();
#endif
    return executor->now();
  }
  bool can_inline_on_io_locked(const transport::Result& done_val) const noexcept {
#if SP_BUILD_THREADS
    return pool_executor != nullptr &&
        client && client->direct_transport != nullptr &&
        !options.streaming &&
        !options.retry->enabled &&
        sink_path.empty() &&
        !callbacks.on_event &&
        !input_error &&
        !cancellation &&
        !deadline_fired &&
        done_val.status == transport::Status::Completed &&
        done_val.http_status >= 200 && done_val.http_status < 300 &&
        statistics.queued_bytes <= 65536 &&
        transport::on_io_thread();
#else
    return false;
#endif
  }
  void receive_head_move(std::uint64_t epoch, transport::ResponseHead&& value) {
    RuntimeScope scope;
    const bool is_http_error = value.status < 200 || value.status >= 300;
    const auto received = is_http_error ? fast_now() : SteadyTime{};
    const auto wall_received = is_http_error ? executor->wall_now() : WallTime{};
    bool post = false;
    {
      std::lock_guard lock(mutex);
      if (finished || !accepting || epoch != generation) return;
      std::size_t bytes = 0;
      bool oversized = false;
      const auto limit = client->options.transport.max_head_bytes;
      for (const auto& header : value.headers) {
        if (header.name.size() > limit - bytes) { oversized = true; break; }
        bytes += header.name.size();
        if (header.value.size() > limit - bytes) { oversized = true; break; }
        bytes += header.value.size();
        if (limit - bytes < 4) { oversized = true; break; }
        bytes += 4;
      }
      if (oversized) input_error = ErrorKind::ResourceLimit;
      else if (head_received) input_error = ErrorKind::ProtocolCorrupt;
      else {
        head_received = true;
        head_input.emplace(Head{std::move(value), received, wall_received, is_http_error});
      }
      if (input_error) post = mark_scheduled_locked();
    }
    if (post) post_actor();
  }
  bool receive_body(std::uint64_t epoch, std::string_view value) {
    RuntimeScope scope;
    bool post = false, consumed = true;
    {
      std::lock_guard lock(mutex);
      if (finished || !accepting || epoch != generation || input_error) return true;
      const auto& limits = client->options.limits;
      if (value.size() > limits.queued_body_bytes) {
        input_error = ErrorKind::ResourceLimit;
        post = mark_scheduled_locked();
      } else if (!value.empty()) {
        if (body_input.size() >= limits.queued_body_chunks ||
            value.size() > limits.queued_body_bytes - statistics.queued_bytes) {
          paused = true;
          paused_bytes = value.size();
          ++statistics.pauses;
          consumed = false;
        } else {
          body_input.emplace_back(value);
          statistics.queued_bytes += value.size();
          statistics.queued_chunks = body_input.size();
          statistics.peak_queued_bytes = std::max(statistics.peak_queued_bytes, statistics.queued_bytes);
        }
        if (options.streaming || !sink_path.empty() || paused)
          post = mark_scheduled_locked();
      }
    }
    if (post) post_actor();
    return consumed;
  }
  void receive_done(std::uint64_t epoch, const transport::Result& value) {
    transport::Result bounded;
    bounded.status = value.status;
    bounded.failure = value.failure;
    bounded.http_status = value.http_status;
    bounded.curl_code = value.curl_code;
    bounded.attempt = value.attempt;
    bounded.elapsed = value.elapsed;
    bounded.upload_sha256 = value.upload_sha256;
    receive_done_move(epoch, std::move(bounded));
  }
  void receive_done_move(std::uint64_t epoch, transport::Result&& value) {
    RuntimeScope scope;
    bool run_inline = false;
    bool post = false;
    {
      std::lock_guard lock(mutex);
      if (finished || epoch != generation || done_received) return;
      done_received = true;
      // No unbounded diagnostic text crosses the wire-event boundary.
      transport::Result bounded;
      bounded.status = value.status;
      bounded.failure = value.failure;
      bounded.http_status = value.http_status;
      bounded.curl_code = value.curl_code;
      bounded.attempt = value.attempt;
      bounded.elapsed = value.elapsed;
      bounded.upload_sha256 = std::move(value.upload_sha256);
      const bool inline_ok = can_inline_on_io_locked(bounded);
      done_input = std::move(bounded);
      if (mark_scheduled_locked()) {
        if (inline_ok) run_inline = true;
        else post = true;
      }
    }
    if (run_inline) run();
    else if (post) post_actor();
  }
  SteadyTime note_callback(SteadyTime before, bool threw) {
    const auto after = fast_now();
    if (threw) ++client->callback_exceptions;
    if (std::chrono::duration_cast<std::chrono::milliseconds>(after - before) >=
        client->options.slow_callback_threshold) ++client->slow_callbacks;
    return after;
  }
  void semantic(const Event& event) {
    if (std::holds_alternative<Commit>(event) || std::holds_alternative<Fail>(event)) return;
    if (const auto* raw = std::get_if<RawWire>(&event)) observed_document = raw->payload;
    if (!std::holds_alternative<Begin>(event) && !std::holds_alternative<RawWire>(event) &&
        !std::holds_alternative<ResponseEnvelope>(event)) semantic_output = true;
    if (stopping_error) return;
    if (callbacks.on_event) {
      const auto before = fast_now();
      try { callbacks.on_event(event); }
      catch (...) { (void)note_callback(before, true); throw CallbackAbort{}; }
      const auto after = note_callback(before, false);
      if (stop_signaled.load(std::memory_order_acquire) || after >= deadline) throw StopObserved{};
      return;
    }
    if (stop_signaled.load(std::memory_order_acquire) || fast_now() >= deadline) throw StopObserved{};
  }
  void fresh_codec() {
    family_codec.emplace<std::monostate>();
    endpoint_codec.reset();
    accumulator.emplace(client->options.limits.semantic,
        [this](const Event& event) { semantic(event); }, response_limit());
    switch (family) {
      case Family::Endpoint:
        endpoint_codec = endpoints::make_codec(endpoint, client->descriptor, *accumulator,
            prepared_model, codec_context, client->options.limits.semantic);
        break;
      case Family::Chat:
        family_codec.emplace<chat::Codec>(client->descriptor,
            options.streaming ? chat::Mode::Sse : chat::Mode::Buffered, *accumulator,
            client->options.limits.semantic, native_context);
        break;
      case Family::Messages:
        family_codec.emplace<messages::Codec>(client->descriptor,
            options.streaming ? messages::Mode::Sse : messages::Mode::Buffered, *accumulator,
            native_context, client->options.limits.semantic);
        break;
      case Family::Responses:
        family_codec.emplace<responses::Codec>(client->descriptor,
            options.streaming ? responses::Mode::Sse : responses::Mode::Buffered, *accumulator,
            native_context, client->options.limits.semantic);
        break;
      case Family::Gemini:
        family_codec.emplace<gemini::Codec>(client->descriptor,
            options.streaming ? gemini::Mode::Sse : gemini::Mode::Buffered, *accumulator,
            native_context, client->options.limits.semantic);
        break;
      case Family::Interactions:
        family_codec.emplace<interactions::Codec>(client->descriptor,
            options.streaming ? interactions::Mode::Sse : interactions::Mode::Buffered, *accumulator,
            native_context, client->options.limits.semantic);
        break;
    }
    framer = options.streaming ? std::make_unique<transport::SseFramer>(client->options.limits.sse) : nullptr;
    response.reset();
    response_info = {};
    head_inspected = false;
    buffered.clear();
    observed_document.reset();
    response_bytes = 0;
    semantic_output = false;
    stopping_error.reset();
  }
  void dispatch(bool allow_inline_stop = true, std::optional<SteadyTime> known_now = std::nullopt) {
    const bool retry = stage == Stage::Backoff;
    fresh_codec();
    const auto epoch = generation + 1;
    auto outbound = options.retry->enabled && attempts + 1 < options.retry->max_attempts ? request : std::move(request);
    outbound.deadline = deadline;
    const auto now = known_now ? *known_now : fast_now();
    {
      std::unique_lock lock(mutex);
      // Dispatch is linearized here, after allocation/encoding and immediately
      // before calling the transport. No token is spent on a cancelled wait.
      if (cancellation || deadline_fired || now >= deadline) {
        if (!allow_inline_stop) {
          control_pending = true;
          return;
        }
        const auto kind = cancellation ? ErrorKind::Cancelled : ErrorKind::DeadlineExceeded;
        lock.unlock();
        stop(kind);
        return;
      }
      if (retry) {
        std::lock_guard budget_lock(client->mutex);
        if (!client->bucket.consume(now)) return;
        if (pending_failure) {
          auto& observations = std::get<Failure>(*pending_failure).partial.raw_events;
          if (observations.size() > prior_raw_events.max_size() - prior_raw_events.size())
            throw std::length_error("runtime raw observation extent exceeded");
          prior_raw_events.reserve(prior_raw_events.size() + observations.size());
          prior_raw_events.insert(prior_raw_events.end(), std::make_move_iterator(observations.begin()),
              std::make_move_iterator(observations.end()));
        }
        pending_failure.reset();
      }
      stage = Stage::InFlight;
      statistics.backing_off = false;
      generation = epoch;
      accepting = true;
      head_received = done_received = paused = false;
      head_input.reset(); done_input.reset(); input_error.reset();
      body_input.clear();
      statistics.queued_bytes = statistics.queued_chunks = 0;
      ++attempts;
      statistics.attempts = attempts;
    }
    try {
      if (client->direct_transport) {
        DirectCallbacks direct;
        direct.owner = weak_from_this();
        direct.context = this;
        direct.epoch = epoch;
        direct.on_head = &OperationState::direct_on_head;
        direct.on_body = &OperationState::direct_on_body;
        direct.on_done = &OperationState::direct_on_done;
        direct_attempt = client->direct_transport->start_direct(std::move(outbound), std::move(direct));
        if (!direct_attempt) throw std::runtime_error("missing attempt");
      } else {
        transport::Callbacks wire;
        auto weak = weak_from_this();
        if (epoch == 1) {
          wire.on_head = [weak](const auto& head) { if (auto self = weak.lock()) self->receive_head(1, head); };
          wire.on_body = [weak](std::string_view bytes) {
            if (auto self = weak.lock()) return self->receive_body(1, bytes);
            return true;
          };
          wire.on_done = [weak](const auto& done) { if (auto self = weak.lock()) self->receive_done(1, done); };
        } else {
          wire.on_head = [weak, epoch](const auto& head) { if (auto self = weak.lock()) self->receive_head(epoch, head); };
          wire.on_body = [weak, epoch](std::string_view bytes) {
            if (auto self = weak.lock()) return self->receive_body(epoch, bytes);
            return true;
          };
          wire.on_done = [weak, epoch](const auto& done) { if (auto self = weak.lock()) self->receive_done(epoch, done); };
        }
        attempt = client->transport->start(std::move(outbound), std::move(wire));
        if (!attempt) throw std::runtime_error("missing attempt");
      }
    } catch (...) {
      transport::Result failed;
      failed.status = transport::Status::Failed;
      failed.failure = transport::FailureKind::Other;
      receive_done_move(epoch, std::move(failed));
    }
  }
  void stop(ErrorKind kind) {
    if (stage == Stage::Terminal) return;
    if (accumulator && accumulator->terminal()) {
      cancel_attempt();
      return;
    }
    if (!stopping_error) stopping_error = error_for(kind);
    if (stage == Stage::Initial || stage == Stage::Backoff) {
      Failure failure{*stopping_error, {}};
      if (pending_failure) {
        auto& previous = std::get<Failure>(*pending_failure);
        failure.error.attempt = previous.error.attempt;
        failure.error.retry_safety = previous.error.retry_safety;
        failure.partial = std::move(previous.partial);
      } else if (attempts == 0) {
        failure.error.retry_safety = RetrySafety::NotSent;
      }
      failure.error.attempt.attempts = attempts;
      deliver(Outcome{std::move(failure)});
      return;
    }
    {
      std::lock_guard lock(mutex);
      accepting = false;
      body_input.clear();
      statistics.queued_bytes = statistics.queued_chunks = 0;
      paused = false;
    }
    cancel_attempt();
  }
  void fail_semantic(ErrorKind kind, std::string_view reason = {}) {
    if (!accumulator->terminal()) accumulator->accept(Fail{error_for(kind, reason)});
    {
      std::lock_guard lock(mutex);
      accepting = false;
      body_input.clear();
      statistics.queued_bytes = statistics.queued_chunks = 0;
      paused = false;
    }
    cancel_attempt();
  }
  void ensure_head_inspected() {
    if (!head_inspected && response) inspect({});
  }
  void inspect(std::string_view body, bool retain_body = false) {
    head_inspected = true;
    static const std::vector<transport::Header> no_headers;
    auto classify = [&](json::Value document) {
      const bool have_ts = response && response->has_timestamps;
      const auto steady = have_ts ? response->received : fast_now();
      const auto wall = have_ts ? response->wall_received : executor->wall_now();
      response_info = inspect_document_response(*client->options.policy, client->descriptor.family(),
          response ? response->value.status : 0, response ? response->value.headers : no_headers, document,
          steady, wall);
    };
    // The codec already admitted this document under the response bounds, so
    // max_error_bytes, which bounds only bytes parsed here, does not apply. A
    // hosted image makes response.failed megabytes long; that is no local limit.
    if (observed_document) { classify(observed_document->root()); return; }
    if (body.empty()) { classify({}); return; }
    if (body.size() > client->options.limits.max_error_bytes) {
      response_info = {};
      response_info.kind = ErrorKind::ResourceLimit;
      response_info.retry_class = RetryClass::Never;
      return;
    }
    auto parsed = json::parse(body, {client->options.limits.max_error_bytes,
        static_cast<std::size_t>(client->options.policy->admission().error_json_depth)});
    if (auto* document = std::get_if<json::Document>(&parsed)) {
      if (retain_body) {
        observed_document = std::make_shared<const json::Document>(std::move(*document));
        classify(observed_document->root());
      } else classify(document->root());
    } else {
      auto& rejected = std::get<json::ParseError>(parsed);
      if (retain_body && rejected.code == json::ParseCode::DuplicateKey && rejected.context.root().valid())
        observed_document = std::make_shared<const json::Document>(std::move(rejected.context));
      // Ambiguous duplicate fields remain diagnostic, never policy authority.
      classify({});
    }
  }
  void body(std::string_view bytes) {
    const auto& limits = client->options.limits;
    if (!response) { fail_semantic(ErrorKind::ProtocolCorrupt, "transport.body.before_head"); return; }
    const bool http_error = response->value.status < 200 || response->value.status >= 300;
    // A download bound for a file is held to its own limit, not the response limit.
    if (!http_error && !sink_path.empty()) { sink(bytes); return; }
    const auto response_bound = response_limit();
    if (bytes.size() > response_bound - response_bytes) { fail_semantic(ErrorKind::ResourceLimit, "runtime.response.limit"); return; }
    response_bytes += bytes.size();
    if (http_error || !options.streaming) {
      const auto limit = http_error ? limits.max_error_bytes : response_bound;
      if (bytes.size() > limit - buffered.size()) {
        fail_semantic(ErrorKind::ResourceLimit, http_error ? "runtime.error_body.limit" : "runtime.response.limit");
        return;
      }
      buffered.append(bytes);
      return;
    }
    framer->feed(bytes, [this](const transport::SseFrame& frame) {
      if (options.stop_token.stop_requested()) {
        fail_semantic(ErrorKind::Cancelled);
        return false;
      }
      observed_document.reset();
      bool accepted = false;
      switch (family) {
        case Family::Chat: accepted = std::get<chat::Codec>(family_codec).frame(frame.event, frame.data); break;
        case Family::Messages: accepted = std::get<messages::Codec>(family_codec).frame(frame.event, frame.data); break;
        case Family::Responses: accepted = std::get<responses::Codec>(family_codec).frame(frame.event, frame.data); break;
        case Family::Gemini: accepted = std::get<gemini::Codec>(family_codec).frame(frame.event, frame.data); break;
        case Family::Interactions: accepted = std::get<interactions::Codec>(family_codec).frame(frame.event, frame.data); break;
        case Family::Endpoint: break;
      }
      if (accumulator->terminal()) {
        const auto* failed = std::get_if<Failure>(&*accumulator->outcome());
        if (failed && failed->error.kind == ErrorKind::RemoteFailure) inspect(frame.data);
      }
      return accepted;
    });
    if (framer->error() != transport::SseError::None) {
      fail_semantic(framer->error() == transport::SseError::ResourceLimit ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                    framer_reason(framer->error()));
    } else if (accumulator->terminal()) {
      // Semantic failure is already decided; cancellation only harvests wire evidence.
      cancel_attempt();
      std::lock_guard lock(mutex);
      accepting = false;
      body_input.clear();
      statistics.queued_bytes = statistics.queued_chunks = 0;
      paused = false;
    }
  }
  void done(transport::Result wire) {
    {
      std::lock_guard lock(mutex);
      accepting = false;
      const auto extra = wire.attempt.transport_internal_resends;
      attempts = extra > std::numeric_limits<std::uint32_t>::max() - attempts
          ? std::numeric_limits<std::uint32_t>::max() : attempts + extra;
      statistics.attempts = attempts;
    }
    reset_attempt();
    terminal_wire = wire;
    const bool semantic_failure_decided = accumulator->terminal();
    const bool http_error = (wire.http_status > 0 && (wire.http_status < 200 || wire.http_status >= 300)) ||
        (response && (response->value.status < 200 || response->value.status >= 300));
    if (http_error) inspect(buffered, true);
    const bool normal = wire.status == transport::Status::Completed && !stopping_error && !http_error;
    Error close_error{ErrorKind::Transport, {}};
    if (!normal) {
      if (stopping_error) close_error = *stopping_error;
      else {
        ensure_head_inspected();
        close_error = classify_failure(wire, response_info, {}, semantic_output, attempts, fast_now());
      }
    }
    if (!accumulator->terminal()) {
      if (http_error) {
        if (observed_document) accumulator->accept(RawWire{std::string(http_error_event), observed_document}, &close_error);
        if (!accumulator->terminal()) accumulator->accept(Fail{close_error});
      }
      else if (options.streaming) {
        // Validate a dangling multi-byte sequence only when the stream really ended. A stall bound, reset or
        // truncation cuts it wherever it was, and that is the transport's error, not malformed server output.
        if (normal) framer->finish();
        if (framer->error() != transport::SseError::None)
          fail_semantic(framer->error() == transport::SseError::ResourceLimit ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                        framer_reason(framer->error()));
        else {
          switch (family) {
            case Family::Chat: std::get<chat::Codec>(family_codec).finish({normal, close_error.kind}); break;
            case Family::Messages: std::get<messages::Codec>(family_codec).finish({normal, close_error.kind}); break;
            case Family::Responses: std::get<responses::Codec>(family_codec).finish({normal, close_error.kind}); break;
            case Family::Gemini: std::get<gemini::Codec>(family_codec).finish({normal, close_error.kind}); break;
            case Family::Interactions: std::get<interactions::Codec>(family_codec).finish({normal, close_error.kind}); break;
            case Family::Endpoint: break;
          }
        }
      } else {
        if (endpoint_codec) {
          endpoints::Close ended{normal, close_error.kind, {}};
          ended.upload_sha256 = wire.upload_sha256.empty() ? memory_upload_sha256 : wire.upload_sha256;
          ended.status = response ? response->value.status : 0;
          if (response) for (const auto& header : response->value.headers) ended.headers.emplace_back(header.name, header.value);
          if (!sink_path.empty() && normal) {
            ended.sink.emplace();
            if (!sink_file) ended.sink->path = sink_path;  // nothing arrived: the codec refuses an empty download
            else if (!close_sink(*ended.sink)) fail_semantic(ErrorKind::ResourceLimit, "runtime.sink.write_failed");
          }
          if (!accumulator->terminal()) endpoint_codec->buffered(buffered, std::move(ended));
        } else {
          switch (family) {
            case Family::Chat: std::get<chat::Codec>(family_codec).buffered(buffered, {normal, close_error.kind}); break;
            case Family::Messages: std::get<messages::Codec>(family_codec).buffered(buffered, {normal, close_error.kind}); break;
            case Family::Responses: std::get<responses::Codec>(family_codec).buffered(buffered, {normal, close_error.kind}); break;
            case Family::Gemini: std::get<gemini::Codec>(family_codec).buffered(buffered, {normal, close_error.kind}); break;
            case Family::Interactions: std::get<interactions::Codec>(family_codec).buffered(buffered, {normal, close_error.kind}); break;
            case Family::Endpoint: break;
          }
        }
        if (accumulator->terminal()) {
          const auto* failure = std::get_if<Failure>(&*accumulator->outcome());
          if (failure && (failure->error.kind == ErrorKind::RemoteFailure ||
              (!normal && !semantic_output && (failure->error.kind == ErrorKind::Transport ||
                                               failure->error.kind == ErrorKind::Truncated))))
            inspect(buffered);
        }
      }
    }
    if (!accumulator->terminal()) accumulator->accept(Fail{error_for(ErrorKind::ProtocolCorrupt, "runtime.outcome.undecided")});
    auto outcome = accumulator->take_outcome();
    // The decoder accepted the download: only now does it replace the file the caller named.
    if (sink_whole && std::holds_alternative<Completion>(*outcome) && !commit_sink())
      outcome = Outcome{Failure{error_for(ErrorKind::ResourceLimit, "runtime.sink.write_failed"), {}}};
    if (auto* failure = std::get_if<Failure>(&*outcome)) {
      if (!sink_path.empty()) discard_sink();
      if (!semantic_failure_decided && !normal && failure->error.kind == close_error.kind)
        failure->error = close_error;
      ensure_head_inspected();
      failure->error = classify_failure(wire, response_info, failure->error, semantic_output, attempts, fast_now());
      bool available;
      double random;
      {
        std::lock_guard lock(client->mutex);
        available = client->bucket.available(fast_now());
        random = available && options.retry->enabled ? client->random01() : 0;
      }
      auto retry = *options.retry;
      // A read (a job's poll or download) has no charge to duplicate.
      if (read_only) retry.allow_duplicate_billing_risk = true;
      // An endpoint call the provider charges for once it accepts it is attempted again only when it never
      // reached the provider, or when the provider refused it before accepting it: a complete 429 or 503 answer
      // (D6). The refusal needs no duplicate-billing opt-in, and the opt-in lets no other failure through.
      const bool refused = charge_on_accept && wire.status == transport::Status::Completed &&
          (failure->error.http_status == 429 || failure->error.http_status == 503);
      if (refused && failure->error.retry_safety == RetrySafety::PossiblyAccepted)
        failure->error.retry_safety = RetrySafety::RejectedBeforeOutput;
      const bool repeatable = !charge_on_accept || refused || failure->error.retry_safety == RetrySafety::NotSent;
      auto at = available && repeatable ? retry_at(failure->error, retry, attempts, fast_now(), deadline, random) : std::nullopt;
      if (at) {
        prior_usage_unknown = prior_usage_unknown || !prior_attempt_proves_no_usage(*failure);
        pending_failure = std::move(outcome);
        stage = Stage::Backoff;
        family_codec.emplace<std::monostate>(); endpoint_codec.reset(); accumulator.reset(); framer.reset();
        terminal_wire.reset();
        buffered.clear(); response.reset();
        arm_retry_timer(*at);
        bool notify = false;
        {
          std::lock_guard lock(mutex);
          statistics.backing_off = true;
          notify = join_waiters > 0;
        }
        if (notify) joined.notify_all();
        return;
      }
    }
    deliver(std::move(*outcome));
  }
  void deliver(Outcome outcome) {
    if (!prior_raw_events.empty()) {
      auto& observations = std::visit([](auto& value) -> std::vector<RawWire>& {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, Completion>) return value.raw_events;
        else return value.partial.raw_events;
      }, outcome);
      if (observations.size() > prior_raw_events.max_size() - prior_raw_events.size())
        throw std::length_error("runtime raw observation extent exceeded");
      prior_raw_events.reserve(prior_raw_events.size() + observations.size());
      prior_raw_events.insert(prior_raw_events.end(), std::make_move_iterator(observations.begin()),
          std::make_move_iterator(observations.end()));
      observations = std::move(prior_raw_events);
    }
    if (auto* completion = std::get_if<Completion>(&outcome)) {
      completion->attempt.attempts = attempts;
      completion->attempt.prior_usage_unknown = prior_usage_unknown;
      if (terminal_wire) {
        const auto& observed = terminal_wire->attempt;
        completion->attempt.request_may_have_left = observed.reached >= transport::Stage::RequestStarted;
        completion->attempt.request_body_bytes = observed.request_body_bytes;
        completion->attempt.response_head_seen = observed.response_head_seen;
        completion->attempt.transport_internal_resends = observed.transport_internal_resends;
      }
    } else std::get<Failure>(outcome).error.attempt.prior_usage_unknown = prior_usage_unknown;
    {
      std::lock_guard lock(mutex);
      accepting = false;
      result = std::make_shared<const Outcome>(std::move(outcome));
      stage = Stage::Terminal;
      statistics.backing_off = false;
      body_input.clear(); head_input.reset(); done_input.reset();
      statistics.queued_bytes = statistics.queued_chunks = 0;
    }
    deadline_timer.reset();
    retry_timer.reset();
    cancel_attempt();
    reset_attempt();
    // A stop callback may be executing cancel(). Never destroy its registration
    // while holding mutex, which that callback needs to leave.
    stop_callback.reset();
    RuntimeScope scope;
    if (callbacks.on_outcome) {
      const auto before = executor ? fast_now() : SteadyTime{};
      bool threw = false;
      try { callbacks.on_outcome(result); } catch (...) { threw = true; }
      if (client) note_callback(before, threw);
    }
    callbacks = {};
    family_codec.emplace<std::monostate>(); endpoint_codec.reset(); accumulator.reset(); framer.reset();
    pending_failure.reset(); response.reset(); terminal_wire.reset();
    std::string{}.swap(buffered);
    request = {}; native_context.reset();
    auto owner = std::move(client);
    if (owner && admitted) owner->release(this);
    bool notify = false;
    {
      std::lock_guard lock(mutex);
      finished = true;
      notify = join_waiters > 0;
    }
    if (notify) joined.notify_all();
  }
  void run() noexcept {
    RuntimeScope scope;
    // Drain a small bounded batch without returning through the executor for
    // every body chunk and terminal wire event. Each step still rechecks stop
    // controls; the bound preserves scheduling opportunities for other actors.
    constexpr unsigned max_steps = 4;
    for (unsigned steps = 0; ; ++steps) {
      try { step(); }
      catch (const CallbackAbort&) {
        stopping_error = error_for(ErrorKind::Misuse);
        fail_semantic(ErrorKind::Misuse);
        if (!has_attempt()) finish_interrupted();
      } catch (const StopObserved&) {
        bool cancelled;
        { std::lock_guard lock(mutex); cancelled = cancellation; }
        stop(cancelled ? ErrorKind::Cancelled : ErrorKind::DeadlineExceeded);
        // A callback can interrupt decoding the already-final wire event.
        if (stage == Stage::InFlight && !has_attempt()) finish_interrupted();
      } catch (...) {
        if (stage != Stage::Terminal) {
          stopping_error = error_for(ErrorKind::ResourceLimit);
          cancel_attempt();
          deliver(Outcome{Failure{*stopping_error, {}}});
        }
      }
      bool again;
      {
        std::lock_guard lock(mutex);
        again = !finished && (head_input || !body_input.empty() || done_input || input_error ||
            control_pending || retry_fired);
        if (!again) scheduled = false;
      }
      if (!again) return;
      // Keep scheduled set throughout the batch and the queued continuation,
      // so producers cannot start a second concurrent actor.
      if (steps + 1 == max_steps) { post_actor(); return; }
    }
  }
  void finish_interrupted() {
    if (!accumulator->terminal()) accumulator->accept(Fail{*stopping_error});
    auto outcome = accumulator->take_outcome();
    if (auto* failure = std::get_if<Failure>(&*outcome)) {
      if (terminal_wire) {
        ensure_head_inspected();
        failure->error = classify_failure(*terminal_wire, response_info, failure->error,
            semantic_output, attempts, fast_now());
      } else {
        failure->error.attempt.attempts = attempts;
        failure->error.retry_safety = semantic_output ? RetrySafety::OutputObserved : RetrySafety::PossiblyAccepted;
      }
    }
    deliver(std::move(*outcome));
  }
  void step() {
    if (stage == Stage::Terminal) return;
    if (initial_error) {
      deliver(Outcome{Failure{std::move(*initial_error), {}}});
      return;
    }
    bool cancelled, expired, retry;
    std::optional<ErrorKind> failure;
    std::optional<Head> head;
    {
      std::lock_guard lock(mutex);
      cancelled = cancellation;
      expired = deadline_fired || fast_now() >= deadline;
      retry = std::exchange(retry_fired, false);
      failure = std::exchange(input_error, {});
      control_pending = false;
      head = std::move(head_input); head_input.reset();
    }
    if (head) { response = std::move(head); head_inspected = false; }
    if (failure && accumulator)
      fail_semantic(*failure, *failure == ErrorKind::ProtocolCorrupt ? "transport.head.duplicate" : std::string_view{});
    if (cancelled || expired) {
      stop(cancelled ? ErrorKind::Cancelled : ErrorKind::DeadlineExceeded);
      if (stage == Stage::Terminal) return;
    }
    if (stage == Stage::Initial) {
      arm_deadline_timer();
      dispatch();
      return;
    }
    if (stage == Stage::Backoff) {
      if (retry) {
        retry_timer.reset();
        dispatch();
        if (pending_failure) deliver(std::move(*pending_failure));
      }
      return;
    }
    std::string single_buffered;
    std::vector<std::string> buffered_chunks;
    std::array<std::string, 8> stream_batch;
    std::size_t stream_count = 0;
    std::optional<transport::Result> completed;
    bool resume = false;
    {
      std::lock_guard lock(mutex);
      if (!body_input.empty()) {
        if (!options.streaming && sink_path.empty()) {
          if (body_input.size() == 1) {
            single_buffered = body_input.pop_front();
            statistics.queued_bytes -= single_buffered.size();
          } else {
            buffered_chunks.reserve(body_input.size());
            while (!body_input.empty()) {
              auto chunk = body_input.pop_front();
              statistics.queued_bytes -= chunk.size();
              buffered_chunks.push_back(std::move(chunk));
            }
          }
          statistics.queued_chunks = 0;
          if (done_input) { completed = std::move(done_input); done_input.reset(); }
        } else {
          while (!body_input.empty() && stream_count < stream_batch.size()) {
            auto chunk = body_input.pop_front();
            statistics.queued_bytes -= chunk.size();
            stream_batch[stream_count++] = std::move(chunk);
          }
          statistics.queued_chunks = body_input.size();
        }
      } else if (done_input) { completed = std::move(done_input); done_input.reset(); }
      if (paused && accepting && body_input.size() < client->options.limits.queued_body_chunks &&
          paused_bytes <= client->options.limits.queued_body_bytes - statistics.queued_bytes) {
        paused = false;
        resume = true;
      }
    }
    if (!single_buffered.empty()) {
      if (!stopping_error && !accumulator->terminal()) {
        const bool http_error = !response || response->value.status < 200 || response->value.status >= 300;
        if (!http_error && buffered.empty()) {
          const auto response_bound = response_limit();
          if (single_buffered.size() > response_bound - response_bytes) {
            fail_semantic(ErrorKind::ResourceLimit, "runtime.response.limit");
          } else {
            response_bytes += single_buffered.size();
            buffered = std::move(single_buffered);
          }
        } else {
          body(single_buffered);
        }
      }
    } else if (!buffered_chunks.empty()) {
      for (const auto& chunk : buffered_chunks) {
        if (!chunk.empty() && !stopping_error && !accumulator->terminal()) body(chunk);
      }
    } else if (stream_count > 0) {
      for (std::size_t i = 0; i < stream_count; ++i) {
        if (stopping_error || accumulator->terminal() || stop_signaled.load(std::memory_order_acquire)) break;
        if (!stream_batch[i].empty()) body(stream_batch[i]);
      }
    }
    if (resume && !completed && has_attempt() && !stopping_error && !accumulator->terminal() &&
        !stop_signaled.load(std::memory_order_acquire))
      resume_attempt();
    if (completed) done(std::move(*completed));
  }
};

void run_operation(OperationState& op) noexcept { op.run(); }
void fire_operation_timer(OperationState& op, bool retry) { op.timer(retry); }

void ClientState::add_active(const std::shared_ptr<OperationState>& operation) {
  if (operation->in_active) return;
  operation->active_idx = active.size();
  operation->in_active = true;
  active.push_back(operation);
}
void ClientState::erase_active(OperationState* operation) noexcept {
  if (!operation->in_active) return;
  const std::size_t idx = operation->active_idx;
  const std::size_t last = active.size() - 1;
  if (idx != last) {
    active[idx] = std::move(active[last]);
    active[idx]->active_idx = idx;
  }
  active.pop_back();
  operation->in_active = false;
  operation->active_idx = std::numeric_limits<std::size_t>::max();
}
void ClientState::close_resources() noexcept {
  {
    std::lock_guard lock(mutex);
    if (closing) return;
    closing = true;
  }
  transport->shutdown();
  executor->shutdown();
  {
    std::lock_guard lock(mutex);
    closed = true;
  }
  drained.notify_all();
}
void ClientState::release(OperationState* operation) {
  bool close;
  bool notify;
  {
    std::lock_guard lock(mutex);
    erase_active(operation);
    notify = stopping && active.empty();
    close = notify && asynchronous_shutdown;
  }
  if (notify) drained.notify_all();
  if (close) {
    if (sp::transport::on_io_thread()) {
      try {
        executor->post([self = shared_from_this()] { self->close_resources(); });
        return;
      } catch (...) {
      }
    }
    close_resources();
  }
}
void ClientState::shutdown() noexcept {
  const bool asynchronous = in_thread();
  const bool pumped = executor->host_pumped();
  std::vector<std::shared_ptr<OperationState>> operations;
  bool empty;
  {
    std::lock_guard lock(mutex);
    stopping = true;
    // The cancelled operations of a host-pumped executor finish when the host runs it again, so the destructor cannot
    // wait for them: the last one to finish closes the resources.
    asynchronous_shutdown = asynchronous_shutdown || asynchronous || (pumped && !active.empty());
    operations = active;
    empty = active.empty();
  }
  for (const auto& operation : operations) operation->cancel();
  if (asynchronous) {
    if (empty) executor->post([self = shared_from_this()] { self->close_resources(); });
    return;
  }
  if (pumped && !empty) return;
  {
    std::unique_lock lock(mutex);
    drained.wait(lock, [this] { return active.empty(); });
  }
  close_resources();
  std::unique_lock lock(mutex);
  drained.wait(lock, [this] { return closed; });
}

#if SP_BUILD_THREADS
std::shared_ptr<Executor> make_pool_executor(std::size_t workers) {
  return std::make_shared<PoolExecutor>(workers);
}
#else
// A single-thread build has no worker threads to make: the host supplies the executor.
std::shared_ptr<Executor> make_pool_executor(std::size_t) {
  throw descriptor::ConfigError{"/executor", "a host-supplied executor (this build has no threads)", 1, "runtime options rejected"};
}
#endif

Client ClientAccess::make(descriptor::ValidatedDescriptor descriptor, Options options,
                          std::shared_ptr<Executor> executor, std::shared_ptr<AttemptTransport> transport,
                          std::function<double()> random01, RealTransportFactory real_transport) {
  validate(descriptor, options);
  if (!transport && !real_transport)
    throw descriptor::ConfigError{"/transport", "a transport backend", 1, "runtime options rejected"};
  if (!executor) executor = make_pool_executor(options.workers);
  if (!transport) {
    auto wire = options.transport;
    // libcurl keeps idle connections only up to this many; it must cover every operation the client may
    // run at once, or a burst of that size reconnects (a TLS handshake each) after the previous one drained.
    if (wire.connection_cache_size == 0) wire.connection_cache_size = options.limits.max_operations;
    if (wire.resolve) {
      auto resolve = std::move(wire.resolve);
      wire.resolve = [resolve = std::move(resolve)](const std::string& host) {
        RuntimeScope scope;
        return resolve(host);
      };
    }
    transport = real_transport(std::move(wire));
  }
  return Client(std::make_shared<ClientState>(std::move(descriptor), std::move(options),
      std::move(executor), std::move(transport), std::move(random01)));
}
PreparedRequest ClientAccess::prepare_control(Client& client, Request request, RunOptions options,
                                             std::function<bool(std::string&)> transform) {
  auto preparation = client.prepare(std::move(request), std::move(options));
  if (preparation.error() || !transform) return preparation;
  auto& state = *preparation.state_;
  const auto digest = [](std::string_view bytes) { return crypto::sha256(bytes); };
  const auto before = digest(state.request.body);
  std::optional<ErrorKind> error;
  try {
    if (!transform(state.request.body)) error = ErrorKind::InvalidRequest;
    const auto& resources = state.client->descriptor.policy()->resources();
    const auto ceiling = state.family == OperationState::Family::Chat
        ? resources.chat_text_request_bytes : resources.request_bytes;
    if (state.request.body.size() > ceiling) error = ErrorKind::ResourceLimit;
  } catch (...) { error = ErrorKind::InvalidRequest; }
  if (before != digest(state.request.body)) {
    if (state.native_context) state.native_context = state.native_context->decoding_only();
    // A private qualification control changed the actual body: original typed
    // cap/invocation proofs cannot authorize a bounded ordinary dispatch.
    state.prepared_max_output_tokens.reset();
    state.prepared_model_invocation_limit.reset();
    state.facts = {};
    state.prepared_cache_marks = {};
  }
  if (error) {
    state.initial_error = error_for(*error);
    state.initial_error->retry_safety = RetrySafety::NotSent;
  }
  return preparation;
}
OperationStats ClientAccess::stats(const Operation& operation) {
  if (!operation.state_) return {};
  std::lock_guard lock(operation.state_->mutex);
  return operation.state_->statistics;
}
bool ClientAccess::wait_for_backoff(const Operation& operation, std::chrono::milliseconds timeout) {
  auto state = operation.state_;
  if (!state || runtime_depth || pool_thread || transport::on_io_thread() ||
      (state->executor && state->executor->in_thread()))
    return false;
  std::unique_lock lock(state->mutex);
  ++state->join_waiters;
  struct WaiterGuard {
    std::uint32_t& count;
    ~WaiterGuard() { --count; }
  } guard{state->join_waiters};
  state->joined.wait_for(lock, timeout, [&] { return state->statistics.backing_off || state->finished; });
  return state->statistics.backing_off;
}
}  // namespace sp::runtime::detail

namespace sp::runtime {
Options::Options(configuration::PolicySnapshot snapshot) : policy(std::move(snapshot)) {
  if (!policy) throw descriptor::ConfigError{"/policy", "admitted runtime snapshot", 1, "runtime options rejected"};
  const auto& values = policy->defaults();
  workers = values.workers;
  transport.io_threads = static_cast<unsigned>(values.io_threads);
  transport.resolver_threads = static_cast<unsigned>(values.resolver_threads);
  transport.max_host_connections = static_cast<long>(values.max_host_connections);
  transport.max_head_bytes = values.max_head_bytes;
  transport.dns_ttl = std::chrono::seconds(values.dns_ttl_seconds);
  default_timeout = std::chrono::milliseconds(values.default_timeout_ms);
  slow_callback_threshold = std::chrono::milliseconds(values.slow_callback_threshold_ms);
  retry_tokens = values.retry_tokens;
  retry_tokens_per_second = values.retry_tokens_per_second;
  limits.max_operations = values.max_operations;
  limits.queued_body_chunks = values.queued_body_chunks;
  limits.queued_body_bytes = values.queued_body_bytes;
  limits.max_response_bytes = values.max_response_bytes;
  limits.max_error_bytes = values.max_error_bytes;
  limits.semantic.max_parts = values.semantic_max_parts;
  limits.semantic.max_content_bytes = values.semantic_max_content_bytes;
  limits.semantic.max_tool_bytes = values.semantic_max_tool_bytes;
  limits.semantic.max_json_depth = values.semantic_max_json_depth;
  limits.sse.max_line_bytes = values.sse_max_line_bytes;
  limits.sse.max_event_bytes = values.sse_max_event_bytes;
  limits.sse.max_total_bytes = values.sse_max_total_bytes;
}
AdmissionError::AdmissionError(ErrorKind kind) {
  auto error = detail::error_for(kind);
  error.retry_safety = RetrySafety::NotSent;
  outcome_ = std::make_shared<const Outcome>(Failure{std::move(error), {}});
}
const char* AdmissionError::what() const noexcept { return "runtime admission rejected"; }

Operation::Operation(std::shared_ptr<detail::OperationState> state) : state_(std::move(state)) {}
Operation::~Operation() { cancel(); }
Operation::Operation(Operation&& other) noexcept : state_(std::move(other.state_)) {}
Operation& Operation::operator=(Operation&& other) noexcept {
  if (this != &other) { cancel(); state_ = std::move(other.state_); }
  return *this;
}
void Operation::cancel() noexcept { if (state_) state_->cancel(); }
void Operation::detach() noexcept { state_.reset(); }
bool Operation::valid() const noexcept { return bool(state_); }
Result Operation::join() const {
  auto state = state_;
  if (!state) return detail::misuse_result();
  if (auto refused = detail::blocking_refused(state->executor.get())) return refused;
  std::unique_lock lock(state->mutex);
  ++state->join_waiters;
  struct WaiterGuard {
    std::uint32_t& count;
    ~WaiterGuard() { --count; }
  } guard{state->join_waiters};
  state->joined.wait(lock, [&] { return state->finished; });
  return state->result;
}

InterfaceContract interface_contract() noexcept {
  const auto core = ::sp::core_interface_contract();
  // Literal implementation revision is independent of the consumer's headers.
  if (core.revision != 7 || codec_interface_revision() != 7 || descriptor::interface_revision() != 7) return {0, 0};
  return {7, core.capabilities | capability::TypedRuntime | capability::PreparedAdmission |
      capability::CompleteAttemptEvidence | capability::HostSeam | capability::EndpointCostBounds};
}
const char* InterfaceContractError::what() const noexcept {
  return "SchemaProvider loaded interface contract is unsupported";
}
void require_interface_contract(std::uint32_t expected_revision, std::uint64_t required_capabilities) {
  const auto actual = interface_contract();
  if (actual.revision != expected_revision ||
      (actual.capabilities & required_capabilities) != required_capabilities)
    throw InterfaceContractError();
}
Client::Client(descriptor::ValidatedDescriptor descriptor, Options options, std::shared_ptr<Executor> executor,
               std::shared_ptr<HostTransport> transport)
    : Client((require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider),
              detail::ClientAccess::make(std::move(descriptor), std::move(options), std::move(executor), std::move(transport)))) {}
Client::Client(std::shared_ptr<detail::ClientState> state) : state_(std::move(state)) {}
Client::~Client() { if (state_) state_->shutdown(); }
Client::Client(Client&& other) noexcept : state_(std::move(other.state_)) {}
Client& Client::operator=(Client&& other) noexcept {
  if (this != &other) {
    if (state_) state_->shutdown();
    state_ = std::move(other.state_);
  }
  return *this;
}
PreparedRequest::PreparedRequest(std::shared_ptr<detail::OperationState> state)
    : state_(std::move(state)) {}
PreparedRequest::~PreparedRequest() { release(); }
PreparedRequest::PreparedRequest(PreparedRequest&& other) noexcept
    : state_(std::move(other.state_)) {}
PreparedRequest& PreparedRequest::operator=(PreparedRequest&& other) noexcept {
  if (this != &other) {
    release();
    state_ = std::move(other.state_);
  }
  return *this;
}
void PreparedRequest::release() noexcept {
  if (!state_) return;
  auto client = state_->client;
  if (client) {
    std::lock_guard lock(client->mutex);
    if (state_->prepared) {
      --client->prepared_operations;
      state_->prepared = false;
    }
  }
  state_.reset();
}
bool PreparedRequest::valid() const noexcept { return state_ && state_->prepared; }
const Error* PreparedRequest::error() const noexcept {
  return state_ && state_->initial_error ? &*state_->initial_error : nullptr;
}
std::string_view PreparedRequest::family() const noexcept {
  return state_ && state_->client ? state_->client->descriptor.family() : std::string_view{};
}
std::string_view PreparedRequest::model() const noexcept {
  return state_ ? state_->prepared_model : std::string_view{};
}
std::string_view PreparedRequest::encoded_body() const noexcept {
  return state_ ? state_->request.body : std::string_view{};
}
SteadyTime PreparedRequest::deadline() const noexcept {
  return state_ ? state_->deadline : SteadyTime{};
}
const descriptor::ValidatedDescriptor* PreparedRequest::descriptor() const noexcept {
  return state_ && state_->client ? &state_->client->descriptor : nullptr;
}
const RetryPolicy* PreparedRequest::retry_policy() const noexcept {
  return state_ && state_->options.retry ? &*state_->options.retry : nullptr;
}
std::optional<std::uint64_t> PreparedRequest::max_output_tokens() const noexcept {
  return state_ ? state_->prepared_max_output_tokens : std::nullopt;
}
const Limits* PreparedRequest::limits() const noexcept {
  return state_ && state_->client ? &state_->client->options.limits : nullptr;
}
const NativeContext* PreparedRequest::native_context() const noexcept {
  return state_ ? state_->native_context.get() : nullptr;
}
std::optional<std::uint64_t> PreparedRequest::model_invocation_limit() const noexcept {
  return state_ ? state_->prepared_model_invocation_limit : std::nullopt;
}
const RequestFacts& PreparedRequest::facts() const noexcept {
  static const RequestFacts none;
  return state_ ? state_->facts : none;
}
const CacheMarkReport& PreparedRequest::cache_marks() const noexcept {
  static const CacheMarkReport none;
  return state_ ? state_->prepared_cache_marks : none;
}
std::string_view PreparedRequest::endpoint() const noexcept {
  return state_ ? std::string_view(state_->endpoint) : std::string_view{};
}
const EndpointFacts& PreparedRequest::endpoint_facts() const noexcept {
  static const EndpointFacts none;
  return state_ ? state_->endpoint_facts : none;
}
std::string_view PreparedRequest::method() const noexcept {
  return state_ ? std::string_view(state_->request.method) : std::string_view{};
}
std::string_view PreparedRequest::url() const noexcept {
  return state_ ? std::string_view(state_->request.url) : std::string_view{};
}
namespace {
template <class EncodeFn>
std::shared_ptr<detail::OperationState> prepare_operation(
    const std::shared_ptr<detail::ClientState>& client, RunOptions options,
    bool admit_active, std::optional<ErrorKind>& admission, EncodeFn&& encode,
    SteadyTime* out_now = nullptr) {
  if (!client) { admission = ErrorKind::Misuse; return {}; }
  if (!options.retry) options.retry = client->default_retry;
  const auto now = client->fast_now();
  if (out_now) *out_now = now;
  const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyTime::max() - now);
  const auto deadline = options.deadline.value_or(client->options.default_timeout >= room
      ? SteadyTime::max() - SteadyTime::duration{1} : now + client->options.default_timeout);
  auto operation = std::make_shared<detail::OperationState>(client, std::move(options), Callbacks{}, deadline);
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping) admission = ErrorKind::Cancelled;
    else if (client->active.size() >= client->options.limits.max_operations ||
             client->prepared_operations >= client->options.limits.max_operations - client->active.size())
      admission = ErrorKind::ResourceLimit;
    else if (admit_active) {
      client->add_active(operation);
      operation->admitted = true;
    } else {
      ++client->prepared_operations;
      operation->prepared = true;
    }
  }
  if (admission) return {};
  struct SlotGuard {
    detail::ClientState& owner;
    detail::OperationState& op;
    bool admit_active;
    bool committed = false;
    ~SlotGuard() {
      if (committed) return;
      if (admit_active) {
        owner.release(&op);
      } else {
        std::lock_guard lock(owner.mutex);
        if (op.prepared) {
          --owner.prepared_operations;
          op.prepared = false;
        }
      }
    }
  } slot_guard{*client, *operation, admit_active};
  std::optional<Error> error;
  const auto& retry_ceiling = client->options.policy->admission();
  const auto& stall_ceiling = retry_ceiling.default_timeout_ms;
  if (!detail::valid_retry_policy(*operation->options.retry) || deadline == SteadyTime::max() ||
      (operation->options.connect_timeout && !detail::valid_stall_bound(*operation->options.connect_timeout, stall_ceiling)) ||
      (operation->options.first_byte_timeout && !detail::valid_stall_bound(*operation->options.first_byte_timeout, stall_ceiling)) ||
      (operation->options.idle_timeout && !detail::valid_stall_bound(*operation->options.idle_timeout, stall_ceiling)) ||
      operation->options.retry->max_attempts > retry_ceiling.retry_max_attempts ||
      static_cast<std::uint64_t>(operation->options.retry->base_delay.count()) > retry_ceiling.retry_base_delay_ms ||
      static_cast<std::uint64_t>(operation->options.retry->max_delay.count()) > retry_ceiling.retry_max_delay_ms)
    error = detail::error_for(ErrorKind::InvalidRequest);
  else if (operation->options.stop_token.stop_requested()) error = detail::error_for(ErrorKind::Cancelled);
  else if (now >= deadline) error = detail::error_for(ErrorKind::DeadlineExceeded);
  try {
    if (!error) encode(*operation, error);
    if (!error) {
      auto& wire = operation->request;
      wire.deadline = deadline;
      // Resolved here, once, so every attempt (and any backend) sees the same effective bounds:
      // the per-run override, else the client-wide default. Zero means disabled.
      wire.connect_timeout = operation->options.connect_timeout.value_or(client->options.transport.connect_timeout);
      wire.first_byte_timeout = operation->options.first_byte_timeout.value_or(client->options.transport.first_byte_timeout);
      wire.idle_timeout = operation->options.idle_timeout.value_or(client->options.transport.idle_timeout);
      wire.http_version = client->options.http_version;
      wire.ca_file = client->options.ca_file;
    }
  } catch (...) { error = detail::error_for(ErrorKind::ResourceLimit); }
  if (error) {
    error->safe_message = detail::safe_message(error->kind);
    error->retry_safety = RetrySafety::NotSent;
    operation->initial_error = std::move(error);
  }
  slot_guard.committed = true;
  return operation;
}

void encode_family_request(const std::shared_ptr<detail::ClientState>& client, const Request& request,
                           detail::OperationState& state, std::optional<Error>& error,
                           bool collect_facts) {
  auto* operation = &state;
  if (!error) std::visit([&](const auto& typed) {
    using T = std::decay_t<decltype(typed)>;
    operation->prepared_model = typed.model;
    operation->family = std::is_same_v<T, chat::Request> ? detail::OperationState::Family::Chat :
        std::is_same_v<T, messages::Request> ? detail::OperationState::Family::Messages :
        std::is_same_v<T, responses::Request> ? detail::OperationState::Family::Responses :
        std::is_same_v<T, gemini::Request> ? detail::OperationState::Family::Gemini :
        detail::OperationState::Family::Interactions;
    auto encoded = [&] {
      if constexpr (std::is_same_v<T, chat::Request>) return chat::encode(client->descriptor, typed, operation->options.streaming);
      else if constexpr (std::is_same_v<T, messages::Request>) return messages::encode(client->descriptor, typed, operation->options.streaming);
      else if constexpr (std::is_same_v<T, responses::Request>) return responses::encode(client->descriptor, typed, operation->options.streaming);
      else if constexpr (std::is_same_v<T, gemini::Request>) return gemini::encode(client->descriptor, typed, operation->options.streaming);
      else return interactions::encode(client->descriptor, typed, operation->options.streaming);
    }();
    if (auto* failure = std::get_if<Error>(&encoded)) {
      error = std::move(*failure);
      // The encoder's text is replaced by the generic text of its kind below; its reason names the check.
      return;
    }
    auto& value = std::get<0>(encoded);
    // The descriptor's scheme, else its family policy's for its origin.
    if (const auto* refused = std::get_if<Error>(&client->cached_credential)) {
      error = *refused;
      return;
    }
    const auto& credential_header = std::get<0>(client->cached_credential);
    auto& wire = operation->request;
    wire.method = std::move(value.method);
    const auto& cached_url = operation->options.streaming ? client->cached_streaming_url : client->cached_buffered_url;
    wire.url = cached_url.empty() ? std::string(client->descriptor.base_url()) + value.path : cached_url;
    wire.body = std::move(value.body);
    operation->prepared_max_output_tokens = value.max_output_tokens;
    operation->prepared_model_invocation_limit = value.model_invocation_limit;
    if (collect_facts) operation->facts = detail::request_facts(client->descriptor, typed);
    operation->prepared_cache_marks = value.cache_marks;
    wire.headers.reserve(value.headers.size() + (credential_header ? 1 : 0));
    for (auto& header : value.headers) wire.headers.push_back({std::move(header.first), std::move(header.second)});
    if (credential_header) wire.headers.push_back({credential_header->first, credential_header->second});
    operation->native_context = std::move(value.context);
  }, request);
}
}  // namespace
Operation Client::start(Request request, RunOptions options, Callbacks callbacks) {
  require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider);
  auto client = state_;
  std::optional<ErrorKind> admission;
  SteadyTime start_now{};
  auto operation = prepare_operation(client, std::move(options), true, admission,
      [&](detail::OperationState& state, std::optional<Error>& error) {
        encode_family_request(client, request, state, error, false);
      }, &start_now);
  if (admission) throw AdmissionError(*admission);
  struct Publication {
    detail::ClientState& owner;
    detail::OperationState& operation;
    bool published = false;
    ~Publication() {
      if (published) return;
      operation.deadline_timer.reset();
      operation.cancel_attempt();
      operation.reset_attempt();
      {
        std::lock_guard lock(operation.mutex);
        operation.accepting = false;
        operation.ready = false;
        operation.scheduled = false;
        operation.finished = true;
      }
      operation.stop_callback.reset();
      owner.release(&operation);
    }
  } publication{*client, *operation};
  operation->callbacks = std::move(callbacks);
  try { operation->activate(start_now); }
  catch (...) { throw AdmissionError(ErrorKind::ResourceLimit); }
  publication.published = true;
  return Operation(std::move(operation));
}
Operation Client::start(PreparedRequest preparation, Callbacks callbacks) {
  require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider);
  auto client = state_;
  auto& operation = preparation.state_;
  if (!client || !operation || operation->client != client || !operation->prepared)
    throw AdmissionError(ErrorKind::Misuse);
  {
    std::lock_guard lock(client->mutex);
    if (client->stopping) throw AdmissionError(ErrorKind::Cancelled);
    client->add_active(operation);
    --client->prepared_operations;
    operation->prepared = false;
    operation->admitted = true;
  }
  struct Publication {
    detail::ClientState& owner;
    detail::OperationState& operation;
    bool published = false;
    ~Publication() {
      if (published) return;
      operation.deadline_timer.reset();
      operation.cancel_attempt();
      operation.reset_attempt();
      {
        std::lock_guard lock(operation.mutex);
        operation.accepting = false;
        operation.ready = false;
        operation.scheduled = false;
        operation.finished = true;
      }
      operation.stop_callback.reset();
      owner.release(&operation);
    }
  } publication{*client, *operation};
  operation->callbacks = std::move(callbacks);
  try { operation->activate(client->fast_now()); }
  catch (...) { throw AdmissionError(ErrorKind::ResourceLimit); }
  publication.published = true;
  return Operation(std::move(operation));
}
PreparedRequest Client::prepare_call(RunOptions options, const std::function<void(detail::OperationState&, std::optional<Error>&)>& encode) {
  require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider);
  std::optional<ErrorKind> admission;
  auto operation = prepare_operation(state_, std::move(options), false, admission, encode);
  if (admission) throw AdmissionError(*admission);
  return PreparedRequest(std::move(operation));
}
PreparedRequest Client::prepare(Request request, RunOptions options) {
  require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider);
  auto client = state_;
  std::optional<ErrorKind> admission;
  auto operation = prepare_operation(client, std::move(options), false, admission,
      [&](detail::OperationState& state, std::optional<Error>& error) {
        encode_family_request(client, request, state, error, true);
      });
  if (admission) throw AdmissionError(*admission);
  return PreparedRequest(std::move(operation));
}
Result Client::complete(Request request, RunOptions options) {
  if (!state_) return detail::misuse_result();
  if (auto refused = detail::blocking_refused(state_->executor.get())) return refused;
  try {
    auto operation = start(std::move(request), std::move(options));
    return operation.join();
  } catch (const AdmissionError& error) { return error.outcome(); }
}
Result Client::complete(PreparedRequest preparation) {
  if (!state_) return detail::misuse_result();
  if (auto refused = detail::blocking_refused(state_->executor.get())) return refused;
  try {
    auto operation = start(std::move(preparation));
    return operation.join();
  } catch (const AdmissionError& error) { return error.outcome(); }
}
namespace {
// The model the chat request of a token count names.
std::string_view counted_model(const tokens::Count& count) {
  return std::visit([](const auto& request) -> std::string_view { return request.model; }, count.request);
}
}  // namespace
template <class Encoded>
PreparedRequest Client::prepare_endpoint(RunOptions options, std::string_view endpoint,
                                         const std::function<std::variant<Encoded, Error>()>& encode,
                                         const std::function<EndpointFacts()>& facts) {
  auto client = state_;
  options.streaming = false;  // endpoint calls are buffered (D6)
  return prepare_call(std::move(options), [&](detail::OperationState& operation, std::optional<Error>& error) {
    auto encoded = encode();
    if (auto* failure = std::get_if<Error>(&encoded)) {
      error = std::move(*failure);
      return;
    }
    auto& value = std::get<Encoded>(encoded);
    // The endpoint fact's scheme: a descriptor's connection.auth is for its chat calls.
    auto credential = endpoints::credential(value.auth, client->options.api_key);
    if (auto* refused = std::get_if<Error>(&credential)) {
      error = std::move(*refused);
      return;
    }
    operation.family = detail::OperationState::Family::Endpoint;
    operation.endpoint = std::string(endpoint);
    operation.endpoint_facts = facts();
    operation.charge_on_accept = value.charge_on_accept;
    operation.endpoint_response_bytes = value.max_response_bytes;
    operation.prepared_model = std::move(value.model);
    operation.codec_context = std::move(value.context);
    operation.sink_path = std::move(value.sink);
    operation.sink_limit = value.sink_limit;
    operation.read_only = value.method == "GET";
    auto& wire = operation.request;
    wire.method = std::move(value.method);
    wire.url = std::string(client->descriptor.base_url()) + value.path;
    if (value.file) {
      wire.file_body = transport::FileBody{std::move(value.body), std::move(value.file->path), value.file->offset, value.file->size,
                                           std::move(value.body_suffix), std::move(value.file->sha256)};
    } else wire.body = std::move(value.body);
    // The descriptor's own headers go with every call to its origin; the codec owns the content headers.
    for (const auto& header : client->descriptor.headers())
      if (!detail::equal_ascii(header.first, "content-type") && !detail::equal_ascii(header.first, "accept"))
        wire.headers.push_back({header.first, header.second});
    if (!value.content_type.empty()) wire.headers.push_back({"Content-Type", value.content_type});
    wire.headers.push_back({"Accept", value.accept});
    // A header the descriptor sets wins over the same header of the endpoint's fact.
    for (auto& [name, text] : value.headers) {
      const bool overridden = std::any_of(client->descriptor.headers().begin(), client->descriptor.headers().end(),
                                          [&](const auto& header) { return detail::equal_ascii(header.first, name); });
      if (!overridden) wire.headers.push_back({std::move(name), std::move(text)});
    }
    if (auto& header = std::get<0>(credential)) wire.headers.push_back({std::move(header->first), std::move(header->second)});
  });
}
PreparedEndpoint<images::Outcome> Client::prepare(images::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<images::Outcome>(prepare_endpoint<images::Encoded>(std::move(options), "images",
      [&] { return images::encode(client->descriptor, request); },
      [&] { return images::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<decisions::Outcome> Client::prepare(decisions::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<decisions::Outcome>(prepare_endpoint<decisions::Encoded>(std::move(options), "decisions",
      [&] { return decisions::encode(client->descriptor, request); }, [&] { return decisions::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<embeddings::Outcome> Client::prepare(embeddings::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<embeddings::Outcome>(prepare_endpoint<embeddings::Encoded>(std::move(options), "embeddings",
      [&] { return embeddings::encode(client->descriptor, request); }, [&] { return embeddings::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<rerank::Outcome> Client::prepare(rerank::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<rerank::Outcome>(prepare_endpoint<rerank::Encoded>(std::move(options), "rerank",
      [&] { return rerank::encode(client->descriptor, request); }, [&] { return rerank::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<moderation::Outcome> Client::prepare(moderation::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<moderation::Outcome>(prepare_endpoint<moderation::Encoded>(std::move(options), "moderation",
      [&] { return moderation::encode(client->descriptor, request); }, [&] { return endpoints::call_facts(client->descriptor, "moderation", moderation::operation(request), request.model); }));
}
PreparedEndpoint<speech::Outcome> Client::prepare(speech::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<speech::Outcome>(prepare_endpoint<speech::Encoded>(std::move(options), "speech",
      [&] { return speech::encode(client->descriptor, request); }, [&] { return speech::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<transcription::Outcome> Client::prepare(transcription::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<transcription::Outcome>(prepare_endpoint<transcription::Encoded>(std::move(options), "transcription",
      [&] { return transcription::encode(client->descriptor, request); }, [&] { return transcription::endpoint_facts(client->descriptor, request); }));
}
images::Outcome Client::complete(images::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
images::Outcome Client::complete(PreparedEndpoint<images::Outcome> call) {
  if (!state_) return images::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return images::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return images::typed(*error.outcome()); }
}
EndpointCall<images::Outcome> Client::start(PreparedEndpoint<images::Outcome> call, std::function<void(images::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(images::typed(*result)); };
  return EndpointCall<images::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
decisions::Outcome Client::complete(decisions::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
decisions::Outcome Client::complete(PreparedEndpoint<decisions::Outcome> call) {
  if (!state_) return decisions::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return decisions::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return decisions::typed(*error.outcome()); }
}
EndpointCall<decisions::Outcome> Client::start(PreparedEndpoint<decisions::Outcome> call, std::function<void(decisions::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(decisions::typed(*result)); };
  return EndpointCall<decisions::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
embeddings::Outcome Client::complete(embeddings::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
embeddings::Outcome Client::complete(PreparedEndpoint<embeddings::Outcome> call) {
  if (!state_) return embeddings::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return embeddings::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return embeddings::typed(*error.outcome()); }
}
EndpointCall<embeddings::Outcome> Client::start(PreparedEndpoint<embeddings::Outcome> call, std::function<void(embeddings::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(embeddings::typed(*result)); };
  return EndpointCall<embeddings::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
rerank::Outcome Client::complete(rerank::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
rerank::Outcome Client::complete(PreparedEndpoint<rerank::Outcome> call) {
  if (!state_) return rerank::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return rerank::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return rerank::typed(*error.outcome()); }
}
EndpointCall<rerank::Outcome> Client::start(PreparedEndpoint<rerank::Outcome> call, std::function<void(rerank::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(rerank::typed(*result)); };
  return EndpointCall<rerank::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
moderation::Outcome Client::complete(moderation::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
moderation::Outcome Client::complete(PreparedEndpoint<moderation::Outcome> call) {
  if (!state_) return moderation::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return moderation::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return moderation::typed(*error.outcome()); }
}
EndpointCall<moderation::Outcome> Client::start(PreparedEndpoint<moderation::Outcome> call, std::function<void(moderation::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(moderation::typed(*result)); };
  return EndpointCall<moderation::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
speech::Outcome Client::complete(speech::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
speech::Outcome Client::complete(PreparedEndpoint<speech::Outcome> call) {
  if (!state_) return speech::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return speech::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return speech::typed(*error.outcome()); }
}
EndpointCall<speech::Outcome> Client::start(PreparedEndpoint<speech::Outcome> call, std::function<void(speech::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(speech::typed(*result)); };
  return EndpointCall<speech::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
transcription::Outcome Client::complete(transcription::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
transcription::Outcome Client::complete(PreparedEndpoint<transcription::Outcome> call) {
  if (!state_) return transcription::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return transcription::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return transcription::typed(*error.outcome()); }
}
EndpointCall<transcription::Outcome> Client::start(PreparedEndpoint<transcription::Outcome> call, std::function<void(transcription::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(transcription::typed(*result)); };
  return EndpointCall<transcription::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
PreparedEndpoint<jobs::Outcome> Client::prepare(videos::Request request, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::Outcome>(prepare_endpoint<videos::Encoded>(std::move(options), "videos",
      [&] { return videos::encode(client->descriptor, request); }, [&] { return videos::endpoint_facts(client->descriptor, request); }));
}
PreparedEndpoint<videos::PageOutcome> Client::prepare(videos::List list, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<videos::PageOutcome>(prepare_endpoint<videos::Encoded>(std::move(options), "videos.list",
      [&] { return videos::encode(client->descriptor, list); },
      [&] { return endpoints::call_facts(client->descriptor, "videos", videos::operation(list), {}); }));
}
PreparedEndpoint<videos::DeleteOutcome> Client::prepare(videos::Delete del, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<videos::DeleteOutcome>(prepare_endpoint<videos::Encoded>(std::move(options), "videos.delete",
      [&] { return videos::encode(client->descriptor, del); },
      [&] { return endpoints::call_facts(client->descriptor, "videos", videos::operation(del), {}); }));
}
PreparedEndpoint<jobs::Outcome> Client::prepare(videos::Remix remix, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::Outcome>(prepare_endpoint<videos::Encoded>(std::move(options), "videos",
      [&] { return videos::encode(client->descriptor, remix); },
      [&] { return endpoints::call_facts(client->descriptor, "videos", videos::operation(remix), {}); }));
}
PreparedEndpoint<jobs::Outcome> Client::prepare(jobs::Poll poll, RunOptions options) {
  auto client = state_;
  // The poll answers with the job's state, which the codec of the endpoint that started it reads.
  return PreparedEndpoint<jobs::Outcome>(prepare_endpoint<jobs::Encoded>(std::move(options), poll.handle.endpoint,
      [&] { return jobs::encode(client->descriptor, poll); }, [&] { return endpoints::call_facts(client->descriptor, poll.handle.endpoint, jobs::operation(poll), poll.handle.model); }));
}
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(jobs::Download download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<jobs::Encoded>(std::move(options), "content",
      [&] { return jobs::encode(client->descriptor, download); }, [&] { return endpoints::call_facts(client->descriptor, download.handle.endpoint, jobs::operation(download), download.handle.model); }));
}
jobs::Outcome Client::complete(videos::Request request, RunOptions options) {
  return complete(prepare(std::move(request), std::move(options)));
}
videos::PageOutcome Client::complete(videos::List list, RunOptions options) {
  return complete(prepare(std::move(list), std::move(options)));
}
videos::DeleteOutcome Client::complete(videos::Delete del, RunOptions options) {
  return complete(prepare(std::move(del), std::move(options)));
}
jobs::Outcome Client::complete(videos::Remix remix, RunOptions options) {
  return complete(prepare(std::move(remix), std::move(options)));
}
jobs::Outcome Client::complete(jobs::Poll poll, RunOptions options) {
  return complete(prepare(std::move(poll), std::move(options)));
}
jobs::DownloadOutcome Client::complete(jobs::Download download, RunOptions options) {
  return complete(prepare(std::move(download), std::move(options)));
}
jobs::Outcome Client::complete(PreparedEndpoint<jobs::Outcome> call) {
  if (!state_) return jobs::typed(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return jobs::typed(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return jobs::typed(*error.outcome()); }
}
videos::PageOutcome Client::complete(PreparedEndpoint<videos::PageOutcome> call) {
  return complete_endpoint(std::move(call));
}
videos::DeleteOutcome Client::complete(PreparedEndpoint<videos::DeleteOutcome> call) {
  return complete_endpoint(std::move(call));
}
jobs::DownloadOutcome Client::complete(PreparedEndpoint<jobs::DownloadOutcome> call) {
  if (!state_) return jobs::typed_content(*detail::misuse_result());
  if (auto refused = detail::blocking_refused(state_->executor.get())) return jobs::typed_content(*refused);
  try { return start(std::move(call)).join(); }
  catch (const AdmissionError& error) { return jobs::typed_content(*error.outcome()); }
}
EndpointCall<jobs::Outcome> Client::start(PreparedEndpoint<jobs::Outcome> call, std::function<void(jobs::Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(jobs::typed(*result)); };
  return EndpointCall<jobs::Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
EndpointCall<videos::PageOutcome> Client::start(PreparedEndpoint<videos::PageOutcome> call, std::function<void(videos::PageOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<videos::DeleteOutcome> Client::start(PreparedEndpoint<videos::DeleteOutcome> call, std::function<void(videos::DeleteOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<jobs::DownloadOutcome> Client::start(PreparedEndpoint<jobs::DownloadOutcome> call, std::function<void(jobs::DownloadOutcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome) callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(jobs::typed_content(*result)); };
  return EndpointCall<jobs::DownloadOutcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
template <class Outcome> Outcome Client::complete_endpoint(PreparedEndpoint<Outcome> call) {
  constexpr const Outcome* typed = nullptr;
  if (!state_) return detail::typed_outcome(*detail::misuse_result(), typed);
  if (auto refused = detail::blocking_refused(state_->executor.get())) return detail::typed_outcome(*refused, typed);
  try { return start_endpoint(std::move(call), {}).join(); }
  catch (const AdmissionError& error) { return detail::typed_outcome(*error.outcome(), typed); }
}
template <class Outcome> EndpointCall<Outcome> Client::start_endpoint(PreparedEndpoint<Outcome> call, std::function<void(Outcome)> on_outcome) {
  Callbacks callbacks;
  if (on_outcome)
    callbacks.on_outcome = [deliver = std::move(on_outcome)](Result result) { deliver(detail::typed_outcome(*result, static_cast<const Outcome*>(nullptr))); };
  return EndpointCall<Outcome>(start(std::move(call.prepared_), std::move(callbacks)));
}
PreparedEndpoint<files::Outcome> Client::prepare(files::Upload upload, RunOptions options) {
  auto client = state_;
  PreparedEndpoint<files::Outcome> call(prepare_endpoint<files::Encoded>(std::move(options), "files",
      [&] { return files::encode(client->descriptor, upload); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(upload), {}); }));
  // The bytes in memory are sent whole in one request, so the file's digest is theirs (files::File::uploaded_sha256).
  if (auto& state = call.prepared_.state_; state && call.prepared_.valid() && !call.prepared_.error() && upload.source.bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    for (const auto byte : crypto::sha256(*upload.source.bytes)) {
      state->memory_upload_sha256 += digits[byte >> 4];
      state->memory_upload_sha256 += digits[byte & 15];
    }
  }
  return call;
}
PreparedEndpoint<files::Outcome> Client::prepare(files::Get get, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::Outcome>(prepare_endpoint<files::Encoded>(std::move(options), "files",
      [&] { return files::encode(client->descriptor, get); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(get), {}); }));
}
PreparedEndpoint<files::PageOutcome> Client::prepare(files::List list, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::PageOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.list",
      [&] { return files::encode(client->descriptor, list); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(list), {}); }));
}
PreparedEndpoint<files::DeleteOutcome> Client::prepare(files::Delete del, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::DeleteOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.delete",
      [&] { return files::encode(client->descriptor, del); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(del), {}); }));
}
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(files::Download download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "content.document",
      [&] { return files::encode(client->descriptor, download); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(download), {}); }));
}
files::Outcome Client::complete(files::Upload upload, RunOptions options) { return complete(prepare(std::move(upload), std::move(options))); }
files::Outcome Client::complete(files::Get get, RunOptions options) { return complete(prepare(std::move(get), std::move(options))); }
files::PageOutcome Client::complete(files::List list, RunOptions options) { return complete(prepare(std::move(list), std::move(options))); }
files::DeleteOutcome Client::complete(files::Delete del, RunOptions options) { return complete(prepare(std::move(del), std::move(options))); }
jobs::DownloadOutcome Client::complete(files::Download download, RunOptions options) { return complete(prepare(std::move(download), std::move(options))); }
files::Outcome Client::complete(PreparedEndpoint<files::Outcome> call) { return complete_endpoint(std::move(call)); }
files::PageOutcome Client::complete(PreparedEndpoint<files::PageOutcome> call) { return complete_endpoint(std::move(call)); }
files::DeleteOutcome Client::complete(PreparedEndpoint<files::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<files::Outcome> Client::start(PreparedEndpoint<files::Outcome> call, std::function<void(files::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<files::PageOutcome> Client::start(PreparedEndpoint<files::PageOutcome> call, std::function<void(files::PageOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<files::DeleteOutcome> Client::start(PreparedEndpoint<files::DeleteOutcome> call, std::function<void(files::DeleteOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<files::ProgressOutcome> Client::prepare(files::Start step, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::ProgressOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.start",
      [&] { return files::encode(client->descriptor, step); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(step), {}); }));
}
files::ProgressOutcome Client::complete(files::Start step, RunOptions options) { return complete(prepare(std::move(step), std::move(options))); }
PreparedEndpoint<files::ProgressOutcome> Client::prepare(files::Part step, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::ProgressOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.part",
      [&] { return files::encode(client->descriptor, step); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(step), {}); }));
}
files::ProgressOutcome Client::complete(files::Part step, RunOptions options) { return complete(prepare(std::move(step), std::move(options))); }
PreparedEndpoint<files::ProgressOutcome> Client::prepare(files::Complete step, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::ProgressOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.complete",
      [&] { return files::encode(client->descriptor, step); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(step), {}); }));
}
files::ProgressOutcome Client::complete(files::Complete step, RunOptions options) { return complete(prepare(std::move(step), std::move(options))); }
PreparedEndpoint<files::ProgressOutcome> Client::prepare(files::Query step, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::ProgressOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.query",
      [&] { return files::encode(client->descriptor, step); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(step), {}); }));
}
files::ProgressOutcome Client::complete(files::Query step, RunOptions options) { return complete(prepare(std::move(step), std::move(options))); }
PreparedEndpoint<files::ProgressOutcome> Client::prepare(files::Cancel step, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<files::ProgressOutcome>(prepare_endpoint<files::Encoded>(std::move(options), "files.cancel",
      [&] { return files::encode(client->descriptor, step); }, [&] { return endpoints::call_facts(client->descriptor, "files", files::operation(step), {}); }));
}
files::ProgressOutcome Client::complete(files::Cancel step, RunOptions options) { return complete(prepare(std::move(step), std::move(options))); }
files::ProgressOutcome Client::complete(PreparedEndpoint<files::ProgressOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<files::ProgressOutcome> Client::start(PreparedEndpoint<files::ProgressOutcome> call, std::function<void(files::ProgressOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
// A search store call: the codec that reads its answer, and the operation of the stores fact it performs.
#define SP_STORES_CALL(Request, Outcome, codec)                                                                                   \
  PreparedEndpoint<stores::Outcome> Client::prepare(stores::Request request, RunOptions options) {                                \
    auto client = state_;                                                                                                         \
    return PreparedEndpoint<stores::Outcome>(prepare_endpoint<stores::Encoded>(std::move(options), codec,                        \
        [&] { return stores::encode(client->descriptor, request); },                                                              \
        [&] { return endpoints::call_facts(client->descriptor, "stores", stores::operation(stores::shape(client->descriptor), request), {}); })); \
  }                                                                                                                               \
  stores::Outcome Client::complete(stores::Request request, RunOptions options) { return complete(prepare(std::move(request), std::move(options))); }
SP_STORES_CALL(Create, StoreOutcome, "stores")
SP_STORES_CALL(Get, StoreOutcome, "stores")
SP_STORES_CALL(List, PageOutcome, "stores.list")
SP_STORES_CALL(Update, StoreOutcome, "stores")
SP_STORES_CALL(Delete, DeleteOutcome, "stores.delete")
SP_STORES_CALL(Search, SearchOutcome, "stores.search")
SP_STORES_CALL(AddFile, FileOutcome, "stores.file")
SP_STORES_CALL(GetFile, FileOutcome, "stores.file")
SP_STORES_CALL(ListFiles, PageOutcome, "stores.files")
SP_STORES_CALL(UpdateFile, FileOutcome, "stores.file")
SP_STORES_CALL(DeleteFile, DeleteOutcome, "stores.delete")
SP_STORES_CALL(FileContent, ContentOutcome, "stores.content")
SP_STORES_CALL(CreateBatch, BatchOutcome, "stores.batch")
SP_STORES_CALL(Import, BatchOutcome, "stores.batch")
SP_STORES_CALL(Poll, BatchOutcome, "stores.batch")
SP_STORES_CALL(Cancel, BatchOutcome, "stores.batch")
#undef SP_STORES_CALL
stores::StoreOutcome Client::complete(PreparedEndpoint<stores::StoreOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::StoreOutcome> Client::start(PreparedEndpoint<stores::StoreOutcome> call, std::function<void(stores::StoreOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::FileOutcome Client::complete(PreparedEndpoint<stores::FileOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::FileOutcome> Client::start(PreparedEndpoint<stores::FileOutcome> call, std::function<void(stores::FileOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::BatchOutcome Client::complete(PreparedEndpoint<stores::BatchOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::BatchOutcome> Client::start(PreparedEndpoint<stores::BatchOutcome> call, std::function<void(stores::BatchOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::PageOutcome Client::complete(PreparedEndpoint<stores::PageOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::PageOutcome> Client::start(PreparedEndpoint<stores::PageOutcome> call, std::function<void(stores::PageOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::SearchOutcome Client::complete(PreparedEndpoint<stores::SearchOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::SearchOutcome> Client::start(PreparedEndpoint<stores::SearchOutcome> call, std::function<void(stores::SearchOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::ContentOutcome Client::complete(PreparedEndpoint<stores::ContentOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::ContentOutcome> Client::start(PreparedEndpoint<stores::ContentOutcome> call, std::function<void(stores::ContentOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
stores::DeleteOutcome Client::complete(PreparedEndpoint<stores::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<stores::DeleteOutcome> Client::start(PreparedEndpoint<stores::DeleteOutcome> call, std::function<void(stores::DeleteOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<batches::Outcome> Client::prepare(batches::Submit call, RunOptions options) {
  auto client = state_;
  // The caps the family encoder read from each inline item, kept from the one encoding the call sends.
  std::vector<batches::detail::ItemCaps> caps;
  const auto encode = [&]() -> std::variant<batches::Encoded, Error> {
    auto encoded = batches::detail::encode_submit(client->descriptor, call);
    if (auto* error = std::get_if<Error>(&encoded)) return std::move(*error);
    auto& value = std::get<batches::detail::EncodedSubmit>(encoded);
    caps = std::move(value.items);
    return std::move(value.encoded);
  };
  // The requests the submit carries, inline; OpenAI's are in the uploaded file the submit names.
  const auto facts = [&] {
    auto out = endpoints::call_facts(client->descriptor, "batches", batches::operation(call), {});
    if (call.items.empty()) out.input_file = call.input_file;
    // One set of caps per item, in order; anything else carries nothing, and the bound refuses the call.
    if (caps.size() == call.items.size())
      for (std::size_t i = 0; i < call.items.size(); ++i) out.carried.push_back(detail::carried_request(client->descriptor, call.items[i].request, caps[i]));
    return out;
  };
  return PreparedEndpoint<batches::Outcome>(prepare_endpoint<batches::Encoded>(std::move(options), "batches",
      encode, facts));
}
batches::Outcome Client::complete(batches::Submit call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
PreparedEndpoint<batches::Outcome> Client::prepare(batches::Get call, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<batches::Outcome>(prepare_endpoint<batches::Encoded>(std::move(options), "batches",
      [&] { return batches::encode(client->descriptor, call); }, [&] { return endpoints::call_facts(client->descriptor, "batches", batches::operation(call), {}); }));
}
batches::Outcome Client::complete(batches::Get call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
PreparedEndpoint<batches::Outcome> Client::prepare(batches::Cancel call, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<batches::Outcome>(prepare_endpoint<batches::Encoded>(std::move(options), "batches",
      [&] { return batches::encode(client->descriptor, call); }, [&] { return endpoints::call_facts(client->descriptor, "batches", batches::operation(call), {}); }));
}
batches::Outcome Client::complete(batches::Cancel call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
PreparedEndpoint<batches::DeleteOutcome> Client::prepare(batches::Delete call, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<batches::DeleteOutcome>(prepare_endpoint<batches::Encoded>(std::move(options), "batches.delete",
      [&] { return batches::encode(client->descriptor, call); }, [&] { return endpoints::call_facts(client->descriptor, "batches", batches::operation(call), {}); }));
}
batches::DeleteOutcome Client::complete(batches::Delete call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(batches::Results call, RunOptions options) {
  auto client = state_;
  const auto results = batches::results_operation(call);
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<batches::Encoded>(std::move(options), "content.document",
      [&] { return batches::encode(client->descriptor, call); },
      [&] { return endpoints::call_facts(client->descriptor, results.first, results.second, {}); }));
}
jobs::DownloadOutcome Client::complete(batches::Results call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
PreparedEndpoint<batches::PageOutcome> Client::prepare(batches::List call, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<batches::PageOutcome>(prepare_endpoint<batches::Encoded>(std::move(options), "batches.list",
      [&] { return batches::encode(client->descriptor, call); }, [&] { return endpoints::call_facts(client->descriptor, "batches", batches::operation(call), {}); }));
}
batches::PageOutcome Client::complete(batches::List call, RunOptions options) { return complete(prepare(std::move(call), std::move(options))); }
batches::PageOutcome Client::complete(PreparedEndpoint<batches::PageOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<batches::PageOutcome> Client::start(PreparedEndpoint<batches::PageOutcome> call, std::function<void(batches::PageOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
batches::Outcome Client::complete(PreparedEndpoint<batches::Outcome> call) { return complete_endpoint(std::move(call)); }
batches::DeleteOutcome Client::complete(PreparedEndpoint<batches::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<batches::Outcome> Client::start(PreparedEndpoint<batches::Outcome> call, std::function<void(batches::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<batches::DeleteOutcome> Client::start(PreparedEndpoint<batches::DeleteOutcome> call, std::function<void(batches::DeleteOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<tokens::Outcome> Client::prepare(tokens::Count count, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<tokens::Outcome>(prepare_endpoint<tokens::Encoded>(std::move(options), "tokens",
      [&] { return tokens::encode(client->descriptor, count); }, [&] { return endpoints::call_facts(client->descriptor, "tokens", tokens::operation(count), counted_model(count)); }));
}
tokens::Outcome Client::complete(tokens::Count count, RunOptions options) { return complete(prepare(std::move(count), std::move(options))); }
PreparedEndpoint<tokens::Outcome> Client::prepare(tokens::GooglePrompt prompt, RunOptions options) {
  auto client = state_;
  const auto model = prompt.model;
  const auto operation = tokens::operation(prompt);
  return PreparedEndpoint<tokens::Outcome>(prepare_endpoint<tokens::Encoded>(std::move(options), "tokens",
      [&] { return tokens::encode(client->descriptor, std::move(prompt)); },
      [&] { return endpoints::call_facts(client->descriptor, "tokens", operation, model); }));
}
tokens::Outcome Client::complete(tokens::GooglePrompt prompt, RunOptions options) { return complete(prepare(std::move(prompt), std::move(options))); }
tokens::Outcome Client::complete(PreparedEndpoint<tokens::Outcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<tokens::Outcome> Client::start(PreparedEndpoint<tokens::Outcome> call, std::function<void(tokens::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<generations::Outcome> Client::prepare(generations::Get get, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<generations::Outcome>(prepare_endpoint<generations::Encoded>(std::move(options), "generations",
      [&] { return generations::encode(client->descriptor, get); }, [&] { return endpoints::call_facts(client->descriptor, "generations", generations::operation(get), {}); }));
}
generations::Outcome Client::complete(generations::Get get, RunOptions options) { return complete(prepare(std::move(get), std::move(options))); }
generations::Outcome Client::complete(PreparedEndpoint<generations::Outcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<generations::Outcome> Client::start(PreparedEndpoint<generations::Outcome> call, std::function<void(generations::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<auth_tokens::Outcome> Client::prepare(auth_tokens::Create create, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<auth_tokens::Outcome>(prepare_endpoint<auth_tokens::Encoded>(std::move(options), "auth_tokens.create",
      [&] { return auth_tokens::encode(client->descriptor, create); },
      [&] { return endpoints::call_facts(client->descriptor, "live_interactions", auth_tokens::operation(create), {}); }));
}
PreparedEndpoint<auth_tokens::DeleteOutcome> Client::prepare(auth_tokens::Delete del, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<auth_tokens::DeleteOutcome>(prepare_endpoint<auth_tokens::Encoded>(std::move(options), "auth_tokens.delete",
      [&] { return auth_tokens::encode(client->descriptor, del); },
      [&] { return endpoints::call_facts(client->descriptor, "live_interactions", auth_tokens::operation(del), {}); }));
}
auth_tokens::Outcome Client::complete(auth_tokens::Create create, RunOptions options) { return complete(prepare(std::move(create), std::move(options))); }
auth_tokens::DeleteOutcome Client::complete(auth_tokens::Delete del, RunOptions options) { return complete(prepare(std::move(del), std::move(options))); }
auth_tokens::Outcome Client::complete(PreparedEndpoint<auth_tokens::Outcome> call) { return complete_endpoint(std::move(call)); }
auth_tokens::DeleteOutcome Client::complete(PreparedEndpoint<auth_tokens::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<auth_tokens::Outcome> Client::start(PreparedEndpoint<auth_tokens::Outcome> call, std::function<void(auth_tokens::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<auth_tokens::DeleteOutcome> Client::start(PreparedEndpoint<auth_tokens::DeleteOutcome> call, std::function<void(auth_tokens::DeleteOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
PreparedEndpoint<live_sessions::SessionOutcome> Client::prepare(live_sessions::Create create, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::SessionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.session",
      [&] { return live_sessions::encode(client->descriptor, create); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(create), create.model); }));
}
PreparedEndpoint<live_sessions::SessionOutcome> Client::prepare(live_sessions::Fork fork, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::SessionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.session",
      [&] { return live_sessions::encode(client->descriptor, fork); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(fork), {}); }));
}
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(live_sessions::DownloadRecording download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "content.document",
      [&] { return live_sessions::encode(client->descriptor, download); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(download), {}); }));
}
PreparedEndpoint<live_sessions::ActionOutcome> Client::prepare(live_sessions::Accept accept, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::ActionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.action",
      [&] { return live_sessions::encode(client->descriptor, accept); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(accept), accept.model); }));
}
PreparedEndpoint<live_sessions::ActionOutcome> Client::prepare(live_sessions::Reject reject, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::ActionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.action",
      [&] { return live_sessions::encode(client->descriptor, reject); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(reject), {}); }));
}
PreparedEndpoint<live_sessions::ActionOutcome> Client::prepare(live_sessions::Hangup hangup, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::ActionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.action",
      [&] { return live_sessions::encode(client->descriptor, hangup); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(hangup), {}); }));
}
PreparedEndpoint<live_sessions::ActionOutcome> Client::prepare(live_sessions::Refer refer, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<live_sessions::ActionOutcome>(prepare_endpoint<live_sessions::Encoded>(std::move(options), "live_sessions.action",
      [&] { return live_sessions::encode(client->descriptor, refer); },
      [&] { return endpoints::call_facts(client->descriptor, "live_sessions", live_sessions::operation(refer), {}); }));
}
live_sessions::SessionOutcome Client::complete(live_sessions::Create create, RunOptions options) { return complete(prepare(std::move(create), std::move(options))); }
live_sessions::SessionOutcome Client::complete(live_sessions::Fork fork, RunOptions options) { return complete(prepare(std::move(fork), std::move(options))); }
jobs::DownloadOutcome Client::complete(live_sessions::DownloadRecording download, RunOptions options) { return complete(prepare(std::move(download), std::move(options))); }
live_sessions::ActionOutcome Client::complete(live_sessions::Accept accept, RunOptions options) { return complete(prepare(std::move(accept), std::move(options))); }
live_sessions::ActionOutcome Client::complete(live_sessions::Reject reject, RunOptions options) { return complete(prepare(std::move(reject), std::move(options))); }
live_sessions::ActionOutcome Client::complete(live_sessions::Hangup hangup, RunOptions options) { return complete(prepare(std::move(hangup), std::move(options))); }
live_sessions::ActionOutcome Client::complete(live_sessions::Refer refer, RunOptions options) { return complete(prepare(std::move(refer), std::move(options))); }
live_sessions::SessionOutcome Client::complete(PreparedEndpoint<live_sessions::SessionOutcome> call) { return complete_endpoint(std::move(call)); }
live_sessions::ActionOutcome Client::complete(PreparedEndpoint<live_sessions::ActionOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<live_sessions::SessionOutcome> Client::start(PreparedEndpoint<live_sessions::SessionOutcome> call, std::function<void(live_sessions::SessionOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
EndpointCall<live_sessions::ActionOutcome> Client::start(PreparedEndpoint<live_sessions::ActionOutcome> call, std::function<void(live_sessions::ActionOutcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
// OpenAI Skills (`/v1/skills`).
#define SP_SKILLS_CALL(Request, Outcome, codec)                                                                               \
  PreparedEndpoint<skills::Outcome> Client::prepare(skills::Request request, RunOptions options) {                            \
    auto client = state_;                                                                                                     \
    return PreparedEndpoint<skills::Outcome>(prepare_endpoint<skills::Encoded>(std::move(options), codec,                     \
        [&] { return skills::encode(client->descriptor, request); },                                                          \
        [&] { return endpoints::call_facts(client->descriptor, "skills", skills::operation(request), {}); }));                \
  }                                                                                                                           \
  skills::Outcome Client::complete(skills::Request request, RunOptions options) { return complete(prepare(std::move(request), std::move(options))); }
SP_SKILLS_CALL(Create, SkillOutcome, "skills")
SP_SKILLS_CALL(Get, SkillOutcome, "skills")
SP_SKILLS_CALL(List, PageOutcome, "skills.list")
SP_SKILLS_CALL(Update, SkillOutcome, "skills")
SP_SKILLS_CALL(Delete, DeleteOutcome, "skills.delete")
SP_SKILLS_CALL(CreateVersion, VersionOutcome, "skills.version")
SP_SKILLS_CALL(GetVersion, VersionOutcome, "skills.version")
SP_SKILLS_CALL(ListVersions, PageOutcome, "skills.versions")
SP_SKILLS_CALL(DeleteVersion, DeleteOutcome, "skills.delete")
#undef SP_SKILLS_CALL
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(skills::DownloadContent download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<skills::Encoded>(std::move(options), "content.document",
      [&] { return skills::encode(client->descriptor, download); },
      [&] { return endpoints::call_facts(client->descriptor, "skills", skills::operation(download), {}); }));
}
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(skills::DownloadVersionContent download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<skills::Encoded>(std::move(options), "content.document",
      [&] { return skills::encode(client->descriptor, download); },
      [&] { return endpoints::call_facts(client->descriptor, "skills", skills::operation(download), {}); }));
}
jobs::DownloadOutcome Client::complete(skills::DownloadContent download, RunOptions options) { return complete(prepare(std::move(download), std::move(options))); }
jobs::DownloadOutcome Client::complete(skills::DownloadVersionContent download, RunOptions options) { return complete(prepare(std::move(download), std::move(options))); }
skills::SkillOutcome Client::complete(PreparedEndpoint<skills::SkillOutcome> call) { return complete_endpoint(std::move(call)); }
skills::VersionOutcome Client::complete(PreparedEndpoint<skills::VersionOutcome> call) { return complete_endpoint(std::move(call)); }
skills::PageOutcome Client::complete(PreparedEndpoint<skills::PageOutcome> call) { return complete_endpoint(std::move(call)); }
skills::DeleteOutcome Client::complete(PreparedEndpoint<skills::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<skills::SkillOutcome> Client::start(PreparedEndpoint<skills::SkillOutcome> call, std::function<void(skills::SkillOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<skills::VersionOutcome> Client::start(PreparedEndpoint<skills::VersionOutcome> call, std::function<void(skills::VersionOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<skills::PageOutcome> Client::start(PreparedEndpoint<skills::PageOutcome> call, std::function<void(skills::PageOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<skills::DeleteOutcome> Client::start(PreparedEndpoint<skills::DeleteOutcome> call, std::function<void(skills::DeleteOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
// OpenAI Containers (`/v1/containers`).
#define SP_CONTAINERS_CALL(Request, Outcome, codec)                                                                           \
  PreparedEndpoint<containers::Outcome> Client::prepare(containers::Request request, RunOptions options) {                    \
    auto client = state_;                                                                                                     \
    return PreparedEndpoint<containers::Outcome>(prepare_endpoint<containers::Encoded>(std::move(options), codec,             \
        [&] { return containers::encode(client->descriptor, request); },                                                      \
        [&] { return endpoints::call_facts(client->descriptor, "containers", containers::operation(request), {}); }));        \
  }                                                                                                                           \
  containers::Outcome Client::complete(containers::Request request, RunOptions options) { return complete(prepare(std::move(request), std::move(options))); }
SP_CONTAINERS_CALL(Create, ContainerOutcome, "containers")
SP_CONTAINERS_CALL(Get, ContainerOutcome, "containers")
SP_CONTAINERS_CALL(List, PageOutcome, "containers.list")
SP_CONTAINERS_CALL(Delete, DeleteOutcome, "containers.delete")
SP_CONTAINERS_CALL(CreateFile, FileOutcome, "containers.file")
SP_CONTAINERS_CALL(GetFile, FileOutcome, "containers.file")
SP_CONTAINERS_CALL(ListFiles, PageOutcome, "containers.files")
SP_CONTAINERS_CALL(DeleteFile, DeleteOutcome, "containers.delete")
#undef SP_CONTAINERS_CALL
PreparedEndpoint<jobs::DownloadOutcome> Client::prepare(containers::DownloadFileContent download, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<jobs::DownloadOutcome>(prepare_endpoint<containers::Encoded>(std::move(options), "content.document",
      [&] { return containers::encode(client->descriptor, download); },
      [&] { return endpoints::call_facts(client->descriptor, "containers", containers::operation(download), {}); }));
}
jobs::DownloadOutcome Client::complete(containers::DownloadFileContent download, RunOptions options) { return complete(prepare(std::move(download), std::move(options))); }
containers::ContainerOutcome Client::complete(PreparedEndpoint<containers::ContainerOutcome> call) { return complete_endpoint(std::move(call)); }
containers::FileOutcome Client::complete(PreparedEndpoint<containers::FileOutcome> call) { return complete_endpoint(std::move(call)); }
containers::PageOutcome Client::complete(PreparedEndpoint<containers::PageOutcome> call) { return complete_endpoint(std::move(call)); }
containers::DeleteOutcome Client::complete(PreparedEndpoint<containers::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<containers::ContainerOutcome> Client::start(PreparedEndpoint<containers::ContainerOutcome> call, std::function<void(containers::ContainerOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<containers::FileOutcome> Client::start(PreparedEndpoint<containers::FileOutcome> call, std::function<void(containers::FileOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<containers::PageOutcome> Client::start(PreparedEndpoint<containers::PageOutcome> call, std::function<void(containers::PageOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<containers::DeleteOutcome> Client::start(PreparedEndpoint<containers::DeleteOutcome> call, std::function<void(containers::DeleteOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
// OpenAI Conversations (`/v1/conversations`).
#define SP_CONVERSATIONS_CALL(Request, Outcome, codec)                                                                        \
  PreparedEndpoint<conversations::Outcome> Client::prepare(conversations::Request request, RunOptions options) {              \
    auto client = state_;                                                                                                     \
    return PreparedEndpoint<conversations::Outcome>(prepare_endpoint<conversations::Encoded>(std::move(options), codec,       \
        [&] { return conversations::encode(client->descriptor, request); },                                                   \
        [&] { return endpoints::call_facts(client->descriptor, "conversations", conversations::operation(request), {}); }));  \
  }                                                                                                                           \
  conversations::Outcome Client::complete(conversations::Request request, RunOptions options) { return complete(prepare(std::move(request), std::move(options))); }
SP_CONVERSATIONS_CALL(Create, ConversationOutcome, "conversations")
SP_CONVERSATIONS_CALL(Get, ConversationOutcome, "conversations")
SP_CONVERSATIONS_CALL(Update, ConversationOutcome, "conversations")
SP_CONVERSATIONS_CALL(Delete, DeleteOutcome, "conversations.delete")
SP_CONVERSATIONS_CALL(CreateItems, PageOutcome, "conversations.items")
SP_CONVERSATIONS_CALL(GetItem, ItemOutcome, "conversations.item")
SP_CONVERSATIONS_CALL(ListItems, PageOutcome, "conversations.items")
SP_CONVERSATIONS_CALL(DeleteItem, ConversationOutcome, "conversations")
#undef SP_CONVERSATIONS_CALL
conversations::ConversationOutcome Client::complete(PreparedEndpoint<conversations::ConversationOutcome> call) { return complete_endpoint(std::move(call)); }
conversations::ItemOutcome Client::complete(PreparedEndpoint<conversations::ItemOutcome> call) { return complete_endpoint(std::move(call)); }
conversations::PageOutcome Client::complete(PreparedEndpoint<conversations::PageOutcome> call) { return complete_endpoint(std::move(call)); }
conversations::DeleteOutcome Client::complete(PreparedEndpoint<conversations::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<conversations::ConversationOutcome> Client::start(PreparedEndpoint<conversations::ConversationOutcome> call, std::function<void(conversations::ConversationOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<conversations::ItemOutcome> Client::start(PreparedEndpoint<conversations::ItemOutcome> call, std::function<void(conversations::ItemOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<conversations::PageOutcome> Client::start(PreparedEndpoint<conversations::PageOutcome> call, std::function<void(conversations::PageOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<conversations::DeleteOutcome> Client::start(PreparedEndpoint<conversations::DeleteOutcome> call, std::function<void(conversations::DeleteOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
// OpenAI Voices & Voice Consents (`/v1/audio/voices`, `/v1/audio/voice_consents`).
#define SP_VOICES_CALL(Request, Outcome, codec)                                                                               \
  PreparedEndpoint<voices::Outcome> Client::prepare(voices::Request request, RunOptions options) {                            \
    auto client = state_;                                                                                                     \
    return PreparedEndpoint<voices::Outcome>(prepare_endpoint<voices::Encoded>(std::move(options), codec,                     \
        [&] { return voices::encode(client->descriptor, request); },                                                          \
        [&] { return endpoints::call_facts(client->descriptor, "voices", voices::operation(request), {}); }));                \
  }                                                                                                                           \
  voices::Outcome Client::complete(voices::Request request, RunOptions options) { return complete(prepare(std::move(request), std::move(options))); }
SP_VOICES_CALL(Create, VoiceOutcome, "voices")
SP_VOICES_CALL(Get, VoiceOutcome, "voices")
SP_VOICES_CALL(List, PageOutcome, "voices.list")
SP_VOICES_CALL(Delete, DeleteOutcome, "voices.delete")
SP_VOICES_CALL(CreateConsent, ConsentOutcome, "voices.consent")
SP_VOICES_CALL(GetConsent, ConsentOutcome, "voices.consent")
SP_VOICES_CALL(ListConsents, PageOutcome, "voices.consents")
SP_VOICES_CALL(UpdateConsent, ConsentOutcome, "voices.consent")
SP_VOICES_CALL(DeleteConsent, DeleteOutcome, "voices.delete")
#undef SP_VOICES_CALL
voices::VoiceOutcome Client::complete(PreparedEndpoint<voices::VoiceOutcome> call) { return complete_endpoint(std::move(call)); }
voices::ConsentOutcome Client::complete(PreparedEndpoint<voices::ConsentOutcome> call) { return complete_endpoint(std::move(call)); }
voices::PageOutcome Client::complete(PreparedEndpoint<voices::PageOutcome> call) { return complete_endpoint(std::move(call)); }
voices::DeleteOutcome Client::complete(PreparedEndpoint<voices::DeleteOutcome> call) { return complete_endpoint(std::move(call)); }
EndpointCall<voices::VoiceOutcome> Client::start(PreparedEndpoint<voices::VoiceOutcome> call, std::function<void(voices::VoiceOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<voices::ConsentOutcome> Client::start(PreparedEndpoint<voices::ConsentOutcome> call, std::function<void(voices::ConsentOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<voices::PageOutcome> Client::start(PreparedEndpoint<voices::PageOutcome> call, std::function<void(voices::PageOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
EndpointCall<voices::DeleteOutcome> Client::start(PreparedEndpoint<voices::DeleteOutcome> call, std::function<void(voices::DeleteOutcome)> on_outcome) { return start_endpoint(std::move(call), std::move(on_outcome)); }
PreparedEndpoint<realtime_translations::Outcome> Client::prepare(realtime_translations::CreateClientSecret create, RunOptions options) {
  auto client = state_;
  return PreparedEndpoint<realtime_translations::Outcome>(prepare_endpoint<realtime_translations::Encoded>(std::move(options), "realtime_translations.client_secret",
      [&] { return realtime_translations::encode(client->descriptor, create); },
      [&] { return endpoints::call_facts(client->descriptor, "realtime_translations", realtime_translations::operation(create), create.model.value_or(std::string())); }));
}
realtime_translations::Outcome Client::complete(realtime_translations::CreateClientSecret create, RunOptions options) {
  return complete(prepare(std::move(create), std::move(options)));
}
realtime_translations::Outcome Client::complete(PreparedEndpoint<realtime_translations::Outcome> call) {
  return complete_endpoint(std::move(call));
}
EndpointCall<realtime_translations::Outcome> Client::start(PreparedEndpoint<realtime_translations::Outcome> call, std::function<void(realtime_translations::Outcome)> on_outcome) {
  return start_endpoint(std::move(call), std::move(on_outcome));
}
Diagnostics Client::diagnostics() const noexcept {
  if (!state_) return {};
  return {state_->slow_callbacks.load(), state_->callback_exceptions.load()};
}
}  // namespace sp::runtime
