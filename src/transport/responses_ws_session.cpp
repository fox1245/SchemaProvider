#include "transport/responses_ws_session.h"
#include "descriptor/policy.h"
#include "runtime/policy.h"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <vector>

namespace sp::responses_ws {
namespace {
Error session_error(ErrorKind kind, std::string reason) {
  Error error{kind, std::string(runtime::detail::safe_message(kind))};
  error.reason = std::move(reason);
  return error;
}
std::optional<Error> blocking_refusal(const Options& options) {
  if (options.executor && options.executor->host_pumped())
    return session_error(ErrorKind::Misuse, std::string(runtime::blocking_host_pumped_reason));
  if (transport::on_io_thread() || (options.executor && options.executor->in_thread()))
    return session_error(ErrorKind::Misuse, std::string(runtime::blocking_in_thread_reason));
  return std::nullopt;
}
Error classified(int status, const configuration::RuntimePolicy& policy) {
  transport::Result answer;
  answer.status = transport::Status::Completed;
  answer.http_status = status;
  answer.attempt.response_head_seen = true;
  const auto now = std::chrono::steady_clock::now();
  const auto info = runtime::detail::inspect_response(policy, {}, status, {}, {}, now, std::chrono::system_clock::now());
  return runtime::detail::classify_failure(answer, info, std::nullopt, false, 1, now);
}
Error ended_early(const transport::WsResult& result, const configuration::RuntimePolicy& policy) {
  if (result.transport.status == transport::Status::Cancelled)
    return session_error(ErrorKind::Cancelled, "runtime.responses_ws.cancelled");
  if (result.transport.status == transport::Status::DeadlineExceeded)
    return session_error(ErrorKind::DeadlineExceeded, "runtime.responses_ws.closed");
  if (result.http_status != 0 && result.http_status != 101) {
    auto error = classified(result.http_status, policy);
    error.reason = "runtime.responses_ws.refused";
    return error;
  }
  return session_error(ErrorKind::Transport, "runtime.responses_ws.closed");
}
std::optional<Error> ended_by_provider(const transport::WsResult& result,
                                       const std::vector<descriptor::CloseCodeFact>& closes,
                                       const configuration::RuntimePolicy& policy) {
  if (!result.closed_by_peer) return std::nullopt;
  for (const auto& close : closes) {
    if (close.code != result.close_code) continue;
    auto error = classified(close.status, policy);
    error.http_status = 0;
    error.vendor_code = std::to_string(result.close_code);
    error.reason = "runtime.responses_ws.provider_closed";
    return error;
  }
  return std::nullopt;
}
std::size_t add_size(std::size_t a, std::size_t b) noexcept {
  constexpr auto max = std::numeric_limits<std::size_t>::max();
  return b > max - a ? max : a + b;
}
std::size_t usage_bytes(const Usage& u) {
  std::size_t bytes = 0;
  for (const auto& [k, v] : u.extra) { (void)v; bytes = add_size(bytes, k.size() + sizeof(std::uint64_t)); }
  for (const auto& c : u.conflicts) {
    bytes = add_size(bytes, c.counter.size());
    bytes = add_size(bytes, c.detail.size());
  }
  return bytes;
}
std::size_t messages_bytes(const std::vector<Message>& messages) {
  std::size_t bytes = 0;
  for (const auto& msg : messages) {
    bytes = add_size(bytes, msg.id.size());
    for (const auto& part : msg.parts) {
      if (const auto* t = std::get_if<Text>(&part)) {
        bytes = add_size(bytes, t->value.size());
        for (const auto& cit : t->citations) {
          bytes = add_size(bytes, cit.kind.size());
          bytes = add_size(bytes, cit.url.size());
          bytes = add_size(bytes, cit.title.size());
          bytes = add_size(bytes, cit.file_id.size());
          bytes = add_size(bytes, cit.filename.size());
          if (cit.raw) bytes = add_size(bytes, cit.raw->retained_bytes());
        }
      } else if (const auto* r = std::get_if<Refusal>(&part)) {
        bytes = add_size(bytes, add_size(r->text.size(), r->raw_code.size()));
      } else if (const auto* m = std::get_if<Media>(&part)) {
        bytes = add_size(bytes, m->data ? m->data->size() : 0);
        bytes = add_size(bytes, m->mime.size());
        bytes = add_size(bytes, m->reference.size());
        bytes = add_size(bytes, m->name.size());
        bytes = add_size(bytes, m->id.size());
        bytes = add_size(bytes, m->transcript.size());
      } else if (const auto* c = std::get_if<ToolCall>(&part)) {
        bytes = add_size(bytes, c->id.size());
        bytes = add_size(bytes, c->name.size());
        bytes = add_size(bytes, c->wire_type.size());
        bytes = add_size(bytes, c->input ? c->input->retained_bytes() : 0);
        bytes = add_size(bytes, c->wire_metadata ? c->wire_metadata->retained_bytes() : 0);
      } else if (const auto* inv = std::get_if<InvalidToolCall>(&part)) {
        bytes = add_size(bytes, inv->id.size());
        bytes = add_size(bytes, inv->name.size());
        bytes = add_size(bytes, inv->wire_type.size());
        bytes = add_size(bytes, inv->raw_fragment.size());
        bytes = add_size(bytes, inv->wire_metadata ? inv->wire_metadata->retained_bytes() : 0);
      } else if (const auto* op = std::get_if<Opaque>(&part)) {
        bytes = add_size(bytes, op->wire_type.size());
        bytes = add_size(bytes, op->wire_metadata ? op->wire_metadata->retained_bytes() : 0);
      } else if (const auto* re = std::get_if<Reasoning>(&part)) {
        bytes = add_size(bytes, re->id.size());
        for (const auto& s : re->summary) bytes = add_size(bytes, s.size());
        for (const auto& s : re->content) bytes = add_size(bytes, s.size());
        if (re->encrypted_content) bytes = add_size(bytes, re->encrypted_content->size());
        if (re->status) bytes = add_size(bytes, re->status->size());
      }
    }
    if (msg.wire_output) bytes = add_size(bytes, msg.wire_output->retained_bytes());
  }
  return bytes;
}
std::size_t raw_events_bytes(const std::vector<RawWire>& raws) {
  std::size_t bytes = 0;
  for (const auto& r : raws) {
    bytes = add_size(bytes, r.type.size());
    if (r.payload) bytes = add_size(bytes, r.payload->retained_bytes());
  }
  return bytes;
}
std::size_t event_bytes(const ServerEvent& event) {
  std::size_t bytes = sizeof(ServerEvent);
  if (const auto* s = std::get_if<ResponseStreamEvent>(&event)) {
    bytes = add_size(bytes, s->type.size());
    bytes = add_size(bytes, s->stream_id.size());
    bytes = add_size(bytes, s->response_id.size());
    bytes = add_size(bytes, s->item_id.size());
    bytes = add_size(bytes, s->delta ? s->delta->size() : 0);
    bytes = add_size(bytes, s->raw ? s->raw->retained_bytes() : 0);
  } else if (const auto* t = std::get_if<ResponseTerminal>(&event)) {
    bytes = add_size(bytes, t->stream_id.size());
    bytes = add_size(bytes, t->response_id.size());
    if (const auto* c = std::get_if<Completion>(&t->outcome)) {
      bytes = add_size(bytes, messages_bytes(c->messages));
      bytes = add_size(bytes, raw_events_bytes(c->raw_events));
      bytes = add_size(bytes, usage_bytes(c->usage));
      bytes = add_size(bytes, c->stop.raw.size());
      bytes = add_size(bytes, c->stop.sequence ? c->stop.sequence->size() : 0);
      bytes = add_size(bytes, c->stop.details ? c->stop.details->retained_bytes() : 0);
      bytes = add_size(bytes, c->secret.size());
      bytes = add_size(bytes, c->model.requested.size());
      bytes = add_size(bytes, c->model.served.size());
      bytes = add_size(bytes, c->model.served_by ? c->model.served_by->size() : 0);
      bytes = add_size(bytes, c->wire_envelope ? c->wire_envelope->retained_bytes() : 0);
    } else if (const auto* f = std::get_if<Failure>(&t->outcome)) {
      bytes = add_size(bytes, messages_bytes(f->partial.messages));
      bytes = add_size(bytes, raw_events_bytes(f->partial.raw_events));
      bytes = add_size(bytes, usage_bytes(f->partial.usage));
      bytes = add_size(bytes, f->partial.wire_envelope ? f->partial.wire_envelope->retained_bytes() : 0);
      bytes = add_size(bytes, f->error.safe_message.size());
      bytes = add_size(bytes, f->error.vendor_code.size());
      bytes = add_size(bytes, f->error.reason.size());
    }
  } else if (const auto* st = std::get_if<SteerEvent>(&event)) {
    bytes = add_size(bytes, st->stream_id.size());
    bytes = add_size(bytes, st->steer_id.size());
    bytes = add_size(bytes, st->previous_response_id.size());
    bytes = add_size(bytes, st->error_code.size());
    bytes = add_size(bytes, st->error_message.size());
    bytes = add_size(bytes, st->raw ? st->raw->retained_bytes() : 0);
  } else if (const auto* b = std::get_if<ContentPartBufferEvent>(&event)) {
    bytes = add_size(bytes, b->stream_id.size());
    bytes = add_size(bytes, b->buffer_id.size());
    bytes = add_size(bytes, b->raw ? b->raw->retained_bytes() : 0);
  } else if (const auto* e = std::get_if<ErrorEvent>(&event)) {
    bytes = add_size(bytes, e->stream_id.size());
    bytes = add_size(bytes, e->error_type.size());
    bytes = add_size(bytes, e->code.size());
    bytes = add_size(bytes, e->message.size());
    bytes = add_size(bytes, e->param.size());
    bytes = add_size(bytes, e->error.safe_message.size());
    bytes = add_size(bytes, e->error.vendor_code.size());
    bytes = add_size(bytes, e->error.reason.size());
    bytes = add_size(bytes, e->raw ? e->raw->retained_bytes() : 0);
  } else if (const auto* u = std::get_if<UnmodelledEvent>(&event)) {
    bytes = add_size(bytes, u->type.size());
    bytes = add_size(bytes, u->stream_id.size());
    bytes = add_size(bytes, u->raw ? u->raw->retained_bytes() : 0);
  }
  return bytes;
}
}  // namespace

struct SessionState {
  std::mutex mutex;
  std::condition_variable changed;
  std::unique_ptr<Codec> codec;
  transport::WsSession socket;
  Options options;
  std::vector<descriptor::CloseCodeFact> closes;
  struct Arrived { ServerEvent event; std::size_t bytes = 0; };
  std::deque<Arrived> events;
  std::size_t inbound_bytes = 0;
  bool done = false, closing = false, socket_ready = false, pending_close = false;
  std::uint16_t pending_close_code = 0;
  std::string pending_close_reason;
  std::optional<Error> error, last_error;
  transport::WsResult result;

