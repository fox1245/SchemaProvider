#include "codecs/tokens.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <type_traits>

namespace sp::tokens {
namespace {
bool token(std::string_view value) {
  return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}
std::string lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}
std::variant<Encoded, Error> encode_count(const descriptor::ValidatedDescriptor& descriptor, const Count& count,
                                          bool contents_only) {
  const auto* fact = descriptor.policy()->endpoint("tokens", descriptor.base_url());
  if (!fact) return reason::error(ErrorKind::Unsupported, reason::tokens_request::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, operation(count));
  if (!path) return reason::error(ErrorKind::Unsupported, reason::tokens_request::path_missing);
  // The family request the shape counts, encoded as a buffered call would send it.
  const auto& shape = fact->shape;
  const bool google = shape == "google" || shape == "vertex";
  const bool family_matches = (shape == "anthropic" && std::holds_alternative<messages::Request>(count.request)) ||
                              (shape == "openai" && std::holds_alternative<responses::Request>(count.request)) ||
                              (google && std::holds_alternative<gemini::Request>(count.request));
  if (!family_matches) return reason::error(ErrorKind::Unsupported, reason::tokens_request::family_mismatch);
  struct Wire { std::string body, model; std::vector<std::pair<std::string, std::string>> headers; };
  auto wire = std::visit([&](const auto& typed) -> std::variant<Wire, Error> {
    using T = std::decay_t<decltype(typed)>;
    if constexpr (std::is_same_v<T, responses::Request>) {
      if (typed.lifecycle != responses::Lifecycle::Create)
        return reason::error(ErrorKind::InvalidRequest, reason::responses_request::lifecycle_request_invalid);
    }
    auto encoded = [&] {
      if constexpr (std::is_same_v<T, chat::Request>) return chat::encode(descriptor, typed, false);
      else if constexpr (std::is_same_v<T, messages::Request>) return messages::encode(descriptor, typed, false);
      else if constexpr (std::is_same_v<T, responses::Request>) return responses::encode(descriptor, typed, false);
      else return gemini::encode(descriptor, typed, false);
    }();
    if (auto* error = std::get_if<Error>(&encoded)) return *error;
    auto& value = std::get<0>(encoded);
    return Wire{std::move(value.body), typed.model, std::move(value.headers)};
  }, count.request);
  if (auto* error = std::get_if<Error>(&wire)) return *error;
  auto& [family_body, model, family_headers] = std::get<Wire>(wire);
  if (google && !token(model)) return reason::error(ErrorKind::InvalidRequest, reason::tokens_request::model_invalid);
  // A request with inline media can exceed the default JSON document limit.
  const auto& resources = descriptor.policy()->resources();
  const json::Limits limits{resources.request_bytes, resources.json_depth};
  auto parsed = json::parse(family_body, limits);
  if (!std::holds_alternative<json::Document>(parsed) || !std::get<json::Document>(parsed).root().is_object())
    return reason::error(ErrorKind::InvalidRequest, reason::tokens_request::body_invalid);
  const auto root = std::get<json::Document>(parsed).root();
  // The Gemini API takes either contents or a nested GenerateContentRequest. Cloud takes flat members.
  const bool wrap = shape == "google" && !contents_only;
  std::string body;
  body.reserve(family_body.size());
  json::BoundedWriter writer(limits, &body);
  writer.raw("{");
  if (wrap) writer.raw("\"generateContentRequest\":{\"model\":").quoted("models/" + model);
  bool comma = wrap;
  bool has_contents = false;
  for (auto member : root.members()) {
    if (!fact->keep.empty() && std::find(fact->keep.begin(), fact->keep.end(), member.key) == fact->keep.end()) continue;
    if (google && member.key == "model") continue;
    const bool contents = member.key == descriptor.request_messages_member();
    if (contents_only && !contents) continue;
    if (contents) has_contents = true;
    if (comma) writer.raw(",");
    writer.quoted(member.key).raw(":").value(member.value, wrap ? 2 : 1);
    comma = true;
  }
  if (google && !has_contents) return reason::error(ErrorKind::InvalidRequest, reason::tokens_request::body_invalid);
  writer.raw(wrap ? "}}" : "}");
  if (!writer.ok()) return reason::error(ErrorKind::ResourceLimit, reason::tokens_request::size_limit);
  // A model takes the place of {model} in the path, at any shape, through the check every path shares
  // (descriptor::model_path).
  auto resolved = descriptor::model_path(*path, model);
  if (resolved.empty()) return reason::error(ErrorKind::InvalidRequest, reason::tokens_request::model_path);
  Encoded encoded{std::move(resolved), std::move(body), std::move(model), fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  // A beta the request needs (an Anthropic MCP server) is needed to count it too.
  for (auto& [name, value] : family_headers)
    if (lower(name) == "anthropic-beta") encoded.headers.emplace_back(std::move(name), std::move(value));
  return encoded;
}
}  // namespace

std::string_view operation(const Count&) noexcept { return "count"; }
std::string_view operation(const GooglePrompt&) noexcept { return "count"; }
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Count& count) {
  return encode_count(descriptor, count, false);
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, GooglePrompt prompt) {
  auto request = gemini::Request::simple(std::move(prompt.model), std::move(prompt.contents));
  request.history_mode = prompt.history_mode;
  return encode_count(descriptor, Count{std::move(request)}, true);
}
}  // namespace sp::tokens
