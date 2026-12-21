#include "codecs/conversations.h"
#include "codecs/media_input.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <set>
#include <string>
#include <string_view>

namespace sp::conversations {
namespace {
namespace why = reason::conversations_request;
constexpr std::size_t max_metadata_entries = 16;
constexpr std::size_t max_metadata_key_bytes = 64;
constexpr std::size_t max_metadata_value_bytes = 512;
constexpr std::size_t max_include_entries = 32;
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
bool valid_metadata(const std::vector<std::pair<std::string, std::string>>& metadata) {
  if (metadata.size() > max_metadata_entries) return false;
  std::set<std::string_view> keys;
  for (const auto& [k, v] : metadata) {
    if (k.empty() || k.size() > max_metadata_key_bytes || !media_input::valid_utf8(k) || !no_control(k)) return false;
    if (v.size() > max_metadata_value_bytes || !media_input::valid_utf8(v)) return false;
    if (!keys.insert(k).second) return false;
  }
  return true;
}
bool valid_items(const std::vector<std::shared_ptr<const json::Document>>& items, std::size_t max_parts, bool required) {
  if (required && items.empty()) return false;
  if (items.size() > max_parts) return false;
  for (const auto& doc : items)
    if (!doc || !doc->root().is_object()) return false;
  return true;
}
bool valid_include(const std::vector<std::string>& include) {
  if (include.size() > max_include_entries) return false;
  std::set<std::string_view> seen;
  for (const auto& entry : include)
    if (!token(entry, 128) || !seen.insert(entry).second) return false;
  return true;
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
void append_include(std::string& path, bool& has_query, const std::vector<std::string>& include) {
  for (const auto& entry : include) {
    path.append(has_query ? "&" : "?").append("include[]=").append(query_value(entry));
    has_query = true;
  }
}
void write_metadata(json::BoundedWriter& w, const std::vector<std::pair<std::string, std::string>>& metadata) {
  w.raw("{");
  for (std::size_t i = 0; i < metadata.size(); ++i) {
    if (i) w.raw(",");
    w.quoted(metadata[i].first).raw(":").quoted(metadata[i].second);
  }
  w.raw("}");
}
void write_items(json::BoundedWriter& w, const std::vector<std::shared_ptr<const json::Document>>& items) {
  w.raw("[");
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i) w.raw(",");
    w.value(items[i]->root(), 2);
  }
  w.raw("]");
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
struct Call {
  const descriptor::EndpointFact* fact;
  Encoded encoded;
};
std::variant<Call, Error> make_call(const descriptor::ValidatedDescriptor& descriptor, std::string_view op,
                                    std::string_view method, std::string_view id, std::string_view item_id,
                                    std::string subject) {
  const auto* fact = descriptor.policy()->endpoint("conversations", descriptor.base_url());
  if (!fact) return unsupported(why::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return unsupported(why::path_missing);
  std::string resolved(*path);
  for (const auto& [placeholder, value] :
       {std::pair{std::string_view("{id}"), id}, std::pair{std::string_view("{item_id}"), item_id}}) {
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
}  // namespace

std::string_view operation(const Create&) noexcept { return "create"; }
std::string_view operation(const Get&) noexcept { return "get"; }
std::string_view operation(const Update&) noexcept { return "update"; }
std::string_view operation(const Delete&) noexcept { return "delete"; }
std::string_view operation(const CreateItems&) noexcept { return "item_create"; }
std::string_view operation(const GetItem&) noexcept { return "item_get"; }
std::string_view operation(const ListItems&) noexcept { return "item_list"; }
std::string_view operation(const DeleteItem&) noexcept { return "item_delete"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& req) {
  const auto& res = descriptor.policy()->resources();
  if (!valid_metadata(req.metadata)) return bad(why::metadata_invalid);
  if (!valid_items(req.items, res.request_parts, false)) return bad(why::items_invalid);
  auto made = make_call(descriptor, operation(req), "POST", {}, {}, {});
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const auto write_fn = [&](json::BoundedWriter& w) {
    w.raw("{");
    bool comma = false;
    if (!req.metadata.empty()) {
      w.raw("\"metadata\":");
      write_metadata(w, req.metadata);
      comma = true;
    }
    if (!req.items.empty()) {
      if (comma) w.raw(",");
      w.raw("\"items\":");
      write_items(w, req.items);
    }
    w.raw("}");
  };
  if (auto err = serialize_body(descriptor, encoded, write_fn)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Get& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Update& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  if (!valid_metadata(req.metadata)) return bad(why::metadata_invalid);
  auto made = make_call(descriptor, operation(req), "POST", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  const auto write_fn = [&](json::BoundedWriter& w) {
    w.raw("{\"metadata\":");
    write_metadata(w, req.metadata);
    w.raw("}");
  };
  if (auto err = serialize_body(descriptor, encoded, write_fn)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Delete& req) {
  if (!token(req.id)) return bad(why::id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.id, {}, req.id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const CreateItems& req) {
  const auto& res = descriptor.policy()->resources();
  if (!token(req.conversation_id)) return bad(why::id_invalid);
  if (!valid_items(req.items, res.request_parts, true)) return bad(why::items_invalid);
  if (!valid_include(req.include)) return bad(why::include_invalid);
  auto made = make_call(descriptor, operation(req), "POST", req.conversation_id, {}, req.conversation_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  bool has_query = false;
  append_include(encoded.path, has_query, req.include);
  const auto write_fn = [&](json::BoundedWriter& w) {
    w.raw("{\"items\":");
    write_items(w, req.items);
    w.raw("}");
  };
  if (auto err = serialize_body(descriptor, encoded, write_fn)) return *err;
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const GetItem& req) {
  if (!token(req.conversation_id)) return bad(why::id_invalid);
  if (!token(req.item_id)) return bad(why::item_id_invalid);
  if (!valid_include(req.include)) return bad(why::include_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.conversation_id, req.item_id,
                        req.conversation_id + "/" + req.item_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  bool has_query = false;
  append_include(encoded.path, has_query, req.include);
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const ListItems& req) {
  if (!token(req.conversation_id)) return bad(why::id_invalid);
  if (req.limit && !*req.limit) return bad(why::limit_invalid);
  if (req.after.size() > max_cursor_bytes || !media_input::valid_utf8(req.after) || !no_control(req.after))
    return bad(why::cursor_invalid);
  if (!req.order.empty() && req.order != "asc" && req.order != "desc") return bad(why::order_invalid);
  if (!valid_include(req.include)) return bad(why::include_invalid);
  auto made = make_call(descriptor, operation(req), "GET", req.conversation_id, {}, req.conversation_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  auto& encoded = std::get<Call>(made).encoded;
  bool has_query = false;
  const auto add = [&](std::string_view k, std::string_view v) {
    encoded.path.append(has_query ? "&" : "?").append(k).append("=").append(query_value(v));
    has_query = true;
  };
  if (req.limit) add("limit", std::to_string(*req.limit));
  if (!req.after.empty()) add("after", req.after);
  if (!req.order.empty()) add("order", req.order);
  append_include(encoded.path, has_query, req.include);
  return encoded;
}
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DeleteItem& req) {
  if (!token(req.conversation_id)) return bad(why::id_invalid);
  if (!token(req.item_id)) return bad(why::item_id_invalid);
  auto made = make_call(descriptor, operation(req), "DELETE", req.conversation_id, req.item_id, req.conversation_id);
  if (auto* err = std::get_if<Error>(&made)) return *err;
  return std::get<Call>(std::move(made)).encoded;
}
}  // namespace sp::conversations
