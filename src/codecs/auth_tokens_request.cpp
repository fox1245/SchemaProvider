#include "codecs/auth_tokens.h"
#include "codecs/reason.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>

namespace sp::auth_tokens {
namespace {
Error bad(const reason::Reason& message) { return reason::error(ErrorKind::InvalidRequest, message); }
bool interaction_segment(std::string_view value) {
  return !value.empty() && value.size() <= 256 && value != "." && value.find("..") == std::string_view::npos &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-' || c == '=';
         });
}
std::string sha256_hex(std::string_view text) {
  std::string hex;
  hex.reserve(64);
  for (const auto byte : crypto::sha256(text)) {
    hex += "0123456789abcdef"[byte >> 4];
    hex += "0123456789abcdef"[byte & 15];
  }
  return hex;
}
struct Route {
  const descriptor::EndpointFact* fact;
  std::string path;
};
std::variant<Route, Error> route(const descriptor::ValidatedDescriptor& descriptor, std::string_view op) {
  const auto* fact = descriptor.policy()->endpoint("live_interactions", descriptor.base_url());
  if (!fact) return reason::error(ErrorKind::Unsupported, reason::auth_tokens_request::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return reason::error(ErrorKind::Unsupported, reason::auth_tokens_request::path_missing);
  return Route{fact, std::string(*path)};
}
bool replace_placeholder(std::string& path, std::string_view placeholder, std::string_view value) {
  const auto at = path.find(placeholder);
  if (at == std::string::npos) return false;
  path.replace(at, placeholder.size(), value);
  return true;
}
}  // namespace

std::string_view operation(const Create&) noexcept { return "create_auth_token"; }
std::string_view operation(const Delete&) noexcept { return "delete_auth_token"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!interaction_segment(call.interaction_id)) return bad(reason::auth_tokens_request::interaction_id_invalid);
  if (call.expire_time && !endpoints::unix_seconds(*call.expire_time))
    return bad(reason::auth_tokens_request::expire_time_invalid);
  if (!replace_placeholder(path, "{id}", call.interaction_id))
    return reason::error(ErrorKind::Unsupported, reason::auth_tokens_request::path_missing);
  std::string body = call.expire_time ? "{\"expire_time\":" + json::quote(*call.expire_time) + "}" : std::string("{}");
  Encoded encoded{std::move(path), std::move(body), call.interaction_id, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!interaction_segment(call.interaction_id)) return bad(reason::auth_tokens_request::interaction_id_invalid);
  std::string_view token = call.token_id;
  constexpr std::string_view prefix = "auth_tokens/";
  if (token.starts_with(prefix)) token.remove_prefix(prefix.size());
  if (!detail::valid_token_segment(token)) return bad(reason::auth_tokens_request::token_id_invalid);
  if (!replace_placeholder(path, "{id}", call.interaction_id) || !replace_placeholder(path, "{token}", token))
    return reason::error(ErrorKind::Unsupported, reason::auth_tokens_request::path_missing);
  // Subject hashes the full prefixed form so raw tokens never appear in raw events or prepared metadata.
  const std::string full_token = std::string(prefix) + std::string(token);
  const std::string subject =
      "{\"interaction_id\":" + json::quote(call.interaction_id) + ",\"token_sha256\":" + json::quote(sha256_hex(full_token)) + "}";
  Encoded encoded{std::move(path), {}, subject, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = "DELETE";
  encoded.content_type.clear();
  return encoded;
}
}  // namespace sp::auth_tokens
