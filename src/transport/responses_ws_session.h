#pragma once
// A persistent OpenAI Responses WebSocket session (`wss://api.openai.com/v1/responses`) over `transport::Transport`.
// Mirrors `<transport/realtime_session.h>`:
//   * Inbound is pulled via bounded `next_event(timeout)`; past `inbound_event_bytes`, the session closes with
//     `runtime.responses_ws.inbound_overflow`.
//   * `renew` runs outside the session lock after each `ResponseTerminal` carrying a `Completion`; returning false
//     closes the session with `runtime.responses_ws.lease_refused`.
//   * No automatic reconnects, no Asio/libcurl/private headers exposed.
#include "codecs/responses_ws.h"
#include "configuration/runtime_policy.h"
#include "runtime/host.h"
#include "sp/config_defaults.h"
#include "transport/ws_transport.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace sp::responses_ws {
struct Options {
  std::optional<std::chrono::steady_clock::time_point> deadline{};
  std::chrono::steady_clock::duration max_duration =
      std::chrono::milliseconds{config_defaults::defaults_realtime_max_duration_ms};
  std::size_t inbound_event_bytes = config_defaults::defaults_realtime_inbound_event_bytes;
  // Invoked after each completed ResponseTerminal (outside the session lock; runs on an I/O thread).
  std::function<bool(const Usage&)> renew{};
  std::string ca_file{};
  configuration::PolicySnapshot runtime_policy = configuration::builtin_runtime_policy();
  SemanticLimits limits{};
  std::shared_ptr<runtime::Executor> executor{};
};
struct Outcome {
  std::optional<Error> error{};
  std::uint16_t close_code = 0;
  std::string close_reason{};
  bool clean = false;
};

struct SessionState;
class Session {
 public:
  Session() = default;
  Session(Session&&) noexcept;
  Session& operator=(Session&&) noexcept;
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session();

  bool valid() const noexcept { return state_ != nullptr; }
  bool send(ClientEvent);
  std::optional<ServerEvent> next_event(std::chrono::milliseconds timeout);
  bool ended() const;
  std::optional<Error> last_error() const;
  void close();
  void cancel() noexcept;
  Outcome join();

 private:
  explicit Session(std::shared_ptr<SessionState> state) : state_(std::move(state)) {}
  std::shared_ptr<SessionState> state_;
  friend std::variant<Session, Error> open(transport::Transport&, const descriptor::ValidatedDescriptor&,
                                           std::string_view, Options);
};
std::variant<Session, Error> open(transport::Transport&, const descriptor::ValidatedDescriptor&,
                                  std::string_view api_key, Options = {});
}  // namespace sp::responses_ws
