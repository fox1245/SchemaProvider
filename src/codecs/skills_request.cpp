#include "codecs/skills.h"
#include "codecs/reason.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <string>
#include <string_view>

namespace sp::skills {
namespace {
namespace why = reason::skills_request;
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
bool mime_type(std::string_view value) {
  const auto slash = value.find('/');
  const auto allowed = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$&^_.+-").find(c) != std::string_view::npos;
  };
  return value.size() <= 127 && slash != std::string_view::npos && slash && slash + 1 < value.size() &&
         value.find('/', slash + 1) == std::string_view::npos &&
         std::all_of(value.begin(), value.end(), [&](char c) { return c == '/' || allowed(c); });
}
bool valid_utf8(std::string_view s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) { ++i; continue; }
    if (c >= 0xC2 && c <= 0xDF) {
      if (i + 1 >= s.size() || (static_cast<unsigned char>(s[i + 1]) & 0xC0) != 0x80) return false;
      i += 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      if (i + 2 >= s.size()) return false;
      const auto c1 = static_cast<unsigned char>(s[i + 1]);
      const auto c2 = static_cast<unsigned char>(s[i + 2]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
      if (c == 0xE0 && c1 < 0xA0) return false;
      if (c == 0xED && c1 >= 0xA0) return false;
      i += 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      if (i + 3 >= s.size()) return false;
      const auto c1 = static_cast<unsigned char>(s[i + 1]);
      const auto c2 = static_cast<unsigned char>(s[i + 2]);
      const auto c3 = static_cast<unsigned char>(s[i + 3]);
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      if (c == 0xF0 && c1 < 0x90) return false;
      if (c == 0xF4 && c1 >= 0x90) return false;
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}
bool upload_filename(std::string_view name) {
  if (name.empty() || name.size() > 255 || !valid_utf8(name)) return false;
  if (std::any_of(name.begin(), name.end(), [](unsigned char c) {
        return c < 0x20 || c == 0x7f || c == '"' || c == '\\';
      }))
    return false;
  if (name.front() == '/' || name.back() == '/') return false;
  for (std::size_t at = 0; at <= name.size();) {
    const auto end = std::min(name.find('/', at), name.size());
    const auto seg = name.substr(at, end - at);
    if (seg.empty() || seg == "." || seg == "..") return false;
    at = end + 1;
  }
  return true;
}
bool sha256_hex(std::string_view value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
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
                                    std::string_view method, std::string_view id, std::string_view version,
                                    std::string subject) {
  const auto* fact = descriptor.policy()->endpoint("skills", descriptor.base_url());
  if (!fact) return unsupported(why::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return unsupported(why::path_missing);
  std::string resolved(*path);
  for (const auto& [placeholder, value] :
       {std::pair{std::string_view("{id}"), id}, std::pair{std::string_view("{version}"), version}}) {
    for (auto at = resolved.find(placeholder); at != std::string::npos;
         at = resolved.find(placeholder, at + value.size()))
      resolved.replace(at, placeholder.size(), value);
  }
  Encoded encoded{std::move(resolved), {}, std::move(subject), false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = std::string(method);
  if (method != "POST") encoded.content_type.clear();
  return Call{fact, std::move(encoded)};
}
std::optional<Error> append_page_query(std::string& path, std::optional<std::uint32_t> limit,
                                       std::string_view after, std::string_view order) {
  if (limit && !*limit) return bad(why::limit_invalid);
  if (after.size() > 4096 || !valid_utf8(after) ||
      std::any_of(after.begin(), after.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
    return bad(why::cursor_invalid);
  if (!order.empty() && order != "asc" && order != "desc") return bad(why::order_invalid);
  std::string query;
  const auto add = [&](std::string_view k, std::string_view v) {
    query.append(query.empty() ? "?" : "&").append(k).append("=").append(query_value(v));
  };
  if (limit) add("limit", std::to_string(*limit));
  if (!after.empty()) add("after", after);
  if (!order.empty()) add("order", order);
  path += query;
  return std::nullopt;
}
std::string version_subject(std::string_view id, std::string_view version) {
  std::string out;
  json::BoundedWriter w({4096, 4}, &out);
  w.raw("{\"id\":").quoted(id).raw(",\"version\":").quoted(version).raw("}");
  return w.ok() ? out : std::string{};
}
std::variant<Encoded, Error> encode_upload(const descriptor::ValidatedDescriptor& descriptor, std::string_view op,
                                           std::string_view id, const std::vector<UploadFile>& files,
                                           std::optional<bool> set_default) {
  const auto& resources = descriptor.policy()->resources();
  if (files.empty()) return bad(why::files_required);
  if (files.size() > resources.request_parts) return limit_err(why::files_limit);
  const bool multi = files.size() > 1 || files[0].filename.find('/') != std::string::npos;
  const std::string_view field = multi ? "files[]" : "files";
  for (const auto& f : files) {
    if (!upload_filename(f.filename)) return bad(why::filename_invalid);
    if (!mime_type(f.mime)) return bad(why::mime_invalid);
    const bool in_mem = f.bytes != nullptr, from_file = !f.file.path.empty();
    if (in_mem == from_file) return bad(why::source_invalid);
    if (in_mem ? f.bytes->empty() : !f.file.size) return bad(why::source_invalid);
    if (from_file && !f.file.sha256.empty() && !sha256_hex(f.file.sha256)) return bad(why::source_invalid);
    if (multi && from_file) return bad(why::source_invalid);
  }
  auto made = make_call(descriptor, op, "POST", id, {}, std::string(id));
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  auto mark = make_boundary();
  if (auto* err = std::get_if<Error>(&mark)) return *err;
  const auto& b = std::get<std::string>(mark);
  const std::size_t limit = resources.request_bytes;
  auto append_bounded = [&](std::string_view chunk) -> std::optional<Error> {
    if (chunk.size() > limit - std::min(limit, encoded.body.size())) return limit_err(why::size_limit);
    encoded.body.append(chunk);
    return std::nullopt;
  };
  encoded.content_type = "multipart/form-data; boundary=" + b;
  if (set_default) {
    std::string part = "--" + b + "\r\nContent-Disposition: form-data; name=\"default\"\r\n\r\n" +
                       (*set_default ? "true" : "false") + "\r\n";
    if (auto err = append_bounded(part)) return *err;
  }
  const std::string suffix = "\r\n--" + b + "--\r\n";
  if (files.size() == 1 && !files[0].file.path.empty()) {
    const auto& f = files[0];
    std::string header = "--" + b + "\r\nContent-Disposition: form-data; name=\"" + std::string(field) +
                         "\"; filename=\"" + f.filename + "\"\r\nContent-Type: " + f.mime + "\r\n\r\n";
    if (header.size() > limit - std::min(limit, encoded.body.size()) ||
        suffix.size() > limit - std::min(limit, encoded.body.size() + header.size()))
      return limit_err(why::size_limit);
    encoded.body.append(header);
    encoded.file = f.file;
    encoded.body_suffix = suffix;
    return encoded;
  }
  for (std::size_t i = 0; i < files.size(); ++i) {
    const auto& f = files[i];
    std::string header = (i ? "\r\n--" : "--") + b + "\r\nContent-Disposition: form-data; name=\"" +
                         std::string(field) + "\"; filename=\"" + f.filename +
                         "\"\r\nContent-Type: " + f.mime + "\r\n\r\n";
    if (auto err = append_bounded(header)) return *err;
    if (auto err = append_bounded(*f.bytes)) return *err;
  }
  if (auto err = append_bounded(suffix)) return *err;
  return encoded;
}
}  // namespace

std::string_view operation(const Create&) noexcept { return "create"; }
std::string_view operation(const Get&) noexcept { return "get"; }
std::string_view operation(const List&) noexcept { return "list"; }
std::string_view operation(const Update&) noexcept { return "update"; }
std::string_view operation(const Delete&) noexcept { return "delete"; }
std::string_view operation(const DownloadContent&) noexcept { return "content"; }
std::string_view operation(const CreateVersion&) noexcept { return "version_create"; }
std::string_view operation(const GetVersion&) noexcept { return "version_get"; }
std::string_view operation(const ListVersions&) noexcept { return "version_list"; }
std::string_view operation(const DeleteVersion&) noexcept { return "version_delete"; }
std::string_view operation(const DownloadVersionContent&) noexcept { return "version_content"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& req) {
  return encode_upload(descriptor, operation(req), {}, req.files, std::nullopt);
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Get& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const List& req) {
  auto made = make_call(descriptor, operation(req), "GET", {}, {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  if (auto err = append_page_query(encoded.path, req.limit, req.after, req.order)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Update& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!token(req.default_version, 64)) return bad(why::version_invalid);
  auto made = make_call(descriptor, operation(req), "POST", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const auto& res = descriptor.policy()->resources();
  json::BoundedWriter w({res.request_bytes, res.json_depth}, &encoded.body);
  w.raw("{\"default_version\":").quoted(req.default_version).raw("}");
  if (!w.ok()) return limit_err(why::size_limit);
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DownloadContent& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!req.max_bytes) return bad(why::download_limit_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  encoded.accept = "*/*";
  encoded.sink = req.path;
  encoded.sink_limit = req.max_bytes;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const CreateVersion& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  return encode_upload(descriptor, operation(req), req.id, req.files, req.set_default);
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const GetVersion& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!token(req.version, 64)) return bad(why::version_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, req.version, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const ListVersions& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  if (auto err = append_page_query(encoded.path, req.limit, req.after, req.order)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DeleteVersion& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!token(req.version, 64)) return bad(why::version_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, req.version, version_subject(req.id, req.version));
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DownloadVersionContent& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!token(req.version, 64)) return bad(why::version_invalid);
  if (!req.max_bytes) return bad(why::download_limit_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, req.version, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  encoded.accept = "*/*";
  encoded.sink = req.path;
  encoded.sink_limit = req.max_bytes;
  return encoded;
}
}  // namespace sp::skills
