// Full-duplex HTTP/2 session backend for SchemaProvider::transport (compiled only when SP_BUILD_GRPC_NGHTTP2=1).
#include "transport/h2_transport.h"

#include "transport/io_thread.h"

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <nghttp2/nghttp2.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace sp::transport {
namespace {

using H2Ssize = decltype(nghttp2_session_mem_send(nullptr, nullptr));

void safe_cancel(asio::steady_timer& timer) noexcept {
  try {
    timer.cancel();
  } catch (...) {
  }
}

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool is_loopback_host(std::string_view host) noexcept {
  if (ascii_lower(host) == "localhost") return true;
  asio::error_code ec;
  const auto addr = asio::ip::make_address(host, ec);
  return !ec && addr.is_loopback();
}

struct ParsedUrl {
  bool tls = false;
  std::string host;
  std::uint16_t port = 0;
  std::string authority;
  std::string path;
};

bool parse_h2_url(std::string_view url, ParsedUrl& out, std::string& err) {
  for (const char ch : url) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc <= 0x20 || uc == 0x7f) {
      err = "URL contains control or whitespace character";
      return false;
    }
  }
  if (url.find('#') != std::string_view::npos) {
    err = "URL fragment not allowed";
    return false;
  }

  std::string_view rest;
  if (url.size() > 8 && ascii_lower(url.substr(0, 8)) == "https://") {
    out.tls = true;
    out.port = 443;
    rest = url.substr(8);
  } else if (url.size() > 7 && ascii_lower(url.substr(0, 7)) == "http://") {
    out.tls = false;
    out.port = 80;
    rest = url.substr(7);
  } else {
    err = "gRPC URL must use http:// or https://";
    return false;
  }

  const auto slash = rest.find('/');
  const std::string_view auth_raw = slash == std::string_view::npos ? rest : rest.substr(0, slash);
  out.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
  if (auth_raw.empty() || auth_raw.find('@') != std::string_view::npos) {
    err = "invalid authority in URL";
    return false;
  }

  std::string_view host_part = auth_raw;
  std::string_view port_part;
  if (auth_raw.front() == '[') {
    const auto close = auth_raw.find(']');
    if (close == std::string_view::npos || close == 1) {
      err = "malformed IPv6 host literal";
      return false;
    }
    host_part = auth_raw.substr(1, close - 1);
    if (close + 1 < auth_raw.size()) {
      if (auth_raw[close + 1] != ':') {
        err = "unexpected character after IPv6 host";
        return false;
      }
      port_part = auth_raw.substr(close + 2);
    }
  } else {
    const auto colon = auth_raw.rfind(':');
    if (colon != std::string_view::npos) {
      host_part = auth_raw.substr(0, colon);
      port_part = auth_raw.substr(colon + 1);
    }
  }
  if (host_part.empty()) {
    err = "empty host in URL";
    return false;
  }
  if (!port_part.empty()) {
    unsigned p = 0;
    const auto res = std::from_chars(port_part.data(), port_part.data() + port_part.size(), p);
    if (res.ec != std::errc{} || res.ptr != port_part.data() + port_part.size() || p == 0 || p > 65535u) {
      err = "invalid port in URL";
      return false;
    }
    out.port = static_cast<std::uint16_t>(p);
  }

  out.host = std::string(host_part);
  if (!out.tls && !is_loopback_host(out.host)) {
    err = "cleartext http:// is allowed only for loopback hosts";
    return false;
  }
  out.authority = std::string(auth_raw);
  return true;
}

bool valid_header_name(std::string_view name) noexcept {
  if (name.empty() || name.front() == ':') return false;
  for (const char ch : name) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
                    uc == '!' || uc == '#' || uc == '$' || uc == '%' || uc == '&' || uc == '\'' || uc == '*' ||
                    uc == '+' || uc == '-' || uc == '.' || uc == '^' || uc == '_' || uc == '`' || uc == '|' ||
                    uc == '~';
    if (!ok) return false;
  }
  return true;
}

bool valid_header_value(std::string_view val) noexcept {
  for (const char ch : val) {
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc == '\r' || uc == '\n' || uc == '\0') return false;
  }
  return true;
}

struct ConnKey {
  bool tls = false;
  std::string host;
  std::uint16_t port = 0;
  std::string ca_file;

  bool operator<(const ConnKey& o) const noexcept {
    if (tls != o.tls) return tls < o.tls;
    if (port != o.port) return port < o.port;
    if (host != o.host) return host < o.host;
    return ca_file < o.ca_file;
  }
};

class H2Core;
struct H2Conn;

struct StreamState : std::enable_shared_from_this<StreamState> {
  StreamState(std::weak_ptr<H2Core> c, H2StreamRequest r, H2StreamCallbacks cbk, ParsedUrl u,
              asio::io_context& ioc)
      : core(std::move(c)),
        req(std::move(r)),
        cb(std::move(cbk)),
        parsed(std::move(u)),
        deadline_timer(ioc),
        connect_timer(ioc),
        first_byte_timer(ioc),
        idle_timer(ioc),
        last_activity(std::chrono::steady_clock::now()) {}

  std::weak_ptr<H2Core> core;
  H2StreamRequest req;
  H2StreamCallbacks cb;
  ParsedUrl parsed;

  std::shared_ptr<H2Conn> conn;
  std::int32_t stream_id = -1;

  // Send side (guarded by send_mu for thread-safe caller send_data/half_close).
  std::mutex send_mu;
  std::deque<std::string> send_queue;
  std::size_t send_queue_bytes = 0;
  bool half_closed = false;
  bool closed_for_send = false;
  bool send_deferred = false;

  // I/O-thread-only protocol state.
  Stage reached = Stage::Queued;
  bool head_delivered = false;
  bool current_block_is_trailer = false;
  bool current_block_is_info = false;
  int http_status = 0;
  int current_status = 0;
  std::size_t current_block_bytes = 0;
  std::vector<Header> current_headers;
  std::vector<Header> accumulated_trailers;
  std::size_t accumulated_trailer_bytes = 0;
  bool size_overflow = false;
  bool callback_threw = false;

