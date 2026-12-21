#include "codecs/containers.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <limits>

namespace sp::containers {
namespace {
namespace why = reason::containers;
std::string text_of(json::Value v) { return v.is_string() ? std::string(v.as_string()) : std::string{}; }
template <class Check> bool optional_member(json::Value v, Check check) { return !v.valid() || v.is_null() || check(v); }
bool is_string(json::Value v) { return v.is_string(); }
bool is_uint(json::Value v) { return v.is_uint(); }
bool is_bool(json::Value v) { return v.is_bool(); }
bool is_object(json::Value v) { return v.is_object(); }
bool nonempty_string(json::Value v) { return v.is_string() && !v.as_string().empty(); }
std::optional<std::uint64_t> uint_of(json::Value v) { return v.is_uint() ? std::optional<std::uint64_t>(v.as_uint()) : std::nullopt; }
std::shared_ptr<const json::Document> copy(json::Value v, json::Limits lim) {
  if (!v.valid()) return nullptr;
  std::string out;
  json::BoundedWriter w(lim, &out);
  w.value(v, 0);
  if (!w.ok()) return nullptr;
  auto parsed = json::parse(out, lim);
  return std::holds_alternative<json::Document>(parsed)
             ? std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)))
             : nullptr;
}
Status status_of(std::string_view word) {
  if (word == "running") return Status::Running;
  if (word == "expired") return Status::Expired;
  if (word == "deleted") return Status::Deleted;
  return Status::Unknown;
}
bool valid_expires_after(json::Value v) {
  return v.is_object() && nonempty_string(v.get("anchor")) && v.get("minutes").is_uint() &&
         v.get("minutes").as_uint() <= std::numeric_limits<std::uint32_t>::max();
}
bool container_of(json::Value item, std::string_view origin, Container& out, json::Limits lim, bool populate) {
  if (!item.is_object() || !nonempty_string(item.get("id"))) return false;
  for (const char* k : {"name", "status", "memory_limit"})
    if (!optional_member(item.get(k), is_string)) return false;
  for (const char* k : {"created_at", "last_active_at"})
    if (!optional_member(item.get(k), is_uint)) return false;
  if (!optional_member(item.get("expires_after"), valid_expires_after)) return false;
  if (!optional_member(item.get("network_policy"), is_object)) return false;
  if (!populate) return true;
  out.origin = std::string(origin);
  out.id = text_of(item.get("id"));
  out.name = text_of(item.get("name"));
  out.raw_status = text_of(item.get("status"));
  out.status = status_of(out.raw_status);
  out.created_at = uint_of(item.get("created_at"));
  out.last_active_at = uint_of(item.get("last_active_at"));
  out.memory_limit = text_of(item.get("memory_limit"));
  if (const auto ea = item.get("expires_after"); ea.is_object())
    out.expires_after = ExpiresAfter{text_of(ea.get("anchor")), static_cast<std::uint32_t>(ea.get("minutes").as_uint())};
  if (const auto np = item.get("network_policy"); np.is_object())
    out.network_policy = copy(np, lim);
  return true;
}
bool file_of(json::Value item, std::string_view origin, ContainerFile& out) {
  if (!item.is_object() || !nonempty_string(item.get("id")) || !nonempty_string(item.get("container_id")) ||
      !nonempty_string(item.get("path")))
    return false;
  if (!optional_member(item.get("source"), is_string) ||
      !optional_member(item.get("bytes"), is_uint) ||
      !optional_member(item.get("created_at"), is_uint))
    return false;
  out.origin = std::string(origin);
  out.id = text_of(item.get("id"));
  out.container_id = text_of(item.get("container_id"));
  out.path = text_of(item.get("path"));
  out.source = text_of(item.get("source"));
  out.bytes = uint_of(item.get("bytes"));
  out.created_at = uint_of(item.get("created_at"));
  return true;
}
struct Context {
  std::string origin, subject, kind;
  std::shared_ptr<const json::Document> response_doc;
  json::Value response;
  json::Limits limits;
};
std::optional<Context> context_of(const Completion& completion) {
  json::Value ctx_val;
  std::shared_ptr<const json::Document> resp_doc;
  for (const auto& ev : completion.raw_events) {
    if (ev.type == "containers.context" && ev.payload) ctx_val = ev.payload->root();
    else if (ev.type == "containers.response" && ev.payload) resp_doc = ev.payload;
  }
  if (!ctx_val.is_object() || !resp_doc || !resp_doc->root().is_object()) return std::nullopt;
  json::Limits lim;
  if (const auto mb = ctx_val.get("max_content_bytes"); mb.is_uint()) lim.max_bytes = static_cast<std::size_t>(mb.as_uint());
  if (const auto md = ctx_val.get("max_json_depth"); md.is_uint()) lim.max_depth = static_cast<std::size_t>(md.as_uint());
  return Context{text_of(ctx_val.get("origin")), text_of(ctx_val.get("subject")), text_of(ctx_val.get("kind")),
                 resp_doc, resp_doc->root(), lim};
}
}  // namespace

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, Kind kind,
             std::string subject, SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), kind_(kind), subject_(std::move(subject)), limits_(limits) {}
bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& r) {
  emit(Fail{reason::error(kind, r)});
  return false;
}
bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  const auto* fact = descriptor_.policy()->endpoint("containers", descriptor_.base_url());
  if (!fact) return fail(ErrorKind::Unsupported, why::endpoint_not_admitted);
  if (kind_ == Kind::Deleted && body.empty() && close.status != 204)
    return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
  const bool empty_204 = kind_ == Kind::Deleted && body.empty() && close.status == 204;
  const json::Limits lim{limits_.max_content_bytes, limits_.max_json_depth};
  auto parsed = json::parse(empty_204 ? std::string_view("{}") : body, lim);
  if (auto* err = std::get_if<json::ParseError>(&parsed))
    return fail(err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                why::response_json_invalid);
  auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, why::response_not_object);
  const std::string_view origin = descriptor_.base_url();
  switch (kind_) {
    case Kind::Container: {
      Container probe;
      if (!container_of(root, origin, probe, lim, false)) return fail(ErrorKind::ProtocolCorrupt, why::container_invalid);
      break;
    }
    case Kind::File: {
      ContainerFile probe;
      if (!file_of(root, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::file_invalid);
      break;
    }
    case Kind::Containers:
    case Kind::Files: {
      const auto data = root.get("data");
      if (!data.is_array()) return fail(ErrorKind::ProtocolCorrupt, why::page_list_required);
      if (data.size() >= limits_.max_parts) return fail(ErrorKind::ResourceLimit, why::page_limit);
      for (auto item : data.elements()) {
        if (kind_ == Kind::Containers) {
          Container probe;
          if (!container_of(item, origin, probe, lim, false)) return fail(ErrorKind::ProtocolCorrupt, why::container_invalid);
        } else {
          ContainerFile probe;
          if (!file_of(item, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::file_invalid);
        }
      }
      if (!optional_member(root.get("last_id"), is_string) || !optional_member(root.get("has_more"), is_bool))
        return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_invalid);
      if (root.get("has_more").is_bool() && root.get("has_more").as_bool() && !nonempty_string(root.get("last_id")))
        return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_missing);
      break;
    }
    case Kind::Deleted:
      if ((!empty_204 && !(root.get("deleted").is_bool() && root.get("deleted").as_bool())) ||
          !optional_member(root.get("id"), is_string) ||
          (nonempty_string(root.get("id")) && !subject_.empty() && text_of(root.get("id")) != subject_))
        return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      break;
  }
  const std::string_view listed = kind_ == Kind::Containers ? "containers" : kind_ == Kind::Files ? "files" : "";
  std::string ctx_json;
  json::BoundedWriter w(lim, &ctx_json);
  w.raw("{\"origin\":").quoted(origin).raw(",\"subject\":").quoted(subject_).raw(",\"kind\":").quoted(listed)
      .raw(",\"max_content_bytes\":").raw(std::to_string(limits_.max_content_bytes))
      .raw(",\"max_json_depth\":").raw(std::to_string(limits_.max_json_depth)).raw("}");
  if (!w.ok()) return fail(ErrorKind::ResourceLimit, why::response_json_invalid);
  auto ctx_parsed = json::parse(ctx_json, {limits_.max_content_bytes, limits_.max_json_depth});
  if (!std::holds_alternative<json::Document>(ctx_parsed))
    return fail(ErrorKind::ProtocolCorrupt, why::response_json_invalid);
  if (!emit(RawWire{"containers.context", std::make_shared<const json::Document>(std::move(std::get<json::Document>(ctx_parsed)))}) ||
      !emit(RawWire{"containers.response", wire}))
    return false;
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"containers.response+normal_close"});
}

ContainerOutcome typed_container(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Container c;
  if (const auto ctx = context_of(completion)) {
    container_of(ctx->response, ctx->origin, c, ctx->limits, true);
    c.raw = ctx->response_doc;
  }
  c.attempt = completion.attempt;
  c.raw_events = completion.raw_events;
  return c;
}
FileOutcome typed_file(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  ContainerFile f;
  if (const auto ctx = context_of(completion)) {
    file_of(ctx->response, ctx->origin, f);
    f.raw = ctx->response_doc;
  }
  f.attempt = completion.attempt;
  f.raw_events = completion.raw_events;
  return f;
}
PageOutcome typed_page(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Page page;
  if (const auto ctx = context_of(completion)) {
    const auto data = ctx->response.get("data");
    if (data.is_array()) {
      for (auto item : data.elements()) {
        if (ctx->kind == "files") {
          ContainerFile f;
          if (file_of(item, ctx->origin, f)) {
            f.raw = copy(item, ctx->limits);
            page.files.push_back(std::move(f));
          }
        } else {
          Container c;
          if (container_of(item, ctx->origin, c, ctx->limits, true)) {
            c.raw = copy(item, ctx->limits);
            page.containers.push_back(std::move(c));
          }
        }
      }
    }
    if (ctx->response.get("has_more").is_bool() && ctx->response.get("has_more").as_bool())
      page.next = text_of(ctx->response.get("last_id"));
  }
  page.attempt = completion.attempt;
  page.raw_events = completion.raw_events;
  return page;
}
DeleteOutcome typed_deleted(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Deleted deleted;
  if (const auto ctx = context_of(completion)) {
    deleted.id = !ctx->subject.empty() ? ctx->subject : text_of(ctx->response.get("id"));
  }
  deleted.attempt = completion.attempt;
  deleted.raw_events = completion.raw_events;
  return deleted;
}
}  // namespace sp::containers