  void take_locked(std::vector<ServerEvent>& decoded, std::vector<Usage>& renewals) {
    for (auto& ev : decoded) {
      const std::size_t bytes = event_bytes(ev);
      inbound_bytes = add_size(inbound_bytes, bytes);
      if (const auto* terminal = std::get_if<ResponseTerminal>(&ev)) {
        if (const auto* completion = std::get_if<Completion>(&terminal->outcome))
          renewals.push_back(completion->usage);
      }
      events.push_back({std::move(ev), bytes});
    }
  }
};

Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&&) noexcept = default;
Session::~Session() {
  if (state_) state_->socket.cancel();
}

bool Session::send(ClientEvent event) {
  if (!state_) return false;
  std::lock_guard lock(state_->mutex);
  auto& s = *state_;
  if (s.done || s.closing) return false;
  auto encoded = s.codec->encode(event);
  if (auto* err = std::get_if<Error>(&encoded)) {
    s.last_error = *err;
    return false;
  }
  if (!s.socket.send_text(std::get<std::string>(std::move(encoded)))) {
    s.closing = true;
    s.last_error = session_error(ErrorKind::Transport, "runtime.responses_ws.closed");
    return false;
  }
  return true;
}

std::optional<ServerEvent> Session::next_event(std::chrono::milliseconds timeout) {
  if (!state_) return std::nullopt;
  auto& s = *state_;
  const auto start_now = std::chrono::steady_clock::now();
  const auto until = timeout <= std::chrono::milliseconds::zero()
                         ? start_now
                         : (timeout >= std::chrono::steady_clock::time_point::max() - start_now
                                ? std::chrono::steady_clock::time_point::max()
                                : start_now + timeout);
  std::unique_lock lock(s.mutex);
  if (auto refusal = blocking_refusal(s.options)) {
    s.last_error = std::move(refusal);
    return std::nullopt;
  }
  for (;;) {
    if (!s.events.empty()) {
      auto arrived = std::move(s.events.front());
      s.events.pop_front();
      s.inbound_bytes -= std::min(s.inbound_bytes, arrived.bytes);
      return std::move(arrived.event);
    }
    if (s.done) return std::nullopt;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until) return std::nullopt;
    s.changed.wait_for(lock, until - now);
  }
}