  bool server_end_stream = false;
  bool recv_paused = false;
  std::deque<std::string> pending_recv;
  bool has_pending_trailers = false;
  bool deferred_close = false;
  std::uint32_t deferred_close_code = 0;

  bool done = false;

  asio::steady_timer deadline_timer;
  asio::steady_timer connect_timer;
  asio::steady_timer first_byte_timer;
  asio::steady_timer idle_timer;
  std::chrono::steady_clock::time_point last_activity;
};

struct H2Conn : std::enable_shared_from_this<H2Conn> {
  explicit H2Conn(std::weak_ptr<H2Core> c, ConnKey k, asio::io_context& ioc)
      : core(std::move(c)),
        key(std::move(k)),
        resolver(ioc),
        tcp_sock(ioc) {}

  ~H2Conn() {
    if (session) {
      nghttp2_session_del(session);
      session = nullptr;
    }
  }

  std::weak_ptr<H2Core> core;
  ConnKey key;
  asio::ip::tcp::resolver resolver;
  std::unique_ptr<asio::ssl::context> ssl_ctx;
  std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_sock;
  asio::ip::tcp::socket tcp_sock;

  nghttp2_session* session = nullptr;
  bool resolving = false;
  bool connecting = true;
  bool connected = false;
  bool draining = false;
  bool closed = false;
  bool in_recv = false;
  bool in_send = false;
  bool write_in_flight = false;
  bool tls_failed = false;

  std::size_t max_concurrent_streams = 100;
  std::uint32_t initial_stream_window_bytes = 65536u;
  std::vector<std::shared_ptr<StreamState>> waiting_streams;
  std::map<std::int32_t, std::shared_ptr<StreamState>> active_streams;

  std::vector<unsigned char> read_buf = std::vector<unsigned char>(16384u);
  std::string write_buf;
};

class H2Core : public std::enable_shared_from_this<H2Core> {
 public:
  H2Core() : work_guard_(asio::make_work_guard(ioc_)) {}
  asio::io_context& ioc_ref() noexcept { return ioc_; }

  void start_thread() {
    io_thread_ = std::thread([self = shared_from_this()]() {
      detail::mark_io_thread();
      self->ioc_.run();
      std::lock_guard<std::mutex> lk(self->lifecycle_mu_);
      self->io_stopped_ = true;
    });
  }

  void shutdown() noexcept {
    {
      std::lock_guard<std::mutex> lk(lifecycle_mu_);
      if (!shutting_down_.exchange(true)) {
        asio::post(ioc_, [self = shared_from_this()]() { self->close_all_on_io(); });
        work_guard_.reset();
      }
    }
    std::lock_guard<std::mutex> jlk(join_mu_);
    if (!io_thread_.joinable()) return;
    if (on_io_thread()) {
      std::thread([t = std::move(io_thread_)]() mutable {
        if (t.joinable()) t.join();
      }).detach();
    } else {
      io_thread_.join();
    }
  }

  template <typename Fn>
  bool post_if_running(Fn&& fn) noexcept {
    std::lock_guard<std::mutex> lk(lifecycle_mu_);
    if (shutting_down_.load(std::memory_order_acquire) || io_stopped_) {
      return false;
    }
    try {
      asio::post(ioc_, std::forward<Fn>(fn));
      return true;
    } catch (...) {
      return false;
    }
  }

  void begin_stream(const std::shared_ptr<StreamState>& st, std::string immediate_err) {
    const bool posted = post_if_running([self = shared_from_this(), st, err = std::move(immediate_err)]() mutable {
            if (self->shutting_down_.load(std::memory_order_relaxed)) {
              self->finish_stream(st, Status::Cancelled, FailureKind::None, 0, false, "transport shutting down");
              return;
            }
            if (!err.empty()) {
              self->finish_stream(st, Status::Failed, FailureKind::Misuse, 0, false, std::move(err));
              return;
            }
            self->arm_timers(st);
            if (st->done) return;

            const ConnKey key{st->parsed.tls, st->parsed.host, st->parsed.port, st->req.ca_file};
            std::shared_ptr<H2Conn> target_conn;
            auto pit = self->pool_.find(key);
            if (pit != self->pool_.end()) {
              auto& vec = pit->second;
              for (auto& c : vec) {
                if (!c->closed && !c->draining &&
                    c->active_streams.size() + c->waiting_streams.size() < c->max_concurrent_streams) {
                  target_conn = c;
                  break;
                }
              }
            }
            if (!target_conn) {
              target_conn = std::make_shared<H2Conn>(self, key, self->ioc_);
              const std::uint32_t win = static_cast<std::uint32_t>(
                  std::min<std::size_t>(st->req.initial_stream_window_bytes, 16u * 1024u * 1024u));
              target_conn->initial_stream_window_bytes = std::max<std::uint32_t>(win, 16384u);
              self->pool_[key].push_back(target_conn);
              self->all_conns_.erase(
                  std::remove_if(self->all_conns_.begin(), self->all_conns_.end(),
                                 [](const std::weak_ptr<H2Conn>& w) { return w.expired(); }),
                  self->all_conns_.end());
              self->all_conns_.push_back(target_conn);
              target_conn->waiting_streams.push_back(st);
              st->conn = target_conn;
              self->start_connect(target_conn);
              return;
            }

            st->conn = target_conn;
            if (target_conn->connected) {
              self->submit_stream_on_conn(target_conn, st);
            } else {
              target_conn->waiting_streams.push_back(st);
            }
          });
    if (!posted) {
      finish_stream(st, Status::Cancelled, FailureKind::None, 0, false, "transport shutting down");
    }
  }

  void notify_send_ready(const std::shared_ptr<StreamState>& st) noexcept {
    post_if_running([self = shared_from_this(), st]() {
      auto conn = st->conn;
      if (st->done || !conn || conn->closed || !conn->session || st->stream_id <= 0) return;
      bool need_resume = false;
      {
        std::lock_guard lk(st->send_mu);
        if (st->send_deferred) {
          st->send_deferred = false;
          need_resume = true;
        }
      }
      if (need_resume) {
        nghttp2_session_resume_data(conn->session, st->stream_id);
        self->do_write(conn);
      }
    });
  }

