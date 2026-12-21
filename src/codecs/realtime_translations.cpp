#include "codecs/realtime_translations.h"
#include "codecs/reason.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"

namespace sp::realtime_translations {
namespace {
std::string text_of(json::Value value) { return value.is_string() ? std::string(value.as_string()) : std::string(); }
std::string sha256_hex(std::string_view text) {
  std::string hex;
  hex.reserve(64);
  for (const auto byte : crypto::sha256(text)) {
    hex += "0123456789abcdef"[byte >> 4];
    hex += "0123456789abcdef"[byte & 15];
  }
  return hex;
}
}  // namespace

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), limits_(limits) {}

bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)});
  return false;
}

bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  if (!descriptor_.policy()->endpoint("realtime_translations", descriptor_.base_url()))
    return fail(ErrorKind::Unsupported, reason::realtime_translations::endpoint_not_admitted);
  auto parsed = json::parse(body, {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* error = std::get_if<json::ParseError>(&parsed))
    return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit
                    : ErrorKind::ProtocolCorrupt,
                reason::realtime_translations::response_json_invalid);
  const auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::realtime_translations::response_not_object);
  if (root.get("error").valid() && !root.get("error").is_null())
    return fail(ErrorKind::RemoteFailure, reason::realtime_translations::response_remote_error);

  const auto val = root.get("value");
  if (!val.is_string() || val.as_string().empty())
    return fail(ErrorKind::ProtocolCorrupt, reason::realtime_translations::secret_required);
  const std::string_view secret = val.as_string();

  std::optional<std::uint64_t> expires_at;
  const auto expires_val = root.get("expires_at");
  if (expires_val.valid() && !expires_val.is_null()) {
    if (!expires_val.is_uint())
      return fail(ErrorKind::ProtocolCorrupt, reason::realtime_translations::expires_at_invalid);
    expires_at = expires_val.as_uint();
  }
  const auto session = root.get("session");
  if (session.valid() && !session.is_null() && !session.is_object())
    return fail(ErrorKind::ProtocolCorrupt, reason::realtime_translations::session_invalid);

  // Store the raw ephemeral client secret strictly in Completion::secret; allowlist only
  // `token_sha256`, optional `expires_at`, and optional `session.id` in RawWire.
  accumulator_.secret(std::string(secret));
  std::string redacted;
  json::BoundedWriter w({limits_.max_content_bytes, limits_.max_json_depth}, &redacted);
  w.raw("{\"token_sha256\":").quoted(sha256_hex(secret));
  if (expires_at) w.raw(",\"expires_at\":").raw(std::to_string(*expires_at));
  if (session.is_object()) {
    const auto sid = session.get("id");
    if (sid.is_string() && !sid.as_string().empty() &&
        sid.as_string().find(secret) == std::string_view::npos) {
      w.raw(",\"session\":{\"id\":").quoted(sid.as_string()).raw("}");
    }
  }
  w.raw("}");
  if (!w.ok()) return fail(ErrorKind::ResourceLimit, reason::realtime_translations::response_json_invalid);
  auto meta = json::parse(redacted, {limits_.max_content_bytes, limits_.max_json_depth});
  if (!std::holds_alternative<json::Document>(meta))
    return fail(ErrorKind::ProtocolCorrupt, reason::realtime_translations::response_json_invalid);
  if (!emit(RawWire{"realtime_translations.client_secret.created",
                    std::make_shared<const json::Document>(std::move(std::get<json::Document>(meta)))}))
    return false;
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) &&
         emit(MessageSeal{{0}}) && emit(Commit{"realtime_translations.client_secret+normal_close"});
}

Outcome typed(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  ClientSecret out;
  out.value = completion.secret;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "realtime_translations.client_secret.created" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.token_sha256 = text_of(root.get("token_sha256"));
    if (root.get("expires_at").is_uint()) out.expires_at = root.get("expires_at").as_uint();
    if (const auto session = root.get("session"); session.is_object())
      out.session_id = text_of(session.get("id"));
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
}  // namespace sp::realtime_translations
