#include "codecs/containers.h"
#include "codecs/reason.h"
#include "codecs/request_checks.h"
#include "core/media.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <set>
#include <string>
#include <string_view>

namespace sp::containers {
namespace {
namespace why = reason::containers_request;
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
bool lower_token(std::string_view value, std::size_t limit = 32) {
  return !value.empty() && value.size() <= limit &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
         });
}
bool positive_digits(std::string_view value) {
  if (value.empty() || value.size() > 16 || value[0] == '0') return false;
  return std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
}
bool header_name(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
         });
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
bool bounded_utf8(std::string_view text, std::size_t max, bool empty = false) {
  return request_controls::bounded_text(text, max, empty) && valid_utf8(text);
}
bool single_line(std::string_view value, std::size_t limit) {
  return !value.empty() && value.size() <= limit && valid_utf8(value) &&
         std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; });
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
bool upload_filename(std::string_view value) {
  return !value.empty() && value.size() <= 255 && value != "." && value != ".." && valid_utf8(value) &&
         std::none_of(value.begin(), value.end(), [](unsigned char c) {
           return c < 0x20 || c == 0x7f || c == '"' || c == '\\' || c == '/';
         });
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
                                    std::string_view method, std::string_view id, std::string_view file_id,
                                    std::string subject) {
  const auto* fact = descriptor.policy()->endpoint("containers", descriptor.base_url());
  if (!fact) return unsupported(why::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return unsupported(why::path_missing);
  std::string resolved(*path);
  for (const auto& [placeholder, value] :
       {std::pair{std::string_view("{id}"), id}, std::pair{std::string_view("{file_id}"), file_id}}) {
    for (auto at = resolved.find(placeholder); at != std::string::npos;
         at = resolved.find(placeholder, at + value.size()))
      resolved.replace(at, placeholder.size(), value);
  }
  const auto billing = descriptor.policy()->endpoint_billing("containers", descriptor.base_url(), op);
  const bool billed = billing == descriptor::EndpointBilling::Model ||
                      billing == descriptor::EndpointBilling::Carried ||
                      billing == descriptor::EndpointBilling::Unpriced;
  Encoded encoded{std::move(resolved), {}, std::move(subject), fact->charge_on_accept && billed, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = std::string(method);
  if (method != "POST") encoded.content_type.clear();
  return Call{fact, std::move(encoded)};
}
std::optional<Error> append_page_query(std::string& path, std::optional<std::uint32_t> limit,
                                       std::string_view after, std::string_view order, std::string_view name = {}) {
  if (limit && !*limit) return bad(why::limit_invalid);
  if (after.size() > 4096 || !valid_utf8(after) ||
      std::any_of(after.begin(), after.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
    return bad(why::cursor_invalid);
  if (!order.empty() && order != "asc" && order != "desc") return bad(why::order_invalid);
  if (!name.empty() && !bounded_utf8(name, 256)) return bad(why::name_invalid);
  std::string query;
  const auto add = [&](std::string_view k, std::string_view v) {
    query.append(query.empty() ? "?" : "&").append(k).append("=").append(query_value(v));
  };
  if (limit) add("limit", std::to_string(*limit));
  if (!after.empty()) add("after", after);
  if (!order.empty()) add("order", order);
  if (!name.empty()) add("name", name);
  path += query;
  return std::nullopt;
}
void write_create_body(json::BoundedWriter& w, const Create& req) {
  w.raw("{\"name\":").quoted(req.name);
  if (!req.file_ids.empty()) {
    w.raw(",\"file_ids\":[");
    for (std::size_t i = 0; i < req.file_ids.size(); ++i) {
      if (i) w.raw(",");
      w.quoted(req.file_ids[i]);
    }
    w.raw("]");
  }
  if (req.expires_after) {
    w.raw(",\"expires_after\":{\"anchor\":").quoted(req.expires_after->anchor)
        .raw(",\"minutes\":").raw(std::to_string(req.expires_after->minutes)).raw("}");
  }
  if (req.memory_limit) w.raw(",\"memory_limit\":").quoted(*req.memory_limit);
  if (req.network_policy) {
    const auto& np = *req.network_policy;
    if (np.disabled) {
      w.raw(",\"network_policy\":{\"type\":\"disabled\"}");
    } else {
      w.raw(",\"network_policy\":{\"type\":\"allowlist\",\"allowed_domains\":[");
      for (std::size_t i = 0; i < np.allowed_domains.size(); ++i) {
        if (i) w.raw(",");
        w.quoted(np.allowed_domains[i]);
      }
      w.raw("]");
      if (!np.domain_secrets.empty()) {
        w.raw(",\"domain_secrets\":[");
        for (std::size_t i = 0; i < np.domain_secrets.size(); ++i) {
          if (i) w.raw(",");
          w.raw("{\"domain\":").quoted(np.domain_secrets[i].domain)
              .raw(",\"name\":").quoted(np.domain_secrets[i].name)
              .raw(",\"value\":").quoted(np.domain_secrets[i].value).raw("}");
        }
        w.raw("]");
      }
      w.raw("}");
    }
  }
  if (!req.skills.empty() || !req.inline_skills.empty()) {
    w.raw(",\"skills\":[");
    bool comma = false;
    for (const auto& s : req.skills) {
      if (comma) w.raw(",");
      comma = true;
      w.raw("{\"type\":\"skill_reference\",\"skill_id\":").quoted(s.skill_id);
      if (s.version) w.raw(",\"version\":").quoted(*s.version);
      w.raw("}");
    }
    for (const auto& s : req.inline_skills) {
      if (comma) w.raw(",");
      comma = true;
      w.raw("{\"type\":\"inline\",\"name\":").quoted(s.name)
          .raw(",\"description\":").quoted(s.description)
          .raw(",\"source\":{\"type\":\"base64\",\"media_type\":").quoted(s.media_type)
          .raw(",\"data\":").quoted(s.data).raw("}}");
    }
    w.raw("]");
  }
  w.raw("}");
}
}  // namespace

std::string_view operation(const Create&) noexcept { return "create"; }
std::string_view operation(const Get&) noexcept { return "get"; }
std::string_view operation(const List&) noexcept { return "list"; }
std::string_view operation(const Delete&) noexcept { return "delete"; }
std::string_view operation(const CreateFile&) noexcept { return "file_create"; }
std::string_view operation(const GetFile&) noexcept { return "file_get"; }
std::string_view operation(const ListFiles&) noexcept { return "file_list"; }
std::string_view operation(const DeleteFile&) noexcept { return "file_delete"; }
std::string_view operation(const DownloadFileContent&) noexcept { return "file_content"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& req) {
  const auto& res = descriptor.policy()->resources();
  if (!bounded_utf8(req.name, 256)) return bad(why::name_invalid);
  if (req.file_ids.size() > res.request_parts) return bad(why::file_ids_invalid);
  {
    std::set<std::string_view> seen;
    for (const auto& id : req.file_ids)
      if (!token(id, 256) || !seen.insert(id).second) return bad(why::file_ids_invalid);
  }
  if (req.expires_after && (req.expires_after->anchor != "last_active_at" || !req.expires_after->minutes))
    return bad(why::expires_after_invalid);
  if (req.memory_limit && !lower_token(*req.memory_limit)) return bad(why::memory_limit_invalid);
  if (req.network_policy) {
    const auto& np = *req.network_policy;
    if (np.disabled) {
      if (!np.allowed_domains.empty() || !np.domain_secrets.empty()) return bad(why::network_policy_invalid);
    } else {
      if (np.allowed_domains.size() > res.request_parts || np.domain_secrets.size() > res.request_parts)
        return bad(why::network_policy_invalid);
      std::set<std::string_view> domains;
      for (const auto& d : np.allowed_domains)
        if (!bounded_utf8(d, 256) || !domains.insert(d).second) return bad(why::network_policy_invalid);
      std::set<std::pair<std::string_view, std::string>> secrets;
      for (const auto& s : np.domain_secrets) {
        std::string folded(s.name);
        for (auto& ch : folded) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        if (!domains.contains(s.domain) || !header_name(s.name) || !single_line(s.value, 8192) ||
            !secrets.emplace(s.domain, std::move(folded)).second)
          return bad(why::network_policy_invalid);
      }
    }
  }
  if (req.skills.size() + req.inline_skills.size() > res.request_parts) return bad(why::skills_invalid);
  {
    std::set<std::string_view> ids;
    for (const auto& s : req.skills) {
      if (!token(s.skill_id, 256) || !ids.insert(s.skill_id).second)
        return bad(why::skills_invalid);
      if (s.version && *s.version != "latest" && !positive_digits(*s.version))
        return bad(why::skills_invalid);
    }
    std::set<std::string_view> names;
    for (const auto& s : req.inline_skills) {
      if (s.data.size() > res.request_bytes) return limit_err(why::size_limit);
      if (!bounded_utf8(s.name, 256) || !bounded_utf8(s.description, 4096, true) ||
          !canonical_base64(s.data) || s.media_type != "application/zip" ||
          !names.insert(s.name).second)
        return bad(why::skills_invalid);
    }
  }
  auto made = make_call(descriptor, operation(req), "POST", {}, {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const json::Limits limits{res.request_bytes, res.json_depth};
  json::BoundedWriter measure(limits);
  write_create_body(measure, req);
  if (!measure.ok()) return limit_err(why::size_limit);
  encoded.body.reserve(measure.size());
  json::BoundedWriter writer(limits, &encoded.body);
  write_create_body(writer, req);
  if (!writer.ok()) return limit_err(why::size_limit);
  return encoded;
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
  if (auto err = append_page_query(encoded.path, req.limit, req.after, req.order, req.name)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const CreateFile& req) {
  if (!token(req.container_id)) return bad(why::id_invalid);
  const bool has_id = !req.file_id.empty();
  const bool in_mem = req.source.bytes != nullptr;
  const bool from_file = !req.source.file.path.empty();
  if (has_id == (in_mem || from_file)) return bad(why::source_invalid);
  auto made = make_call(descriptor, operation(req), "POST", req.container_id, {}, req.container_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const auto& res = descriptor.policy()->resources();
  if (has_id) {
    if (!token(req.file_id, 256)) return bad(why::file_id_invalid);
    if (!req.filename.empty()) return bad(why::filename_invalid);
    json::BoundedWriter w({res.request_bytes, res.json_depth}, &encoded.body);
    w.raw("{\"file_id\":").quoted(req.file_id).raw("}");
    if (!w.ok()) return limit_err(why::size_limit);
    return encoded;
  }
  if (in_mem == from_file) return bad(why::source_invalid);
  if (in_mem ? req.source.bytes->empty() : !req.source.file.size) return bad(why::source_invalid);
  if (from_file && !req.source.file.sha256.empty() && !sha256_hex(req.source.file.sha256))
    return bad(why::source_invalid);
  if (!upload_filename(req.filename)) return bad(why::filename_invalid);
  if (!mime_type(req.mime)) return bad(why::mime_invalid);
  auto mark = make_boundary();
  if (auto* err = std::get_if<Error>(&mark)) return *err;
  const auto& b = std::get<std::string>(mark);
  const std::string header = "--" + b + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"" +
                             req.filename + "\"\r\nContent-Type: " + req.mime + "\r\n\r\n";
  const std::string suffix = "\r\n--" + b + "--\r\n";
  const std::size_t limit = res.request_bytes;
  if (from_file) {
    if (header.size() > limit || suffix.size() > limit - header.size()) return limit_err(why::size_limit);
    encoded.body = header;
    encoded.file = req.source.file;
    encoded.body_suffix = suffix;
  } else {
    if (header.size() > limit || suffix.size() > limit - header.size() ||
        req.source.bytes->size() > limit - header.size() - suffix.size())
      return limit_err(why::size_limit);
    encoded.body.reserve(header.size() + req.source.bytes->size() + suffix.size());
    encoded.body.append(header).append(*req.source.bytes).append(suffix);
  }
  encoded.content_type = "multipart/form-data; boundary=" + b;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const GetFile& req) {
  if (!token(req.container_id)) return bad(why::id_invalid);
  if (!token(req.file_id, 256)) return bad(why::file_id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.container_id, req.file_id, req.file_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const ListFiles& req) {
  if (!token(req.container_id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.container_id, {}, req.container_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  if (auto err = append_page_query(encoded.path, req.limit, req.after, req.order)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DeleteFile& req) {
  if (!token(req.container_id)) return bad(why::id_invalid);
  if (!token(req.file_id, 256)) return bad(why::file_id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.container_id, req.file_id, req.file_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DownloadFileContent& req) {
  if (!token(req.container_id)) return bad(why::id_invalid);
  if (!token(req.file_id, 256)) return bad(why::file_id_invalid);
  if (!req.max_bytes) return bad(why::download_limit_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.container_id, req.file_id, req.file_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  encoded.accept = "*/*";
  encoded.sink = req.path;
  encoded.sink_limit = req.max_bytes;
  return encoded;
}
}  // namespace sp::containers