  void resume_stream(const std::shared_ptr<StreamState>& st) noexcept {
    post_if_running([self = shared_from_this(), st]() {
      if (st->done) return;
      st->recv_paused = false;
      while (!st->pending_recv.empty() && !st->done && !st->recv_paused) {
        std::string front = std::move(st->pending_recv.front());
        bool keep = true;
        if (st->cb.on_data) {
          try {
            keep = st->cb.on_data(std::string_view(front));
          } catch (...) {
            st->callback_threw = true;
            st->pending_recv.pop_front();
            self->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::CallbackError,
                               "on_data callback threw exception");
            return;
          }
        }
        if (!keep) {
          st->pending_recv.front() = std::move(front);
          st->recv_paused = true;
          return;
        }
        st->pending_recv.pop_front();
        auto conn = st->conn;
        if (conn && conn->session && st->stream_id > 0) {
          nghttp2_session_consume(conn->session, st->stream_id, front.size());
        }
      }
      if (auto conn = st->conn; conn && conn->session) self->do_write(conn);

      if (!st->recv_paused && st->pending_recv.empty() && !st->done) {
        if (st->has_pending_trailers) {
          st->has_pending_trailers = false;
          self->deliver_trailers(st);
          if (st->done) return;
        }
        if (st->deferred_close) {
          st->deferred_close = false;
          auto done_conn = st->conn;
          if (st->size_overflow) {
            self->finish_stream(st, Status::Failed, FailureKind::ResponseTooLarge, 0, false,
                                "HTTP/2 response headers/trailers exceeded bound");
          } else {
            self->finish_stream(st, Status::Completed, FailureKind::None, st->deferred_close_code, false, {});
          }
          self->drain_waiting(done_conn);
        }
      }
    });
  }

  void cancel_stream(const std::shared_ptr<StreamState>& st) noexcept {
    post_if_running([self = shared_from_this(), st]() {
      if (st->done) return;
      self->abort_stream(st, NGHTTP2_CANCEL, Status::Cancelled, FailureKind::None, "cancelled");
    });
  }

 private:
  asio::io_context ioc_;
  asio::executor_work_guard<asio::io_context::executor_type> work_guard_;
  std::thread io_thread_;
  std::mutex join_mu_;
  std::mutex lifecycle_mu_;
  bool io_stopped_ = false;
  std::atomic<bool> shutting_down_{false};
  std::map<ConnKey, std::vector<std::shared_ptr<H2Conn>>> pool_;
  std::vector<std::weak_ptr<H2Conn>> all_conns_;

  static void cancel_all_timers(const std::shared_ptr<StreamState>& st) noexcept {
    safe_cancel(st->deadline_timer);
    safe_cancel(st->connect_timer);
    safe_cancel(st->first_byte_timer);
    safe_cancel(st->idle_timer);
  }

  void note_activity(const std::shared_ptr<StreamState>& st) {
    st->last_activity = std::chrono::steady_clock::now();
  }

  void arm_timers(const std::shared_ptr<StreamState>& st) {
    const auto now = std::chrono::steady_clock::now();
    if (st->req.deadline != std::chrono::steady_clock::time_point::max()) {
      if (st->req.deadline <= now) {
        finish_stream(st, Status::DeadlineExceeded, FailureKind::None, 0, false, "deadline expired");
        return;
      }
      st->deadline_timer.expires_at(st->req.deadline);
      st->deadline_timer.async_wait([self = shared_from_this(), st](const asio::error_code& ec) {
        if (ec || st->done) return;
        self->abort_stream(st, NGHTTP2_CANCEL, Status::DeadlineExceeded, FailureKind::None, "deadline exceeded");
      });
    }
    if (st->req.connect_timeout && st->req.connect_timeout->count() > 0) {
      st->connect_timer.expires_after(*st->req.connect_timeout);
      st->connect_timer.async_wait([self = shared_from_this(), st](const asio::error_code& ec) {
        if (ec || st->done || st->reached >= Stage::Connected) return;
        self->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::ConnectTimeout, "connect timeout");
      });
    }
    if (st->req.first_byte_timeout && st->req.first_byte_timeout->count() > 0) {
      st->first_byte_timer.expires_after(*st->req.first_byte_timeout);
      st->first_byte_timer.async_wait([self = shared_from_this(), st](const asio::error_code& ec) {
        if (ec || st->done || st->reached >= Stage::ResponseStarted) return;
        self->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::FirstByteTimeout, "first-byte timeout");
      });
    }
    if (st->req.idle_timeout && st->req.idle_timeout->count() > 0) {
      schedule_idle_check(st, *st->req.idle_timeout);
    }
  }

  void schedule_idle_check(const std::shared_ptr<StreamState>& st, std::chrono::milliseconds bound) {
    if (st->done || bound.count() <= 0) return;
    const auto target = st->last_activity + bound;
    st->idle_timer.expires_at(target);
    st->idle_timer.async_wait([self = shared_from_this(), st, bound](const asio::error_code& ec) {
      if (ec || st->done) return;
      const auto now = std::chrono::steady_clock::now();
      if (now >= st->last_activity + bound) {
        self->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::IdleTimeout, "idle timeout");
      } else {
        self->schedule_idle_check(st, bound);
      }
    });
  }

  void complete_stream(const std::shared_ptr<StreamState>& st,
                       Status status,
                       FailureKind failure,
                       std::uint32_t h2_code,
                       bool refused,
                       std::string detail,
                       bool send_rst,
                       std::uint32_t rst_code) {
    if (st->done) return;
    st->done = true;
    cancel_all_timers(st);
    {
      std::lock_guard lk(st->send_mu);
      st->closed_for_send = true;
      st->half_closed = true;
      st->send_queue.clear();
      st->send_queue_bytes = 0;
    }
    auto conn = std::move(st->conn);
    std::size_t discarded_unconsumed = 0;
    for (const auto& chunk : st->pending_recv) {
      discarded_unconsumed += chunk.size();
    }
    st->pending_recv.clear();
    const std::int32_t sid = st->stream_id;
    if (conn) {
      auto& waiters = conn->waiting_streams;
      waiters.erase(std::remove(waiters.begin(), waiters.end(), st), waiters.end());
      if (sid > 0) conn->active_streams.erase(sid);
    }

    H2StreamResult res;
    res.status = status;
    res.failure = failure;
    res.http_status = st->http_status;
    res.h2_error_code = h2_code;
    res.refused_stream = refused;
    res.reached = st->reached;
    res.response_head_seen = st->head_delivered;
    res.detail = std::move(detail);
    res.trailers = std::move(st->accumulated_trailers);

    auto cb = std::move(st->cb);
    st->cb = H2StreamCallbacks{};

    if (conn && conn->session && !conn->closed) {
      if (discarded_unconsumed > 0) {
        nghttp2_session_consume_connection(conn->session, discarded_unconsumed);
      }
      if (sid > 0) {
        nghttp2_session_set_stream_user_data(conn->session, sid, nullptr);
      }
      if (send_rst && sid > 0) {
        nghttp2_submit_rst_stream(conn->session, NGHTTP2_FLAG_NONE, sid, rst_code);
      }
      if (!conn->in_recv && !conn->in_send && (send_rst || discarded_unconsumed > 0)) {
        do_write(conn);
        if (send_rst) drain_waiting(conn);
      }
    } else if (conn && conn->session && sid > 0) {
      nghttp2_session_set_stream_user_data(conn->session, sid, nullptr);
    }

    if (cb.on_done) {
      try {
        cb.on_done(res);
      } catch (...) {
      }
    }
  }

  void finish_stream(const std::shared_ptr<StreamState>& st,
                     Status status,
                     FailureKind failure,
                     std::uint32_t h2_code,
                     bool refused,
                     std::string detail) {
    complete_stream(st, status, failure, h2_code, refused, std::move(detail), false, 0);
  }

  void abort_stream(const std::shared_ptr<StreamState>& st,
                    std::uint32_t err_code,
                    Status status,
                    FailureKind failure,
                    std::string detail) {
    complete_stream(st, status, failure, 0, false, std::move(detail), true, err_code);
  }

  void deliver_trailers(const std::shared_ptr<StreamState>& st) {
    if (!st->cb.on_trailers || st->done) return;
    try {
      st->cb.on_trailers(st->accumulated_trailers);
    } catch (...) {
      st->callback_threw = true;
      abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::CallbackError,
                   "on_trailers callback threw exception");
    }
  }

  void remove_conn_from_pool(std::shared_ptr<H2Conn> conn) {
    if (!conn) return;
    auto pit = pool_.find(conn->key);
    if (pit == pool_.end()) return;
    auto& vec = pit->second;
    vec.erase(std::remove(vec.begin(), vec.end(), conn), vec.end());
    if (vec.empty()) pool_.erase(pit);
  }

  void fail_conn(std::shared_ptr<H2Conn> conn, FailureKind kind, std::string reason) {
    if (!conn || conn->closed) return;
    conn->closed = true;
    remove_conn_from_pool(conn);
    asio::error_code ignored;
    conn->resolver.cancel();
    if (conn->tls_sock) {
      conn->tls_sock->lowest_layer().close(ignored);
    } else {
      conn->tcp_sock.close(ignored);
    }
    auto waiting = std::move(conn->waiting_streams);
    conn->waiting_streams.clear();
    for (const auto& st : waiting) {
      finish_stream(st, Status::Failed, kind, 0, false, reason);
    }
    std::vector<std::shared_ptr<StreamState>> actives;
    actives.reserve(conn->active_streams.size());
    for (auto& kv : conn->active_streams) actives.push_back(kv.second);
    conn->active_streams.clear();
    for (const auto& st : actives) {
      const auto fk = st->head_delivered ? FailureKind::Truncated : kind;
      finish_stream(st, Status::Failed, fk, 0, false, reason);
    }
  }

  void close_all_on_io() {
    std::vector<std::shared_ptr<H2Conn>> conns;
    for (const auto& wk : all_conns_) {
      if (auto c = wk.lock()) conns.push_back(std::move(c));
    }
    for (const auto& c : conns) {
      fail_conn(c, FailureKind::Receive, "transport shut down");
    }
    pool_.clear();
    all_conns_.clear();
  }

  void start_connect(const std::shared_ptr<H2Conn>& conn) {
    conn->resolving = true;
    const std::string port_str = std::to_string(conn->key.port);
    conn->resolver.async_resolve(
        conn->key.host, port_str,
        [self = shared_from_this(), conn](const asio::error_code& ec,
                                          asio::ip::tcp::resolver::results_type results) {
          conn->resolving = false;
          if (conn->closed) return;
          if (ec) {
            self->fail_conn(conn, FailureKind::Resolve, "DNS resolution failed");
            return;
          }
          for (const auto& st : conn->waiting_streams) {
            if (!st->done && st->reached < Stage::Resolved) st->reached = Stage::Resolved;
          }

          if (conn->key.tls) {
            conn->ssl_ctx = std::make_unique<asio::ssl::context>(asio::ssl::context::tls_client);
            SSL_CTX* native_ctx = conn->ssl_ctx->native_handle();
            SSL_CTX_set_min_proto_version(native_ctx, TLS1_2_VERSION);
            static constexpr unsigned char kAlpn[] = {2, 'h', '2'};
            SSL_CTX_set_alpn_protos(native_ctx, kAlpn, sizeof(kAlpn));
            SSL_CTX_set_verify(native_ctx, SSL_VERIFY_PEER, nullptr);
            asio::error_code tls_ec;
            if (!conn->key.ca_file.empty()) {
              conn->ssl_ctx->load_verify_file(conn->key.ca_file, tls_ec);
            } else {
              conn->ssl_ctx->set_default_verify_paths(tls_ec);
            }
            if (tls_ec) {
              self->fail_conn(conn, FailureKind::Tls, "failed to load TLS trust roots");
              return;
            }
            conn->tls_sock = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(
                self->ioc_, *conn->ssl_ctx);
            SSL* ssl = conn->tls_sock->native_handle();
            asio::error_code ip_ec;
            (void)asio::ip::make_address(conn->key.host, ip_ec);
            if (!ip_ec) {
              if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), conn->key.host.c_str()) != 1) {
                self->fail_conn(conn, FailureKind::Tls, "failed to set TLS IP verification parameter");
                return;
              }
            } else {
              SSL_set_tlsext_host_name(ssl, conn->key.host.c_str());
              if (X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), conn->key.host.c_str(),
                                              conn->key.host.size()) != 1) {
                self->fail_conn(conn, FailureKind::Tls, "failed to set TLS hostname verification parameter");
                return;
              }
            }

            asio::async_connect(
                conn->tls_sock->lowest_layer(), results,
                [self, conn](const asio::error_code& cec, const asio::ip::tcp::endpoint&) {
                  if (conn->closed) return;
                  if (cec) {
                    self->fail_conn(conn, FailureKind::Connect, "TCP connect failed");
                    return;
                  }
                  asio::error_code nd_ec;
                  conn->tls_sock->lowest_layer().set_option(asio::ip::tcp::no_delay(true), nd_ec);
                  conn->tls_sock->async_handshake(
                      asio::ssl::stream_base::client,
                      [self, conn](const asio::error_code& hec) {
                        if (conn->closed) return;
                        if (hec) {
                          const unsigned long raw = static_cast<unsigned long>(hec.value());
                          const int lib = ERR_GET_LIB(raw);
                          const int reason = ERR_GET_REASON(raw);
                          const bool alpn_rejected =
                              (hec.category() == asio::error::get_ssl_category() &&
                               lib == ERR_LIB_SSL &&
                               (reason == SSL_R_NO_APPLICATION_PROTOCOL ||
                                reason == (SSL_AD_REASON_OFFSET + SSL_AD_NO_APPLICATION_PROTOCOL)));
                          self->fail_conn(
                              conn,
                              alpn_rejected ? FailureKind::Protocol : FailureKind::Tls,
                              alpn_rejected ? "TLS peer refused ALPN h2 (HTTP/1.x refused)"
                                            : "TLS handshake or certificate verification failed");
                          return;
                        }
                        const unsigned char* alpn = nullptr;
                        unsigned int alpn_len = 0;
                        SSL_get0_alpn_selected(conn->tls_sock->native_handle(), &alpn, &alpn_len);
                        if (!alpn || alpn_len != 2u || std::memcmp(alpn, "h2", 2) != 0) {
                          self->fail_conn(conn, FailureKind::Protocol,
                                          "TLS peer did not negotiate ALPN h2 (HTTP/1.x refused)");
                          return;
                        }
                        self->on_connected(conn);
                      });
                });
          } else {
            asio::async_connect(
                conn->tcp_sock, results,
                [self, conn](const asio::error_code& cec, const asio::ip::tcp::endpoint&) {
                  if (conn->closed) return;
                  if (cec) {
                    self->fail_conn(conn, FailureKind::Connect, "TCP connect failed");
                    return;
                  }
                  asio::error_code nd_ec;
                  conn->tcp_sock.set_option(asio::ip::tcp::no_delay(true), nd_ec);
                  self->on_connected(conn);
                });
          }
        });
  }

  void on_connected(const std::shared_ptr<H2Conn>& conn) {
    conn->connecting = false;
    conn->connected = true;

    nghttp2_session_callbacks* cbs = nullptr;
    if (nghttp2_session_callbacks_new(&cbs) != 0) {
      fail_conn(conn, FailureKind::Other, "nghttp2_session_callbacks_new failed");
      return;
    }
    nghttp2_session_callbacks_set_on_begin_headers_callback(cbs, &H2Core::cb_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(cbs, &H2Core::cb_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, &H2Core::cb_frame_recv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, &H2Core::cb_data_chunk);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs, &H2Core::cb_stream_close);

    nghttp2_option* opt = nullptr;
    nghttp2_option_new(&opt);
    if (opt) {
      nghttp2_option_set_no_auto_window_update(opt, 1);
    }

    const int rc = nghttp2_session_client_new2(&conn->session, cbs, conn.get(), opt);
    if (opt) nghttp2_option_del(opt);
    nghttp2_session_callbacks_del(cbs);
    if (rc != 0 || !conn->session) {
      fail_conn(conn, FailureKind::Other, "nghttp2_session_client_new2 failed");
      return;
    }

    nghttp2_settings_entry iv[2] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, conn->initial_stream_window_bytes},
    };
    nghttp2_submit_settings(conn->session, NGHTTP2_FLAG_NONE, iv, 2);
    nghttp2_submit_window_update(conn->session, NGHTTP2_FLAG_NONE, 0, 1024 * 1024);

    auto waiting = std::move(conn->waiting_streams);
    conn->waiting_streams.clear();
    for (const auto& st : waiting) {
      if (st->done) continue;
      st->reached = Stage::Connected;
      safe_cancel(st->connect_timer);
      submit_stream_on_conn(conn, st);
    }

    do_read(conn);
    do_write(conn);
  }

  void submit_stream_on_conn(std::shared_ptr<H2Conn> conn, const std::shared_ptr<StreamState>& st) {
    if (!conn || conn->closed || conn->draining || !conn->session || st->done) return;
    if (conn->active_streams.size() >= conn->max_concurrent_streams) {
      conn->waiting_streams.push_back(st);
      return;
    }
    if (st->reached < Stage::Connected) {
      st->reached = Stage::Connected;
      safe_cancel(st->connect_timer);
    }

    std::vector<std::string> lower_names;
    lower_names.reserve(st->req.headers.size());
    std::vector<nghttp2_nv> nva;
    nva.reserve(4u + st->req.headers.size());

    const std::string scheme = st->parsed.tls ? "https" : "http";
    auto make_nv = [](std::string_view k, std::string_view v) {
      nghttp2_nv nv;
      nv.name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(k.data()));
      nv.namelen = k.size();
      nv.value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(v.data()));
      nv.valuelen = v.size();
      nv.flags = NGHTTP2_NV_FLAG_NONE;
      return nv;
    };
    nva.push_back(make_nv(":method", st->req.method));
    nva.push_back(make_nv(":scheme", scheme));
    nva.push_back(make_nv(":authority", st->parsed.authority));
    nva.push_back(make_nv(":path", st->parsed.path));
    for (const auto& h : st->req.headers) {
      lower_names.push_back(ascii_lower(h.name));
      nva.push_back(make_nv(lower_names.back(), h.value));
    }

    nghttp2_data_provider prd;
    prd.source.ptr = nullptr;
    prd.read_callback = &H2Core::cb_data_source_read;

    const std::int32_t sid =
        nghttp2_submit_request(conn->session, nullptr, nva.data(), nva.size(), &prd, nullptr);
    if (sid < 0) {
      finish_stream(st, Status::Failed, FailureKind::Protocol, 0, true, "nghttp2_submit_request failed");
      return;
    }
    st->stream_id = sid;
    st->reached = Stage::RequestStarted;
    note_activity(st);
    conn->active_streams.emplace(sid, st);
    do_write(conn);
  }

  void drain_waiting(std::shared_ptr<H2Conn> conn) {
    while (conn && !conn->closed && !conn->draining && !conn->waiting_streams.empty() &&
           conn->active_streams.size() < conn->max_concurrent_streams) {
      auto st = conn->waiting_streams.front();
      conn->waiting_streams.erase(conn->waiting_streams.begin());
      if (!st->done) submit_stream_on_conn(conn, st);
    }
  }

  void do_write(std::shared_ptr<H2Conn> conn) {
    if (!conn || conn->closed || !conn->session || conn->write_in_flight || conn->in_recv || conn->in_send) {
      return;
    }
    conn->in_send = true;
    conn->write_buf.clear();
    while (conn->write_buf.size() < 262144u) {
      const std::uint8_t* ptr = nullptr;
      const H2Ssize n = nghttp2_session_mem_send(conn->session, &ptr);
      if (conn->closed) {
        conn->in_send = false;
        return;
      }
      if (n < 0) {
        conn->in_send = false;
        fail_conn(conn, FailureKind::Protocol, "nghttp2_session_mem_send failed");
        return;
      }
      if (n == 0) break;
      conn->write_buf.append(reinterpret_cast<const char*>(ptr), static_cast<std::size_t>(n));
    }
    conn->in_send = false;
    if (conn->write_buf.empty()) return;

    conn->write_in_flight = true;
    auto on_written = [self = shared_from_this(), conn](const asio::error_code& ec, std::size_t) {
      conn->write_in_flight = false;
      if (conn->closed) return;
      if (ec) {
        self->fail_conn(conn, FailureKind::Send, "HTTP/2 socket write failed");
        return;
      }
      self->do_write(conn);
    };
    if (conn->tls_sock) {
      asio::async_write(*conn->tls_sock, asio::buffer(conn->write_buf), std::move(on_written));
    } else {
      asio::async_write(conn->tcp_sock, asio::buffer(conn->write_buf), std::move(on_written));
    }
  }

  void do_read(std::shared_ptr<H2Conn> conn) {
    if (!conn || conn->closed || !conn->session) return;
    auto on_read = [self = shared_from_this(), conn](const asio::error_code& ec, std::size_t n) {
      if (conn->closed) return;
      if (ec) {
        self->fail_conn(conn, FailureKind::Receive, "HTTP/2 socket read failed");
        return;
      }
      conn->in_recv = true;
      const H2Ssize processed =
          nghttp2_session_mem_recv(conn->session, conn->read_buf.data(), n);
      conn->in_recv = false;
      if (conn->closed) return;
      if (processed < 0) {
        self->fail_conn(conn, FailureKind::Protocol, "nghttp2_session_mem_recv protocol error");
        return;
      }
      self->do_write(conn);
      self->drain_waiting(conn);
      if (conn->closed) return;
      if (nghttp2_session_want_read(conn->session) == 0 && nghttp2_session_want_write(conn->session) == 0 &&
          conn->active_streams.empty() && conn->waiting_streams.empty()) {
        self->fail_conn(conn, FailureKind::Receive, "HTTP/2 session closed");
        return;
      }
      self->do_read(conn);
    };
    if (conn->tls_sock) {
      conn->tls_sock->async_read_some(asio::buffer(conn->read_buf), std::move(on_read));
    } else {
      conn->tcp_sock.async_read_some(asio::buffer(conn->read_buf), std::move(on_read));
    }
  }

  // ---- nghttp2 C callbacks ----
  static std::shared_ptr<StreamState> lookup_stream(H2Conn* conn, std::int32_t stream_id) {
    if (!conn) return nullptr;
    auto it = conn->active_streams.find(stream_id);
    return it == conn->active_streams.end() ? nullptr : it->second;
  }

  static H2Ssize cb_data_source_read(nghttp2_session*,
                                     std::int32_t stream_id,
                                     std::uint8_t* buf,
                                     std::size_t length,
                                     std::uint32_t* data_flags,
                                     nghttp2_data_source*,
                                     void* user_data) {
    auto* conn = static_cast<H2Conn*>(user_data);
    auto st = lookup_stream(conn, stream_id);
    if (!st || st->done) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    std::lock_guard lk(st->send_mu);
    if (!st->send_queue.empty()) {
      auto& front = st->send_queue.front();
      const std::size_t n = std::min(length, front.size());
      std::memcpy(buf, front.data(), n);
      if (n == front.size()) st->send_queue.pop_front();
      else front.erase(0, n);
      st->send_queue_bytes -= n;
      st->last_activity = std::chrono::steady_clock::now();
      return static_cast<H2Ssize>(n);
    }
    if (st->half_closed) {
      *data_flags |= NGHTTP2_DATA_FLAG_EOF;
      return 0;
    }
    st->send_deferred = true;
    return NGHTTP2_ERR_DEFERRED;
  }

  static int cb_begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    if (frame->hd.type != NGHTTP2_HEADERS) return 0;
    auto* conn = static_cast<H2Conn*>(user_data);
    auto st = lookup_stream(conn, frame->hd.stream_id);
    if (!st || st->done) return 0;
    if (st->reached < Stage::ResponseStarted) {
      st->reached = Stage::ResponseStarted;
      safe_cancel(st->first_byte_timer);
    }
    if (auto core = conn->core.lock()) core->note_activity(st);
    st->current_block_is_trailer = st->head_delivered;
    st->current_block_is_info = false;
    st->current_status = 0;
    st->current_block_bytes = 0;
    st->current_headers.clear();
    return 0;
  }

  static int cb_header(nghttp2_session* session,
                       const nghttp2_frame* frame,
                       const std::uint8_t* name,
                       std::size_t namelen,
                       const std::uint8_t* value,
                       std::size_t valuelen,
                       std::uint8_t,
                       void* user_data) {
    if (frame->hd.type != NGHTTP2_HEADERS) return 0;
    auto* conn = static_cast<H2Conn*>(user_data);
    auto st = lookup_stream(conn, frame->hd.stream_id);
    if (!st || st->done) return 0;

    const std::size_t limit =
        st->current_block_is_trailer ? st->req.max_trailer_bytes : st->req.max_head_bytes;
    if (namelen > limit || valuelen > limit - namelen || 4u > limit - namelen - valuelen) {
      st->size_overflow = true;
      nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    const std::size_t entry_bytes = namelen + valuelen + 4u;
    if (st->current_block_bytes > limit - entry_bytes ||
        (st->current_block_is_trailer && st->accumulated_trailer_bytes > limit - entry_bytes)) {
      st->size_overflow = true;
      nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    st->current_block_bytes += entry_bytes;
    if (st->current_block_is_trailer) st->accumulated_trailer_bytes += entry_bytes;

    const std::string_view nsv(reinterpret_cast<const char*>(name), namelen);
    const std::string_view vsv(reinterpret_cast<const char*>(value), valuelen);
    if (nsv == ":status") {
      int code = 0;
      const auto r = std::from_chars(vsv.data(), vsv.data() + vsv.size(), code);
      if (r.ec == std::errc{} && r.ptr == vsv.data() + vsv.size()) {
        st->current_status = code;
        st->current_block_is_info = (!st->current_block_is_trailer && code >= 100 && code < 200);
      }
      return 0;
    }
    if (!nsv.empty() && nsv.front() == ':') return 0;
    if (st->current_block_is_info) return 0;
    st->current_headers.push_back(Header{ascii_lower(nsv), std::string(vsv)});
    return 0;
  }

  static int cb_frame_recv(nghttp2_session* session, const nghttp2_frame* frame, void* user_data) {
    auto* conn = static_cast<H2Conn*>(user_data);
    auto core = conn->core.lock();
    if (!core) return 0;

    if (frame->hd.type == NGHTTP2_SETTINGS && (frame->hd.flags & NGHTTP2_FLAG_ACK) == 0) {
      for (std::size_t i = 0; i < frame->settings.niv; ++i) {
        if (frame->settings.iv[i].settings_id == NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS) {
          conn->max_concurrent_streams = std::max<std::size_t>(1u, frame->settings.iv[i].value);
        }
      }
      core->drain_waiting(conn->shared_from_this());
      return 0;
    }

    if (frame->hd.type == NGHTTP2_GOAWAY) {
      conn->draining = true;
      core->remove_conn_from_pool(conn->shared_from_this());
      const std::int32_t last_sid = frame->goaway.last_stream_id;
      const std::uint32_t goaway_code = frame->goaway.error_code;

      auto waiters = std::move(conn->waiting_streams);
      conn->waiting_streams.clear();
      for (const auto& wst : waiters) {
        core->finish_stream(wst, Status::Failed, FailureKind::Receive, goaway_code, true,
                            "HTTP/2 GOAWAY before dispatch");
      }

      std::vector<std::shared_ptr<StreamState>> reject_list;
      for (auto& kv : conn->active_streams) {
        if (kv.first > last_sid) reject_list.push_back(kv.second);
      }
      for (const auto& rst : reject_list) {
        core->finish_stream(rst, Status::Failed, FailureKind::Receive, goaway_code, true,
                            "HTTP/2 GOAWAY above last_stream_id");
      }
      return 0;
    }

    auto st = lookup_stream(conn, frame->hd.stream_id);
    if (!st || st->done) return 0;
    core->note_activity(st);

    if (frame->hd.type == NGHTTP2_HEADERS) {
      if (st->current_block_is_info) {
        st->current_headers.clear();
        return 0;
      }
      if (!st->current_block_is_trailer) {
        st->http_status = st->current_status;
        st->head_delivered = true;
        ResponseHead head;
        head.status = st->http_status;
        head.version = ResponseVersion::Http2;
        head.framing = BodyFraming::Stream;
        head.headers = std::move(st->current_headers);
        st->current_headers.clear();
        if (st->cb.on_head) {
          try {
            st->cb.on_head(head);
          } catch (...) {
            st->callback_threw = true;
            core->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::CallbackError,
                               "on_head callback threw exception");
            return 0;
          }
        }
      } else {
        for (auto& h : st->current_headers) st->accumulated_trailers.push_back(std::move(h));
        st->current_headers.clear();
        if (!st->accumulated_trailers.empty()) {
          if (st->recv_paused || !st->pending_recv.empty()) {
            st->has_pending_trailers = true;
          } else {
            core->deliver_trailers(st);
            if (st->done) return 0;
          }
        }
      }
    }

    if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
        (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
      st->server_end_stream = true;
      bool need_resume = false;
      {
        std::lock_guard lk(st->send_mu);
        if (!st->half_closed) {
          st->closed_for_send = true;
          st->half_closed = true;
          st->send_queue.clear();
          st->send_queue_bytes = 0;
          if (st->send_deferred) {
            st->send_deferred = false;
            need_resume = true;
          }
        }
      }
      if (need_resume) {
        nghttp2_session_resume_data(session, st->stream_id);
      }
    }
    return 0;
  }

  static int cb_data_chunk(nghttp2_session* session,
                           std::uint8_t,
                           std::int32_t stream_id,
                           const std::uint8_t* data,
                           std::size_t len,
                           void* user_data) {
    auto* conn = static_cast<H2Conn*>(user_data);
    auto core = conn->core.lock();
    if (!core) return 0;
    auto st = lookup_stream(conn, stream_id);
    if (!st || st->done) return 0;
    core->note_activity(st);

    const std::string_view chunk(reinterpret_cast<const char*>(data), len);
    if (st->recv_paused || !st->pending_recv.empty()) {
      st->pending_recv.emplace_back(chunk);
      return 0;
    }

    bool keep = true;
    if (st->cb.on_data) {
      try {
        keep = st->cb.on_data(chunk);
      } catch (...) {
        st->callback_threw = true;
        nghttp2_session_consume_connection(session, len);
        core->abort_stream(st, NGHTTP2_CANCEL, Status::Failed, FailureKind::CallbackError,
                           "on_data callback threw exception");
        return 0;
      }
    }
    if (keep) {
      nghttp2_session_consume(session, stream_id, len);
    } else {
      st->recv_paused = true;
      st->pending_recv.emplace_front(chunk);
    }
    return 0;
  }

  static int cb_stream_close(nghttp2_session*,
                             std::int32_t stream_id,
                             std::uint32_t error_code,
                             void* user_data) {
    auto* conn = static_cast<H2Conn*>(user_data);
    auto core = conn->core.lock();
    if (!core) return 0;
    auto st = lookup_stream(conn, stream_id);
    if (!st || st->done) return 0;

    if (st->size_overflow) {
      core->finish_stream(st, Status::Failed, FailureKind::ResponseTooLarge, error_code, false,
                          "HTTP/2 headers or trailers exceeded limit");
      core->drain_waiting(conn->shared_from_this());
      return 0;
    }
    if (error_code == NGHTTP2_REFUSED_STREAM) {
      st->reached = Stage::Connected;
      core->finish_stream(st, Status::Failed, FailureKind::Receive, error_code, true,
                          "HTTP/2 REFUSED_STREAM");
      core->drain_waiting(conn->shared_from_this());
      return 0;
    }
    if (error_code == NGHTTP2_NO_ERROR || (st->server_end_stream && error_code == NGHTTP2_CANCEL)) {
      if (st->recv_paused || !st->pending_recv.empty()) {
        st->deferred_close = true;
        st->deferred_close_code = error_code;
        return 0;
      }
      core->finish_stream(st, Status::Completed, FailureKind::None, error_code, false, {});
    } else {
      const auto fk = st->head_delivered ? FailureKind::Truncated : FailureKind::Receive;
      core->finish_stream(st, Status::Failed, fk, error_code, false,
                          "HTTP/2 stream reset (" + std::to_string(error_code) + ")");
    }
    core->drain_waiting(conn->shared_from_this());
    return 0;
  }
};

