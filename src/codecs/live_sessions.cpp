#include "codecs/live_sessions.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>

namespace sp::live_sessions {
namespace detail {
bool valid_session_id(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 256 && value != "." && value.find("..") == std::string_view::npos &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}
bool valid_event_id(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 0x21 && c < 0x7f; });
}
bool valid_speech_eagerness(std::string_view value) noexcept {
  return value == "low" || value == "medium" || value == "high";
}
bool valid_delegation_doc(const json::Document& doc, bool fork_only) noexcept {
  const auto root = doc.root();
  if (!root.is_object()) return false;
  const auto type_val = root.get("type");
  if (!type_val.is_string()) return false;
  const auto type = type_val.as_string();
  if (fork_only) {
    if (type != "responses") return false;
    const auto resp = root.get("responses");
    return !resp.valid() || resp.is_null() || resp.is_object();
  }
  if (type == "client") return true;
  if (type == "responses") return root.get("responses").is_object();
  if (type == "decisions") return root.get("decisions").is_object();
  return false;
}
}  // namespace detail
namespace {
std::string text_of(json::Value value) { return value.is_string() ? std::string(value.as_string()) : std::string(); }
}  // namespace

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, Kind kind,
             std::string subject, SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), kind_(kind), subject_(std::move(subject)), limits_(limits) {}

bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)});
  return false;
}

bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  if (!descriptor_.policy()->endpoint("live_sessions", descriptor_.base_url()))
    return fail(ErrorKind::Unsupported, reason::live_sessions::endpoint_not_admitted);
  const bool action = kind_ == Kind::Action;
  auto parsed = json::parse(action && body.empty() ? std::string_view("{}") : body,
                            {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* error = std::get_if<json::ParseError>(&parsed))
    return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit
                    : ErrorKind::ProtocolCorrupt,
                reason::live_sessions::response_json_invalid);
  const auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::live_sessions::response_not_object);
  if (root.get("error").valid() && !root.get("error").is_null())
    return fail(ErrorKind::RemoteFailure, reason::live_sessions::response_remote_error);

  if (!action) {
    if (!emit(RawWire{"live_sessions.session", wire})) return false;
    const auto session = root.get("session");
    const auto id = session.is_object() ? session.get("id") : json::Value{};
    if (!id.is_string() || id.as_string().empty())
      return fail(ErrorKind::ProtocolCorrupt, reason::live_sessions::session_id_required);
    const auto transport = root.get("transport");
    const auto type = transport.is_object() ? transport.get("type") : json::Value{};
    const auto sdp = transport.is_object() ? transport.get("sdp") : json::Value{};
    if (!type.is_string() || type.as_string() != "webrtc" || !sdp.is_string() || sdp.as_string().empty())
      return fail(ErrorKind::ProtocolCorrupt, reason::live_sessions::transport_sdp_required);
  } else {
    auto subject_doc = json::parse(subject_.empty() ? std::string_view("{}") : std::string_view(subject_));
    if (!std::holds_alternative<json::Document>(subject_doc) || !std::get<json::Document>(subject_doc).root().is_object())
      return fail(ErrorKind::ProtocolCorrupt, reason::live_sessions::response_json_invalid);
    if (!emit(RawWire{"live_sessions.action",
                      std::make_shared<const json::Document>(std::move(std::get<json::Document>(subject_doc)))}))
      return false;
  }

  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"live_sessions.response+normal_close"});
}

SessionOutcome typed_session(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Session out;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "live_sessions.session" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.session_id = text_of(root.get("session").get("id"));
    out.transport_type = text_of(root.get("transport").get("type"));
    out.sdp = text_of(root.get("transport").get("sdp"));
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}

ActionOutcome typed_action(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Action out;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "live_sessions.action" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.session_id = text_of(root.get("session_id"));
    out.operation = text_of(root.get("operation"));
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
}  // namespace sp::live_sessions
