#include "codecs/videos.h"
#include "codecs/reason.h"
#include "codecs/media_input.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "descriptor/value_schema.h"
#include "json/json.h"
#include <algorithm>
#include <cctype>
#include <limits>

namespace sp::videos {
namespace {
Error bad(const reason::Reason& message) { return reason::error(ErrorKind::InvalidRequest, message); }
bool token(std::string_view value) {
  return !value.empty() && value.size() <= 64 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ':' || c == '.' || c == '_' || c == '-';
  });
}
bool video_id_valid(std::string_view value) {
  return !value.empty() && value.size() <= 128 && value != "." && value != ".." &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == ':' || c == '.' || c == '_' || c == '-';
         });
}
bool bounded_field(std::string& body, std::size_t& meta_bytes, std::size_t limit,
                   std::string_view boundary, std::string_view name, std::string_view value) {
  if (name.find_first_of("\"\r\n") != std::string_view::npos) return false;
  constexpr std::string_view k_prefix = "--";
  constexpr std::string_view k_hdr = "\r\nContent-Disposition: form-data; name=\"";
  constexpr std::string_view k_sep = "\"\r\n\r\n";
  constexpr std::string_view k_end = "\r\n";
  constexpr std::size_t fixed = k_prefix.size() + k_hdr.size() + k_sep.size() + k_end.size();
  if (boundary.size() > limit || name.size() > limit || value.size() > limit || fixed > limit) return false;
  const std::size_t needed = boundary.size() + name.size() + value.size() + fixed;
  if (needed > limit - meta_bytes) return false;
  meta_bytes += needed;
  body.append(k_prefix).append(boundary).append(k_hdr).append(name).append(k_sep).append(value).append(k_end);
  return true;
}
bool valid_openai_model(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 0x21 && c < 0x7f; });
}
std::string mime_essence(std::string_view mime) {
  mime = mime.substr(0, mime.find(';'));
  while (!mime.empty() && (mime.back() == ' ' || mime.back() == '\t')) mime.remove_suffix(1);
  std::string out(mime);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}
std::string_view image_ext(std::string_view essence) {
  if (essence == "image/png") return "png";
  if (essence == "image/jpeg" || essence == "image/jpg") return "jpg";
  if (essence == "image/webp") return "webp";
  if (essence == "image/gif") return "gif";
  return "bin";
}
std::string percent_encode(std::string_view value) {
  static constexpr char hex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size());
  for (unsigned char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 15]);
    }
  }
  return out;
}
std::variant<std::pair<const descriptor::EndpointFact*, std::string>, Error> route_path(
    const descriptor::ValidatedDescriptor& descriptor, std::string_view op) {
  const auto* fact = descriptor.policy()->endpoint("videos", descriptor.base_url());
  if (!fact) return reason::error(ErrorKind::Unsupported, reason::videos_request::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return reason::error(ErrorKind::Unsupported, reason::videos_request::path_missing);
  return std::pair{fact, std::string(*path)};
}
bool replace_id(std::string& path, std::string_view id) {
  const auto at = path.find("{id}");
  if (at == std::string::npos) return false;
  path.replace(at, 4, id);
  return true;
}
}  // namespace