class Nghttp2StreamHandle final : public H2StreamHandle {
 public:
  Nghttp2StreamHandle(std::shared_ptr<H2Core> core, std::shared_ptr<StreamState> state)
      : core_(std::move(core)), state_(std::move(state)) {}

  ~Nghttp2StreamHandle() override { cancel(); }

  bool send_data(std::string bytes, bool end_stream) override {
    if (!state_ || !core_) return false;
    {
      std::lock_guard lk(state_->send_mu);
      if (state_->closed_for_send || state_->half_closed) return false;
      if (bytes.size() > state_->req.max_send_queue_bytes ||
          state_->send_queue_bytes > state_->req.max_send_queue_bytes - bytes.size()) {
        return false;
      }
      if (!bytes.empty()) {
        state_->send_queue_bytes += bytes.size();
        state_->send_queue.push_back(std::move(bytes));
      }
      if (end_stream) {
        state_->half_closed = true;
        state_->closed_for_send = true;
      }
    }
    core_->notify_send_ready(state_);
    return true;
  }

  bool half_close() override { return send_data(std::string{}, true); }

  void resume() noexcept override {
    if (core_ && state_) core_->resume_stream(state_);
  }

  void cancel() noexcept override {
    if (core_ && state_) core_->cancel_stream(state_);
  }

