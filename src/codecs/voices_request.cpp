#include "codecs/voices.h"
#include "codecs/media_input.h"
#include "codecs/reason.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <string>
#include <string_view>

namespace sp::voices {
namespace {
namespace why = reason::voices_request;
constexpr std::size_t max_name_bytes = 256;
constexpr std::size_t max_language_bytes = 64;
constexpr std::size_t max_script_hint_codepoints = 2000;
constexpr std::size_t max_cursor_bytes = 4096;

Error bad(const reason::Reason& r) { return reason::error(ErrorKind::InvalidRequest, r); }
Error unsupported(const reason::Reason& r) { return reason::error(ErrorKind::Unsupported, r); }
Error limit_err(const reason::Reason& r) { return reason::error(ErrorKind::ResourceLimit, r); }

bool token(std::string_view value, std::size_t limit = 128) {
  return !value.empty() && value.size() <= limit && value != "." && value != ".." &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}
bool no_control(std::string_view s) {
  return std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}
bool valid_name(std::string_view value) {
  return !value.empty() && value.size() <= max_name_bytes && media_input::valid_utf8(value) && no_control(value);
}
bool valid_language(std::string_view value) {
  if (value.empty() || value.size() > max_language_bytes || value.front() == '-' || value.back() == '-') return false;
  std::size_t pos = 0;
  std::size_t index = 0;
  std::size_t last_len = 0;
  while (pos <= value.size()) {
    const auto dash = value.find('-', pos);
    const auto sub = value.substr(pos, dash == std::string_view::npos ? value.size() - pos : dash - pos);
    if (sub.empty()) return false;
    if (index == 0) {
      if (sub.size() < 2 || sub.size() > 8) return false;
      if (!std::all_of(sub.begin(), sub.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
          }))
        return false;
    } else {
      if (sub.size() > 8) return false;
      if (!std::all_of(sub.begin(), sub.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
          }))
        return false;
    }
    last_len = sub.size();
    ++index;
    if (dash == std::string_view::npos) break;
    pos = dash + 1;
  }
  return last_len >= 2;
}
std::size_t utf8_codepoints(std::string_view valid_utf8) {
  return static_cast<std::size_t>(std::count_if(valid_utf8.begin(), valid_utf8.end(), [](char c) {
    return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  }));
}
bool audio_mime(std::string_view value) {
  if (value.size() > 127 || !value.starts_with("audio/")) return false;
  const auto subtype = value.substr(6);
  if (subtype.empty() || subtype.find('/') != std::string_view::npos) return false;
  return std::all_of(subtype.begin(), subtype.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$&^_.+-").find(c) != std::string_view::npos;
  });
}
bool upload_filename(std::string_view value) {
  return !value.empty() && value.size() <= 255 && value != "." && value != ".." &&
         media_input::valid_utf8(value) && no_control(value) &&
         value.find_first_of("\"/\\") == std::string_view::npos;
}
bool sha256_hex(std::string_view value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}
bool has_file_metadata(const Source& source) {
  return !source.file.path.empty() || source.file.size != 0 || source.file.offset != 0 || !source.file.sha256.empty();
}
std::optional<Error> validate_source(const Source& source, std::string_view filename, std::string_view mime) {
  const bool in_mem = source.bytes != nullptr;
  const bool from_file = !source.file.path.empty();
  if (in_mem == from_file) return bad(why::source_invalid);
  if (in_mem && has_file_metadata(source)) return bad(why::source_invalid);
  if (in_mem ? source.bytes->empty() : !source.file.size) return bad(why::source_invalid);
  if (from_file && !source.file.sha256.empty() && !sha256_hex(source.file.sha256)) return bad(why::source_invalid);
  if (!upload_filename(filename)) return bad(why::filename_invalid);
  if (!audio_mime(mime)) return bad(why::mime_invalid);
  return std::nullopt;
}
std::string query_value(std::string_view value) {
  std::string out;
  for (const unsigned char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '.' || c == '_' || c == '~')
      out += static_cast<char>(c);
    else {
      out += '%';
      out += "0123456789ABCDEF"[c >> 4];
      out += "0123456789ABCDEF"[c & 15];
    }
  }
  return out;
}
std::variant<std::string, Error> make_boundary() {
  unsigned char random[12];
  if (!crypto::random_bytes(random, sizeof random)) return limit_err(why::boundary_unavailable);
  std::string text = "sp-boundary-";
  for (const auto byte : random) {
    text += "0123456789abcdef"[byte >> 4];
    text += "0123456789abcdef"[byte & 15];
  }
  return text;
}
struct Call {
  const descriptor::EndpointFact* fact;
  Encoded encoded;
};
std::variant<Call, Error> make_call(const descriptor::ValidatedDescriptor& descriptor, std::string_view op,
                                    std::string_view method, std::string_view id, std::string subject) {
  const auto* fact = descriptor.policy()->endpoint("voices", descriptor.base_url());
  if (!fact) return unsupported(why::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return unsupported(why::path_missing);
  std::string resolved(*path);
  constexpr std::string_view placeholder = "{id}";
  for (auto at = resolved.find(placeholder); at != std::string::npos;
       at = resolved.find(placeholder, at + id.size()))
    resolved.replace(at, placeholder.size(), id);
  Encoded encoded{std::move(resolved), {}, std::move(subject), false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = std::string(method);
  if (method != "POST") encoded.content_type.clear();
  return Call{fact, std::move(encoded)};
}
std::optional<Error> append_page_query(std::string& path, std::optional<std::uint32_t> limit, std::string_view after) {
  if (limit && !*limit) return bad(why::limit_invalid);
  if (after.size() > max_cursor_bytes || !media_input::valid_utf8(after) || !no_control(after))
    return bad(why::cursor_invalid);
  bool has_query = false;
  const auto add = [&](std::string_view k, std::string_view v) {
    path.append(has_query ? "&" : "?").append(k).append("=").append(query_value(v));
    has_query = true;
  };
  if (limit) add("limit", std::to_string(*limit));
  if (!after.empty()) add("after", after);
  return std::nullopt;
}
std::optional<Error> append_bounded(std::string& out, std::size_t limit, std::string_view chunk) {
  if (chunk.size() > limit - std::min(limit, out.size())) return limit_err(why::size_limit);
  out.append(chunk);
  return std::nullopt;
}
std::optional<Error> append_text_field(std::string& out, std::size_t limit, std::string_view boundary,
                                       std::string_view field_name, std::string_view value) {
  constexpr std::string_view p1 = "--";
  constexpr std::string_view p2 = "\r\nContent-Disposition: form-data; name=\"";
  constexpr std::string_view p3 = "\"\r\n\r\n";
  constexpr std::string_view p4 = "\r\n";
  const std::size_t parts[] = {p1.size(), boundary.size(), p2.size(), field_name.size(), p3.size(), value.size(), p4.size()};
  std::size_t remaining = limit - std::min(limit, out.size());
  for (std::size_t sz : parts) {
    if (sz > remaining) return limit_err(why::size_limit);
    remaining -= sz;
  }
  out.append(p1).append(boundary).append(p2).append(field_name).append(p3).append(value).append(p4);
  return std::nullopt;
}
std::optional<Error> append_file_part(Encoded& encoded, std::size_t limit, std::string_view boundary,
                                      std::string_view field_name, std::string_view filename, std::string_view mime,
                                      const Source& source) {
  constexpr std::string_view p1 = "--";
  constexpr std::string_view p2 = "\r\nContent-Disposition: form-data; name=\"";
  constexpr std::string_view p3 = "\"; filename=\"";
  constexpr std::string_view p4 = "\"\r\nContent-Type: ";
  constexpr std::string_view p5 = "\r\n\r\n";
  constexpr std::string_view s1 = "\r\n--";
  constexpr std::string_view s2 = "--\r\n";
  const std::size_t header_parts[] = {p1.size(), boundary.size(), p2.size(), field_name.size(), p3.size(),
                                      filename.size(), p4.size(), mime.size(), p5.size()};
  const std::size_t suffix_parts[] = {s1.size(), boundary.size(), s2.size()};
  std::size_t remaining = limit - std::min(limit, encoded.body.size());
  for (std::size_t sz : header_parts) {
    if (sz > remaining) return limit_err(why::size_limit);
    remaining -= sz;
  }
  for (std::size_t sz : suffix_parts) {
    if (sz > remaining) return limit_err(why::size_limit);
    remaining -= sz;
  }
  std::string suffix;
  suffix.reserve(s1.size() + boundary.size() + s2.size());
  suffix.append(s1).append(boundary).append(s2);
  if (!source.file.path.empty()) {
    encoded.body.append(p1).append(boundary).append(p2).append(field_name).append(p3)
        .append(filename).append(p4).append(mime).append(p5);
    encoded.file = source.file;
    encoded.body_suffix = std::move(suffix);
    return std::nullopt;
  }
  if (source.bytes->size() > remaining) return limit_err(why::size_limit);
  encoded.body.append(p1).append(boundary).append(p2).append(field_name).append(p3)
      .append(filename).append(p4).append(mime).append(p5);
  if (auto err = append_bounded(encoded.body, limit, *source.bytes)) return err;
  return append_bounded(encoded.body, limit, suffix);
}
std::optional<Error> serialize_body(const descriptor::ValidatedDescriptor& descriptor, Encoded& encoded,
                                    const auto& write_fn) {
  const auto& res = descriptor.policy()->resources();
  const json::Limits lim{res.request_bytes, res.json_depth};
  json::BoundedWriter measure(lim);
  write_fn(measure);
  if (!measure.ok()) return limit_err(why::size_limit);
  encoded.body.reserve(measure.size());
  json::BoundedWriter writer(lim, &encoded.body);
  write_fn(writer);
  if (!writer.ok()) return limit_err(why::size_limit);
  return std::nullopt;
}
}  // namespace

std::string_view operation(const Create&) noexcept { return "create"; }
std::string_view operation(const Get&) noexcept { return "get"; }
std::string_view operation(const List&) noexcept { return "list"; }
std::string_view operation(const Delete&) noexcept { return "delete"; }
std::string_view operation(const CreateConsent&) noexcept { return "consent_create"; }
std::string_view operation(const GetConsent&) noexcept { return "consent_get"; }
std::string_view operation(const ListConsents&) noexcept { return "consent_list"; }
std::string_view operation(const UpdateConsent&) noexcept { return "consent_update"; }
std::string_view operation(const DeleteConsent&) noexcept { return "consent_delete"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& req) {
  if (!valid_name(req.name)) return bad(why::name_invalid);
  const auto& res = descriptor.policy()->resources();
  if (req.mode == Mode::Prompt) {
    if (!req.consent_id.empty() || req.audio_sample.bytes != nullptr || has_file_metadata(req.audio_sample) ||
        !req.filename.empty() || (!req.mime.empty() && req.mime != "audio/mpeg"))
      return bad(why::mode_fields_mismatch);
    if (req.prompt.empty() || !media_input::valid_utf8(req.prompt) ||
        req.prompt.find('\0') != std::string::npos)
      return bad(why::prompt_invalid);
    if (req.model && !token(*req.model, 128)) return bad(why::model_invalid);
    if (req.script_hint) {
      if (req.script_hint->empty() || !media_input::valid_utf8(*req.script_hint) ||
          req.script_hint->find('\0') != std::string::npos ||
          utf8_codepoints(*req.script_hint) > max_script_hint_codepoints)
        return bad(why::script_hint_invalid);
    }
    auto made = make_call(descriptor, operation(req), "POST", {}, {});
    if (auto* err = std::get_if<Error>(&made)) return *err;
    auto& encoded = std::get<Call>(made).encoded;
    const auto write_fn = [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"prompt\",\"name\":").quoted(req.name).raw(",\"prompt\":").quoted(req.prompt);
      if (req.model) w.raw(",\"model\":").quoted(*req.model);
      if (req.script_hint) w.raw(",\"script_hint\":").quoted(*req.script_hint);
      w.raw("}");
    };
    if (auto err = serialize_body(descriptor, encoded, write_fn)) return *err;
    return encoded;
  }
  if (req.mode != Mode::AudioSample) return bad(why::mode_fields_mismatch);
  if (!req.prompt.empty() || req.model.has_value() || req.script_hint.has_value())
    return bad(why::mode_fields_mismatch);
  if (!token(req.consent_id)) return bad(why::consent_id_invalid);
  if (auto err = validate_source(req.audio_sample, req.filename, req.mime)) return *err;
  auto made = make_call(descriptor, operation(req), "POST", {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  auto mark = make_boundary();
  if (auto* err = std::get_if<Error>(&mark)) return *err;
  const auto& b = std::get<std::string>(mark);
  const std::size_t lim = res.request_bytes;
  if (auto err = append_text_field(encoded.body, lim, b, "type", "audio_sample")) return *err;
  if (auto err = append_text_field(encoded.body, lim, b, "name", req.name)) return *err;
  if (auto err = append_text_field(encoded.body, lim, b, "consent", req.consent_id)) return *err;
  if (auto err = append_file_part(encoded, lim, b, "audio_sample", req.filename, req.mime, req.audio_sample))
    return *err;
  encoded.content_type = "multipart/form-data; boundary=" + b;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Get& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const List& req) {
  auto made = make_call(descriptor, operation(req), "GET", {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  if (auto err = append_page_query(encoded.path, req.limit, req.after)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const CreateConsent& req) {
  if (!valid_name(req.name)) return bad(why::name_invalid);
  if (!valid_language(req.language)) return bad(why::language_invalid);
  if (auto err = validate_source(req.recording, req.filename, req.mime)) return *err;
  auto made = make_call(descriptor, operation(req), "POST", {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  auto mark = make_boundary();
  if (auto* err = std::get_if<Error>(&mark)) return *err;
  const auto& b = std::get<std::string>(mark);
  const std::size_t lim = descriptor.policy()->resources().request_bytes;
  if (auto err = append_text_field(encoded.body, lim, b, "name", req.name)) return *err;
  if (auto err = append_text_field(encoded.body, lim, b, "language", req.language)) return *err;
  if (auto err = append_file_part(encoded, lim, b, "recording", req.filename, req.mime, req.recording)) return *err;
  encoded.content_type = "multipart/form-data; boundary=" + b;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const GetConsent& req) {
  if (!token(req.id)) return bad(why::consent_id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const ListConsents& req) {
  auto made = make_call(descriptor, operation(req), "GET", {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  if (auto err = append_page_query(encoded.path, req.limit, req.after)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const UpdateConsent& req) {
  if (!token(req.id)) return bad(why::consent_id_invalid);
  if (!valid_name(req.name)) return bad(why::name_invalid);
  auto made = make_call(descriptor, operation(req), "POST", req.id, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const auto write_fn = [&](json::BoundedWriter& w) {
    w.raw("{\"name\":").quoted(req.name).raw("}");
  };
  if (auto err = serialize_body(descriptor, encoded, write_fn)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DeleteConsent& req) {
  if (!token(req.id)) return bad(why::consent_id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
}  // namespace sp::voices