bool Session::ended() const {
  if (!state_) return true;
  std::lock_guard lock(state_->mutex);
  return state_->done && state_->events.empty();
}
std::optional<Error> Session::last_error() const {
  if (!state_) return std::nullopt;
  std::lock_guard lock(state_->mutex);
  return state_->last_error;
}
void Session::close() {
  if (!state_) return;
  {
    std::lock_guard lock(state_->mutex);
    state_->closing = true;
  }
  state_->socket.close();
}
void Session::cancel() noexcept {
  if (state_) state_->socket.cancel();
}
Outcome Session::join() {
  if (!state_) return {session_error(ErrorKind::Misuse, "runtime.responses_ws.invalid")};
  if (auto refusal = blocking_refusal(state_->options)) {
    {
      std::lock_guard lock(state_->mutex);
      state_->last_error = refusal;
    }
    return {std::move(refusal)};
  }
  state_->socket.join();
  std::unique_lock lock(state_->mutex);
  state_->changed.wait(lock, [&] { return state_->done; });
  return {state_->error, state_->result.close_code, state_->result.close_reason, state_->result.clean};
}

std::variant<Session, Error> open(transport::Transport& transport, const descriptor::ValidatedDescriptor& descriptor,
                                  std::string_view api_key, Options options) {
  auto connection = connect(descriptor, api_key);
  if (auto* error = std::get_if<Error>(&connection)) return *error;
  auto state = std::make_shared<SessionState>();
  state->codec = std::make_unique<Codec>(descriptor, options.limits);
  state->options = std::move(options);
  if (!state->options.runtime_policy) state->options.runtime_policy = configuration::builtin_runtime_policy();
  if (const auto* fact = descriptor.policy()->endpoint("responses_ws", descriptor.base_url()))
    state->closes = fact->close_codes;

  transport::WsRequest request;
  request.url = std::get<Connection>(connection).url;
  for (auto& [name, value] : std::get<Connection>(connection).headers)
    request.headers.push_back({std::move(name), std::move(value)});
  if (state->options.deadline) {
    request.deadline = *state->options.deadline;
  } else {
    const auto now = std::chrono::steady_clock::now();
    request.deadline = state->options.max_duration >= std::chrono::steady_clock::time_point::max() - now
                           ? std::chrono::steady_clock::time_point::max()
                           : now + state->options.max_duration;
  }
  request.ca_file = state->options.ca_file;

  std::weak_ptr<SessionState> weak = state;
  transport::WsCallbacks callbacks;
  callbacks.on_message = [weak](transport::WsMessageKind kind, std::string_view data) {
    auto s = weak.lock();
    if (!s) return;
    std::vector<Usage> renewals;
    bool overflow = false, failed = false, close_now = false;
    {
      std::lock_guard lock(s->mutex);
      if (s->error || s->done) return;
      auto decoded = s->codec->decode(kind == transport::WsMessageKind::Binary, data);
      if (auto* error = std::get_if<Error>(&decoded)) {
        s->error = *error;
        s->closing = true;
        failed = true;
      } else {
        s->take_locked(std::get<std::vector<ServerEvent>>(decoded), renewals);
        if (s->inbound_bytes > s->options.inbound_event_bytes) {
          s->error = session_error(ErrorKind::ResourceLimit, "runtime.responses_ws.inbound_overflow");
          s->closing = true;
          overflow = true;
        }
      }
      if (failed || overflow) {
        const auto code = failed ? transport::ws_close::ProtocolError : transport::ws_close::TooBig;
        if (s->socket_ready) close_now = true;
        else { s->pending_close = true; s->pending_close_code = code; s->pending_close_reason.clear(); }
      }
    }
    s->changed.notify_all();
    if (failed || overflow) {
      if (close_now) s->socket.close(failed ? transport::ws_close::ProtocolError : transport::ws_close::TooBig);
      return;
    }
    if (s->options.renew) {
      for (const auto& usage : renewals) {
        if (!s->options.renew(usage)) {
          bool close_budget = false;
          {
            std::lock_guard lock(s->mutex);
            if (!s->error) s->error = session_error(ErrorKind::ResourceLimit, "runtime.responses_ws.lease_refused");
            s->closing = true;
            if (s->socket_ready) close_budget = true;
            else { s->pending_close = true; s->pending_close_code = transport::ws_close::Normal; s->pending_close_reason = "budget"; }
          }
          if (close_budget) s->socket.close(transport::ws_close::Normal, "budget");
          return;
        }
      }
    }
  };
  callbacks.on_done = [weak](const transport::WsResult& result) {
    auto s = weak.lock();
    if (!s) return;
    std::vector<Usage> renewals;
    {
      std::lock_guard lock(s->mutex);
      if (!s->error) {
        const ErrorKind close_kind =
            result.transport.status == transport::Status::Cancelled ? ErrorKind::Cancelled
            : result.transport.status == transport::Status::DeadlineExceeded ? ErrorKind::DeadlineExceeded
                                                                             : ErrorKind::Truncated;
        auto tail = s->codec->finish(close_kind);
        s->take_locked(tail, renewals);
      }
    }
    if (s->options.renew) {
      for (const auto& usage : renewals) {
        if (!s->options.renew(usage)) {
          std::lock_guard lock(s->mutex);
          if (!s->error) s->error = session_error(ErrorKind::ResourceLimit, "runtime.responses_ws.lease_refused");
          break;
        }
      }
    }
    {
      std::lock_guard lock(s->mutex);
      s->done = true;
      s->result = result;
      if (!s->error && !s->closing) {
        if (!result.clean) s->error = ended_early(result, *s->options.runtime_policy);
        else s->error = ended_by_provider(result, s->closes, *s->options.runtime_policy);
      }
    }
    s->changed.notify_all();
  };
  auto socket = transport::open_websocket(transport, std::move(request), std::move(callbacks));
  bool do_close = false;
  std::uint16_t close_code = 0;
  std::string close_reason;
  {
    std::lock_guard lock(state->mutex);
    state->socket = std::move(socket);
    state->socket_ready = true;
    if (state->pending_close) {
      do_close = true;
      close_code = state->pending_close_code;
      close_reason = std::move(state->pending_close_reason);
      state->pending_close = false;
    }
  }
  if (do_close) state->socket.close(close_code, std::move(close_reason));
  return Session(std::move(state));
}
}  // namespace sp::responses_ws
