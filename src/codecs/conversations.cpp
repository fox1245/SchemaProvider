#include "codecs/conversations.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <limits>

namespace sp::conversations {
namespace {
namespace why = reason::conversations;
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
bool has_remote_error(json::Value root) {
  const auto err = root.get("error");
  return err.valid() && !err.is_null();
}
std::string_view expected_item_id(std::string_view subject) {
  const auto slash = subject.find('/');
  return slash == std::string_view::npos ? std::string_view{} : subject.substr(slash + 1);
}
bool conversation_of(json::Value obj, std::string_view origin, Conversation& out, json::Limits lim, bool populate) {
  if (!obj.is_object() || !nonempty_string(obj.get("id"))) return false;
  if (!optional_member(obj.get("created_at"), is_uint)) return false;
  if (!optional_member(obj.get("metadata"), is_object)) return false;
  if (!populate) return true;
  out.origin = std::string(origin);
  out.id = text_of(obj.get("id"));
  out.created_at = uint_of(obj.get("created_at"));
  if (const auto md = obj.get("metadata"); md.is_object()) out.metadata = copy(md, lim);
  return true;
}
bool item_of(json::Value obj, std::string_view origin, Item& out, bool populate) {
  if (!obj.is_object() || !nonempty_string(obj.get("id"))) return false;
  for (const char* k : {"type", "role", "status"})
    if (!optional_member(obj.get(k), is_string)) return false;
  if (!populate) return true;
  out.origin = std::string(origin);
  out.id = text_of(obj.get("id"));
  out.type = text_of(obj.get("type"));
  out.role = text_of(obj.get("role"));
  out.status = text_of(obj.get("status"));
  return true;
}
struct Context {
  std::string origin, subject;
  std::shared_ptr<const json::Document> response_doc;
  json::Value response;
  json::Limits limits;
};
std::optional<Context> context_of(const Completion& completion) {
  json::Value ctx_val;
  std::shared_ptr<const json::Document> resp_doc;
  for (const auto& ev : completion.raw_events) {
    if (ev.type == "conversations.context" && ev.payload) ctx_val = ev.payload->root();
    else if (ev.type == "conversations.response" && ev.payload) resp_doc = ev.payload;
  }
  if (!ctx_val.is_object() || !resp_doc || !resp_doc->root().is_object()) return std::nullopt;
  json::Limits lim;
  if (const auto mb = ctx_val.get("max_content_bytes"); mb.is_uint())
    lim.max_bytes = static_cast<std::size_t>(std::min<std::uint64_t>(mb.as_uint(), std::numeric_limits<std::size_t>::max()));
  if (const auto md = ctx_val.get("max_json_depth"); md.is_uint())
    lim.max_depth = static_cast<std::size_t>(std::min<std::uint64_t>(md.as_uint(), std::numeric_limits<std::size_t>::max()));
  return Context{text_of(ctx_val.get("origin")), text_of(ctx_val.get("subject")), resp_doc, resp_doc->root(), lim};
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
  const auto* fact = descriptor_.policy()->endpoint("conversations", descriptor_.base_url());
  if (!fact) return fail(ErrorKind::Unsupported, why::endpoint_not_admitted);
  const json::Limits lim{limits_.max_content_bytes, limits_.max_json_depth};
  const std::string_view origin = descriptor_.base_url();
  std::shared_ptr<const json::Document> wire;
  if (kind_ == Kind::Deleted) {
    if (close.status != 0 && close.status != 200 && close.status != 204)
      return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
    if (close.status == 204) {
      if (!body.empty()) return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      std::string confirmed;
      json::BoundedWriter dw(lim, &confirmed);
      dw.raw("{\"id\":").quoted(subject_).raw(",\"deleted\":true}");
      if (!dw.ok()) return fail(ErrorKind::ResourceLimit, why::response_json_invalid);
      auto doc = json::parse(confirmed, lim);
      if (!std::holds_alternative<json::Document>(doc))
        return fail(ErrorKind::ProtocolCorrupt, why::response_json_invalid);
      wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(doc)));
    } else {
      if (body.empty()) return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      auto parsed = json::parse(body, lim);
      if (auto* err = std::get_if<json::ParseError>(&parsed))
        return fail(err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                        ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                    why::response_json_invalid);
      wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
      const auto root = wire->root();
      if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, why::response_not_object);
      if (has_remote_error(root)) return fail(ErrorKind::RemoteFailure, why::response_remote_error);
      if (!(root.get("deleted").is_bool() && root.get("deleted").as_bool()))
        return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      const auto id = root.get("id");
      if (id.valid() && !id.is_null()) {
        if (!id.is_string() || (!subject_.empty() && id.as_string() != subject_))
          return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      }
    }
  } else {
    auto parsed = json::parse(body, lim);
    if (auto* err = std::get_if<json::ParseError>(&parsed))
      return fail(err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                      ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                  why::response_json_invalid);
    wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
    const auto root = wire->root();
    if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, why::response_not_object);
    if (has_remote_error(root)) return fail(ErrorKind::RemoteFailure, why::response_remote_error);
    switch (kind_) {
      case Kind::Conversation: {
        Conversation probe;
        if (!conversation_of(root, origin, probe, lim, false))
          return fail(ErrorKind::ProtocolCorrupt, why::conversation_invalid);
        if (!subject_.empty() && text_of(root.get("id")) != subject_)
          return fail(ErrorKind::ProtocolCorrupt, why::conversation_id_mismatch);
        break;
      }
      case Kind::Item: {
        Item probe;
        if (!item_of(root, origin, probe, false)) return fail(ErrorKind::ProtocolCorrupt, why::item_invalid);
        const auto exp_id = expected_item_id(subject_);
        if (!exp_id.empty() && text_of(root.get("id")) != exp_id)
          return fail(ErrorKind::ProtocolCorrupt, why::item_id_mismatch);
        break;
      }
      case Kind::Items: {
        const auto data = root.get("data");
        if (!data.is_array()) return fail(ErrorKind::ProtocolCorrupt, why::page_list_required);
        if (data.size() > limits_.max_parts) return fail(ErrorKind::ResourceLimit, why::page_limit);
        for (auto item : data.elements()) {
          Item probe;
          if (!item_of(item, origin, probe, false)) return fail(ErrorKind::ProtocolCorrupt, why::item_invalid);
        }
        for (const char* k : {"first_id", "last_id"})
          if (!optional_member(root.get(k), is_string))
            return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_invalid);
        if (!optional_member(root.get("has_more"), is_bool))
          return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_invalid);
        if (root.get("has_more").is_bool() && root.get("has_more").as_bool() && !nonempty_string(root.get("last_id")))
          return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_missing);
        break;
      }
      case Kind::Deleted:
        break;
    }
  }
  const json::Limits ctx_lim{std::max<std::size_t>(limits_.max_content_bytes, 4096),
                             std::max<std::size_t>(limits_.max_json_depth, 4)};
  std::string ctx_json;
  json::BoundedWriter w(ctx_lim, &ctx_json);
  w.raw("{\"origin\":").quoted(origin).raw(",\"subject\":").quoted(subject_)
      .raw(",\"max_content_bytes\":").raw(std::to_string(limits_.max_content_bytes))
      .raw(",\"max_json_depth\":").raw(std::to_string(limits_.max_json_depth)).raw("}");
  if (!w.ok()) return fail(ErrorKind::ResourceLimit, why::response_json_invalid);
  auto ctx_parsed = json::parse(ctx_json, ctx_lim);
  if (!std::holds_alternative<json::Document>(ctx_parsed))
    return fail(ErrorKind::ProtocolCorrupt, why::response_json_invalid);
  if (!emit(RawWire{"conversations.context", std::make_shared<const json::Document>(std::move(std::get<json::Document>(ctx_parsed)))}) ||
      !emit(RawWire{"conversations.response", wire}))
    return false;
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"conversations.response+normal_close"});
}

