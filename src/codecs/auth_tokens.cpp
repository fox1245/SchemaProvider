#include "codecs/auth_tokens.h"
#include "codecs/reason.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>

namespace sp::auth_tokens {
namespace detail {
bool valid_token_segment(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 256 && value != "." && value.find("..") == std::string_view::npos &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}
}  // namespace detail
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

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, Kind kind, std::string subject,
             SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), kind_(kind), subject_(std::move(subject)), limits_(limits) {}

bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)});
  return false;
}

bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  if (!descriptor_.policy()->endpoint("live_interactions", descriptor_.base_url()))
    return fail(ErrorKind::Unsupported, reason::auth_tokens::endpoint_not_admitted);
  const bool deletion = kind_ == Kind::Delete;
  auto parsed = json::parse(deletion && body.empty() ? std::string_view("{}") : body,
                            {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* error = std::get_if<json::ParseError>(&parsed))
    return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit
                    : ErrorKind::ProtocolCorrupt,
                reason::auth_tokens::response_json_invalid);
  const auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::response_not_object);

  if (!deletion) {
    const auto token_val = root.get("auth_token");
    if (!token_val.is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::token_required);
    const std::string_view token = token_val.as_string();
    constexpr std::string_view prefix = "auth_tokens/";
    if (!token.starts_with(prefix) || !detail::valid_token_segment(token.substr(prefix.size())))
      return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::token_required);
    std::optional<std::uint64_t> expires_at;
    const auto expires_val = root.get("expires_at");
    if (expires_val.valid() && !expires_val.is_null()) {
      if (!expires_val.is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::expires_at_invalid);
      expires_at = endpoints::unix_seconds(expires_val.as_string());
      if (!expires_at) return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::expires_at_invalid);
    }
    // Store the raw ephemeral token strictly in `secret`, never in `RawWire`.
    accumulator_.secret(std::string(token));
    std::string redacted = "{\"token_sha256\":" + json::quote(sha256_hex(token));
    if (expires_at) redacted += ",\"expires_at\":" + std::to_string(*expires_at);
    redacted += "}";
    auto meta = json::parse(redacted);
    if (!std::holds_alternative<json::Document>(meta))
      return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::response_json_invalid);
    if (!emit(RawWire{"auth_tokens.created", std::make_shared<const json::Document>(std::move(std::get<json::Document>(meta)))}))
      return false;
  } else {
    auto subject_doc = json::parse(subject_.empty() ? std::string_view("{}") : std::string_view(subject_));
    if (!std::holds_alternative<json::Document>(subject_doc) || !std::get<json::Document>(subject_doc).root().is_object())
      return fail(ErrorKind::ProtocolCorrupt, reason::auth_tokens::response_json_invalid);
    if (!emit(RawWire{"auth_tokens.deleted", std::make_shared<const json::Document>(std::move(std::get<json::Document>(subject_doc)))}))
      return false;
  }

  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"auth_tokens.response+normal_close"});
}

Outcome typed(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Token out;
  out.auth_token = completion.secret;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "auth_tokens.created" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.token_sha256 = text_of(root.get("token_sha256"));
    if (root.get("expires_at").is_uint()) out.expires_at = root.get("expires_at").as_uint();
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}

DeleteOutcome typed_deleted(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Deleted out;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "auth_tokens.deleted" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.interaction_id = text_of(root.get("interaction_id"));
    out.token_sha256 = text_of(root.get("token_sha256"));
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
}  // namespace sp::auth_tokens