std::string_view operation(const Request&) noexcept { return "submit"; }
std::string_view operation(const List&) noexcept { return "list"; }
std::string_view operation(const Delete&) noexcept { return "delete"; }
std::string_view operation(const Remix&) noexcept { return "remix"; }
EndpointFacts endpoint_facts(const descriptor::ValidatedDescriptor& descriptor, const Request& request) {
  auto facts = endpoints::call_facts(descriptor, "videos", operation(request), request.model);
  facts.dimensions = endpoints::dimensions(operation(request), {{"aspect_ratio", request.aspect_ratio}, {"audio", endpoints::boolean(request.audio)},
                                                                {"resolution", request.resolution}, {"size", request.size}},
                                           request.extensions);
  facts.quantities.push_back(endpoints::requested("item:second", request.duration));
  facts.quantities.push_back(endpoints::requested("item:input_image", request.references.size(), true));
  facts.quantities.push_back(endpoints::input_limited("input"));
  if (!request.references.empty()) facts.quantities.push_back(endpoints::input_limited("input_image"));
  facts.quantities.push_back(endpoints::output_limited());
  return facts;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Request& request) {
  auto found = route_path(descriptor, operation(request));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<0>(found);
  if (request.model.empty() || request.prompt.empty() ||
      !media_input::valid_utf8(request.model) || !media_input::valid_utf8(request.prompt))
    return bad(reason::videos_request::model_and_prompt_required);
  const bool openai = fact->shape == "openai";
  if (openai && !valid_openai_model(request.model))
    return bad(reason::videos_request::model_and_prompt_required);
  if (openai && (request.aspect_ratio || request.resolution || request.audio))
    return reason::error(ErrorKind::Unsupported, reason::videos_request::field_unsupported);
  for (const auto* value : {&request.aspect_ratio, &request.resolution, &request.size})
    if (*value && !token(**value)) return bad(reason::videos_request::shape_invalid);
  if (request.duration && !*request.duration) return bad(reason::videos_request::duration_invalid);
  if (openai && request.references.size() > 1) return bad(reason::videos_request::references_limit);
  for (const auto& media : request.references) {
    if (media.kind != MediaKind::Image || media.source == MediaSource::File || (openai && media.source != MediaSource::Inline))
      return reason::error(ErrorKind::Unsupported, reason::videos_request::reference_unsupported);
    if (auto error = media_input::admit(descriptor, media)) return *error;
  }
  if (request.extensions) {
    if (!fact->options) return reason::error(ErrorKind::Unsupported, reason::videos_request::options_not_admitted);
    if (!request.extensions->root().is_object() || descriptor::check_value(*fact->options, request.extensions->root()))
      return bad(reason::videos_request::options_invalid);
  }
  const auto& resources = descriptor.policy()->resources();
  if (openai) {
    unsigned char random[12];
    if (!crypto::random_bytes(random, sizeof random))
      return reason::error(ErrorKind::ResourceLimit, reason::videos_request::boundary_unavailable);
    std::string boundary = "sp-boundary-";
    for (const auto byte : random) {
      boundary += "0123456789abcdef"[byte >> 4];
      boundary += "0123456789abcdef"[byte & 15];
    }
    const std::size_t limit = resources.request_bytes;
    std::size_t meta_bytes = 2 + boundary.size() + 4;  // closing "--<boundary>--\r\n"
    if (meta_bytes > limit)
      return reason::error(ErrorKind::ResourceLimit, reason::videos_request::json_limit);
    std::string body;
    const auto fail_limit = [] { return reason::error(ErrorKind::ResourceLimit, reason::videos_request::json_limit); };
    if (!bounded_field(body, meta_bytes, limit, boundary, "model", request.model) ||
        !bounded_field(body, meta_bytes, limit, boundary, "prompt", request.prompt))
      return fail_limit();
    if (request.duration && !bounded_field(body, meta_bytes, limit, boundary, "seconds", std::to_string(*request.duration)))
      return fail_limit();
    if (request.size && !bounded_field(body, meta_bytes, limit, boundary, "size", *request.size))
      return fail_limit();
    if (request.extensions) {
      for (auto member : request.extensions->root().members()) {
        const auto text = [](json::Value value) { return value.is_string() ? std::string(value.as_string()) : value.dump(); };
        if (member.value.is_array()) {
          const std::string field_name = std::string(member.key) + "[]";
          for (auto item : member.value.elements()) {
            if (!bounded_field(body, meta_bytes, limit, boundary, field_name, text(item))) return fail_limit();
          }
        } else {
          if (!bounded_field(body, meta_bytes, limit, boundary, member.key, text(member.value))) return fail_limit();
        }
      }
    }
    if (!request.references.empty()) {
      const auto& media = request.references.front();
      const std::string image_essence = mime_essence(media.mime);
      const std::string_view ext = image_ext(image_essence);
      constexpr std::string_view k_prefix = "--";
      constexpr std::string_view k_disp = "\r\nContent-Disposition: form-data; name=\"input_reference\"; filename=\"reference.";
      constexpr std::string_view k_ctype = "\"\r\nContent-Type: ";
      constexpr std::string_view k_sep = "\r\n\r\n";
      constexpr std::string_view k_end = "\r\n";
      const std::size_t file_overhead =
          k_prefix.size() + boundary.size() + k_disp.size() + ext.size() + k_ctype.size() + image_essence.size() +
          k_sep.size() + k_end.size();
      if (file_overhead > limit - meta_bytes) return fail_limit();
      meta_bytes += file_overhead;
      std::string image_bytes;
      if (!media.data || !base64_decode(*media.data, image_bytes))
        return bad(reason::videos_request::reference_not_base64);
      body.append(k_prefix).append(boundary).append(k_disp).append(ext)
          .append(k_ctype).append(image_essence).append(k_sep).append(image_bytes).append(k_end);
    }
    body.append("--").append(boundary).append("--\r\n");
    Encoded encoded{std::move(path), std::move(body), request.model, fact->charge_on_accept, fact->auth};
    endpoints::add_fact_headers(encoded, *fact);
    encoded.content_type = "multipart/form-data; boundary=" + boundary;
    return encoded;
  }
  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{\"model\":").quoted(request.model).raw(",\"prompt\":").quoted(request.prompt);
  if (request.duration) out.raw(",\"duration\":").raw(std::to_string(*request.duration));
  const std::pair<const char*, const std::optional<std::string>*> named[]{{"aspect_ratio", &request.aspect_ratio}, {"resolution", &request.resolution}, {"size", &request.size}};
  for (const auto& [key, value] : named) if (*value) out.raw(",").quoted(key).raw(":").quoted(**value);
  if (request.audio) out.raw(",\"generate_audio\":").raw(*request.audio ? "true" : "false");
  if (!request.references.empty()) {
    out.raw(",\"input_references\":[");
    for (std::size_t i = 0; i < request.references.size(); ++i) {
      const auto& media = request.references[i];
      out.raw(i ? ",{\"type\":\"image_url\",\"image_url\":{\"url\":" : "{\"type\":\"image_url\",\"image_url\":{\"url\":");
      if (media.source == MediaSource::Inline) media_input::data_uri(out, media);
      else out.quoted(media.reference);
      out.raw("}}");
    }
    out.raw("]");
  }
  if (request.extensions) for (auto member : request.extensions->root().members()) out.raw(",").quoted(member.key).raw(":").value(member.value, 1);
  out.raw("}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::videos_request::json_limit);
  Encoded encoded{std::move(path), std::move(body), request.model, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const List& list) {
  auto found = route_path(descriptor, operation(list));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<0>(found);
  if (list.limit && *list.limit == 0) return bad(reason::videos_request::limit_invalid);
  if (list.after && (list.after->empty() || list.after->size() > 256 || !media_input::valid_utf8(*list.after)))
    return bad(reason::videos_request::cursor_invalid);
  if (list.order && *list.order != "asc" && *list.order != "desc") return bad(reason::videos_request::order_invalid);
  std::string query;
  const auto add = [&](std::string_view key, std::string_view val) {
    query += query.empty() ? '?' : '&';
    query.append(key).push_back('=');
    query.append(val);
  };
  if (list.limit) add("limit", std::to_string(*list.limit));
  if (list.after) add("after", percent_encode(*list.after));
  if (list.order) add("order", *list.order);
  Encoded encoded{path + query, {}, {}, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = "GET";
  encoded.content_type.clear();
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& call) {
  auto found = route_path(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<0>(found);
  if (!video_id_valid(call.id)) return bad(reason::videos_request::id_invalid);
  if (!replace_id(path, call.id)) return reason::error(ErrorKind::Unsupported, reason::videos_request::path_missing);
  Encoded encoded{std::move(path), {}, call.id, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = "DELETE";
  encoded.content_type.clear();
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Remix& call) {
  auto found = route_path(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<0>(found);
  if (!video_id_valid(call.id)) return bad(reason::videos_request::id_invalid);
  if (call.prompt.empty() || !media_input::valid_utf8(call.prompt)) return bad(reason::videos_request::prompt_required);
  if (!replace_id(path, call.id)) return reason::error(ErrorKind::Unsupported, reason::videos_request::path_missing);
  const auto& resources = descriptor.policy()->resources();
  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{\"prompt\":").quoted(call.prompt).raw("}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::videos_request::json_limit);
  Encoded encoded{std::move(path), std::move(body), {}, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}
}  // namespace sp::videos