ConversationOutcome typed_conversation(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  const auto ctx = context_of(completion);
  if (!ctx) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::conversation_invalid), {}};
  Conversation out;
  if (!conversation_of(ctx->response, ctx->origin, out, ctx->limits, true) ||
      (ctx->response.get("metadata").is_object() && !out.metadata))
    return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::conversation_invalid), {}};
  out.raw = ctx->response_doc;
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
ItemOutcome typed_item(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  const auto ctx = context_of(completion);
  if (!ctx) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::item_invalid), {}};
  Item out;
  if (!item_of(ctx->response, ctx->origin, out, true))
    return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::item_invalid), {}};
  out.raw = ctx->response_doc;
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
PageOutcome typed_page(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  const auto ctx = context_of(completion);
  if (!ctx) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::page_list_required), {}};
  const auto data = ctx->response.get("data");
  if (!data.is_array()) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::page_list_required), {}};
  Page page;
  for (auto elem : data.elements()) {
    Item item;
    if (!item_of(elem, ctx->origin, item, true))
      return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::item_invalid), {}};
    item.raw = copy(elem, ctx->limits);
    if (!item.raw) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::item_invalid), {}};
    page.items.push_back(std::move(item));
  }
  page.first_id = text_of(ctx->response.get("first_id"));
  page.last_id = text_of(ctx->response.get("last_id"));
  if (ctx->response.get("has_more").is_bool()) page.has_more = ctx->response.get("has_more").as_bool();
  if (page.has_more) {
    if (page.last_id.empty()) return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::page_cursor_missing), {}};
    page.next = page.last_id;
  }
  page.attempt = completion.attempt;
  page.raw_events = completion.raw_events;
  return page;
}
DeleteOutcome typed_deleted(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  const auto ctx = context_of(completion);
  if (!ctx || !(ctx->response.get("deleted").is_bool() && ctx->response.get("deleted").as_bool()))
    return Failure{reason::error(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed), {}};
  Deleted deleted;
  const auto id = text_of(ctx->response.get("id"));
  deleted.id = !id.empty() ? id : ctx->subject;
  deleted.deleted = true;
  deleted.attempt = completion.attempt;
  deleted.raw_events = completion.raw_events;
  return deleted;
}
}  // namespace sp::conversations