 private:
  std::shared_ptr<H2Core> core_;
  std::shared_ptr<StreamState> state_;
};

class Nghttp2StreamTransport final : public H2StreamTransport {
 public:
  Nghttp2StreamTransport() : core_(std::make_shared<H2Core>()) { core_->start_thread(); }
  ~Nghttp2StreamTransport() override { shutdown(); }

  std::unique_ptr<H2StreamHandle> open_stream(H2StreamRequest request, H2StreamCallbacks callbacks) override {
    std::string err;
    ParsedUrl parsed;
    if (!parse_h2_url(request.url, parsed, err)) {
    } else if (request.method.empty()) {
      err = "empty HTTP method";
    } else {
      for (const auto& h : request.headers) {
        if (!valid_header_name(h.name) || !valid_header_value(h.value)) {
          err = "invalid HTTP/2 request header";
          break;
        }
      }
    }
    auto st = std::make_shared<StreamState>(core_, std::move(request), std::move(callbacks), std::move(parsed),
                                            core_->ioc_ref());
    auto handle = std::make_unique<Nghttp2StreamHandle>(core_, st);
    core_->begin_stream(st, std::move(err));
    return handle;
  }

  void shutdown() noexcept override {
    if (core_) core_->shutdown();
  }

 private:
  std::shared_ptr<H2Core> core_;
};

}  // namespace

std::shared_ptr<H2StreamTransport> make_h2_stream_transport() {
  return std::make_shared<Nghttp2StreamTransport>();
}

}  // namespace sp::transport
