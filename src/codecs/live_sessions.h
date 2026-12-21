#pragma once
// OpenAI GPT-Live HTTP REST endpoints (D8-rev3):
//   * POST /v1/live/sessions                 — create a WebRTC session
//   * POST /v1/live/sessions/{id}/fork       — fork a stored session over WebRTC
//   * GET  /v1/live/sessions/{id}/content    — download a stored session recording
//   * POST /v1/live/sessions/{id}/accept     — accept an incoming SIP call
//   * POST /v1/live/sessions/{id}/reject     — reject an incoming SIP call
//   * POST /v1/live/sessions/{id}/hangup     — hang up a SIP call
//   * POST /v1/live/sessions/{id}/refer      — refer/transfer a SIP call
// Dispatched via `runtime::Client::prepare(...)` / `complete(...)` / `start(...)`.
#include "codecs/endpoint.h"
#include "core/value.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::reason { struct Reason; }
namespace sp::live_sessions {
namespace detail {
bool valid_session_id(std::string_view value) noexcept;
bool valid_event_id(std::string_view value) noexcept;
bool valid_speech_eagerness(std::string_view value) noexcept;
bool valid_delegation_doc(const json::Document& doc, bool fork_only) noexcept;
}  // namespace detail

struct Create {
  std::string model;
  // Required WebRTC SDP offer containing audio (and H.264 video section when sending video).
  std::string sdp;
  std::string instructions{};
  // Preset voice name (`marin`, `alloy`, ...) or custom voice ID (`{"id":"..."}`); mutually exclusive.
  std::string voice{};
  std::optional<std::string> voice_id{};
  std::optional<bool> store{};
  std::optional<std::string> speech_eagerness{};
  std::optional<std::string> safety_identifier{};
  std::optional<std::uint32_t> idle_timeout_s{};
  bool wake_policy_speech = false;
  std::optional<double> wake_policy_vad_threshold{};
  std::shared_ptr<const json::Document> delegation{};
  std::shared_ptr<const json::Document> triggers{};
  std::shared_ptr<const json::Document> initial_input{};
  std::shared_ptr<const json::Document> client_config{};
  std::shared_ptr<const json::Document> extensions{};
};
struct Fork {
  std::string session_id;
  std::string sdp;
  std::optional<bool> store{};
  std::shared_ptr<const json::Document> delegation{};
  std::shared_ptr<const json::Document> client_config{};
  std::shared_ptr<const json::Document> extensions{};
};
struct DownloadRecording {
  std::string session_id;
  std::string path{};
  std::uint64_t max_bytes = std::uint64_t{1} << 32;
};
struct Accept {
  std::string session_id;
  std::string model;
  std::string instructions{};
  std::string voice{};
  std::optional<std::string> voice_id{};
  std::optional<bool> store{};
  std::optional<std::string> speech_eagerness{};
  std::optional<std::string> safety_identifier{};
  std::shared_ptr<const json::Document> delegation{};
  std::shared_ptr<const json::Document> triggers{};
  std::shared_ptr<const json::Document> initial_input{};
  std::shared_ptr<const json::Document> extensions{};
};
struct Reject {
  std::string session_id;
  std::uint16_t status_code = 0;
};
struct Hangup {
  std::string session_id;
};
struct Refer {
  std::string session_id;
  std::string target_uri;
};

struct Session {
  std::string session_id;
  std::string sdp;
  std::string transport_type;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
struct Action {
  std::string session_id;
  std::string operation;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
using SessionOutcome = std::variant<Session, Failure>;
using ActionOutcome = std::variant<Action, Failure>;

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Fork&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DownloadRecording&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Accept&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Reject&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Hangup&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Refer&);

std::string_view operation(const Create&) noexcept;
std::string_view operation(const Fork&) noexcept;
std::string_view operation(const DownloadRecording&) noexcept;
std::string_view operation(const Accept&) noexcept;
std::string_view operation(const Reject&) noexcept;
std::string_view operation(const Hangup&) noexcept;
std::string_view operation(const Refer&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Session, Action };
  Codec(const descriptor::ValidatedDescriptor&, Accumulator&, Kind, std::string subject, SemanticLimits = {});
  bool buffered(std::string_view body, Close close) override;
 private:
  bool fail(ErrorKind, const reason::Reason&);
  bool emit(const Event&);
  const descriptor::ValidatedDescriptor& descriptor_;
  Accumulator& accumulator_;
  Kind kind_;
  std::string subject_;
  SemanticLimits limits_;
};
SessionOutcome typed_session(const sp::Outcome&);
ActionOutcome typed_action(const sp::Outcome&);
}  // namespace sp::live_sessions
