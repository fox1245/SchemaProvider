#include "codecs/videos.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"

namespace sp::videos {
namespace {
std::string text_of(json::Value value) { return value.is_string() ? std::string(value.as_string()) : std::string(); }
jobs::Status status_of(std::string_view raw) {
  if (raw == "pending" || raw == "queued") return jobs::Status::Pending;
  if (raw == "in_progress" || raw == "running" || raw == "processing") return jobs::Status::Running;
  if (raw == "completed" || raw == "succeeded") return jobs::Status::Completed;
  if (raw == "failed") return jobs::Status::Failed;
  if (raw == "cancelled" || raw == "canceled") return jobs::Status::Cancelled;
  if (raw == "expired") return jobs::Status::Expired;
  return jobs::Status::Unknown;
}
jobs::State state_of(json::Value root, std::string_view origin, std::string_view shape) {
  jobs::State state;
  state.handle.endpoint = "videos";
  state.handle.origin = std::string(origin);
  state.handle.id = text_of(root.get("id"));
  state.handle.model = text_of(root.get("model"));
  state.raw_status = text_of(root.get("status"));
  state.status = status_of(state.raw_status);
  if (root.get("unsigned_urls").is_array()) state.outputs = root.get("unsigned_urls").size();
  else if (root.get("urls").is_array()) state.outputs = root.get("urls").size();
  else if (shape == "openai" && state.status == jobs::Status::Completed) state.outputs = 1;
  if (root.get("expires_at").is_uint()) state.expires_at = root.get("expires_at").as_uint();
  if (root.get("generation_id").is_string()) state.generation = text_of(root.get("generation_id"));
  if (root.get("progress").is_uint()) state.progress = static_cast<std::uint32_t>(root.get("progress").as_uint());
  if (root.get("created_at").is_uint()) state.created_at = root.get("created_at").as_uint();
  if (root.get("completed_at").is_uint()) state.completed_at = root.get("completed_at").as_uint();
  if (root.get("seconds").is_string()) state.seconds = text_of(root.get("seconds"));
  else if (root.get("seconds").is_uint()) state.seconds = std::to_string(root.get("seconds").as_uint());
  if (root.get("size").is_string()) state.size = text_of(root.get("size"));
  if (root.get("remixed_from_video_id").is_string())
    state.remixed_from_video_id = text_of(root.get("remixed_from_video_id"));
  return state;
}
bool valid_item(json::Value item) {
  if (!item.is_object()) return false;
  const auto id = item.get("id");
  const auto status = item.get("status");
  if (!id.is_string() || id.as_string().empty() || !status.is_string()) return false;
  if (const auto progress = item.get("progress"); progress.valid() && !progress.is_null())
    if (!progress.is_uint() || progress.as_uint() > 100) return false;
  for (const char* key : {"urls", "unsigned_urls"})
    if (const auto urls = item.get(key); urls.valid() && !urls.is_null() && !urls.is_array()) return false;
  return true;
}
}  // namespace

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, Kind kind,
             std::string subject, SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), kind_(kind), subject_(std::move(subject)), limits_(limits) {}

bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)});
  return false;
}

bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  const auto* fact = descriptor_.policy()->endpoint("videos", descriptor_.base_url());
  if (!fact) return fail(ErrorKind::Unsupported, reason::videos::endpoint_not_admitted);
  if (kind_ == Kind::Deleted) {
    if (close.status != 0 && close.status != 200 && close.status != 204)
      return fail(ErrorKind::ProtocolCorrupt, reason::videos::delete_unconfirmed);
    if (close.status == 204) {
      if (!body.empty()) return fail(ErrorKind::ProtocolCorrupt, reason::videos::delete_unconfirmed);
      const std::string confirmed = "{\"id\":" + json::quote(subject_) + ",\"deleted\":true}";
      auto doc = json::parse(confirmed, {limits_.max_content_bytes, limits_.max_json_depth});
      if (!std::holds_alternative<json::Document>(doc))
        return fail(ErrorKind::ProtocolCorrupt, reason::videos::response_json_invalid);
      if (!emit(RawWire{"videos.deleted", std::make_shared<const json::Document>(std::move(std::get<json::Document>(doc)))}))
        return false;
    } else {
      if (body.empty()) return fail(ErrorKind::ProtocolCorrupt, reason::videos::delete_unconfirmed);
      auto parsed = json::parse(body, {limits_.max_content_bytes, limits_.max_json_depth});
      if (auto* error = std::get_if<json::ParseError>(&parsed))
        return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                        ? ErrorKind::ResourceLimit
                        : ErrorKind::ProtocolCorrupt,
                    reason::videos::response_json_invalid);
      const auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
      const auto root = wire->root();
      if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::videos::response_not_object);
      const auto deleted = root.get("deleted");
      if (!deleted.is_bool() || !deleted.as_bool())
        return fail(ErrorKind::ProtocolCorrupt, reason::videos::delete_unconfirmed);
      std::string confirmed_id = subject_;
      if (const auto id = root.get("id"); id.valid() && !id.is_null()) {
        if (!id.is_string() || (!subject_.empty() && id.as_string() != subject_))
          return fail(ErrorKind::ProtocolCorrupt, reason::videos::delete_unconfirmed);
        confirmed_id = std::string(id.as_string());
      }
      if (confirmed_id == subject_ && !root.get("id").is_string() && !subject_.empty()) {
        const std::string confirmed = "{\"id\":" + json::quote(subject_) + ",\"deleted\":true}";
        auto doc = json::parse(confirmed, {limits_.max_content_bytes, limits_.max_json_depth});
        if (!std::holds_alternative<json::Document>(doc))
          return fail(ErrorKind::ProtocolCorrupt, reason::videos::response_json_invalid);
        if (!emit(RawWire{"videos.deleted", std::make_shared<const json::Document>(std::move(std::get<json::Document>(doc)))}))
          return false;
      } else {
        if (!emit(RawWire{"videos.deleted", wire})) return false;
      }
    }
  } else {
    auto parsed = json::parse(body, {limits_.max_content_bytes, limits_.max_json_depth});
    if (auto* error = std::get_if<json::ParseError>(&parsed))
      return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                      ? ErrorKind::ResourceLimit
                      : ErrorKind::ProtocolCorrupt,
                  reason::videos::response_json_invalid);
    const auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
    const auto root = wire->root();
    if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::videos::response_not_object);
    const auto data = root.get("data");
    if (!data.is_array()) return fail(ErrorKind::ProtocolCorrupt, reason::videos::page_list_required);
    if (data.size() > limits_.max_parts) return fail(ErrorKind::ResourceLimit, reason::videos::page_limit);
    for (auto item : data.elements())
      if (!valid_item(item)) return fail(ErrorKind::ProtocolCorrupt, reason::videos::item_invalid);
    for (const char* key : {"first_id", "last_id"}) {
      if (const auto cursor = root.get(key); cursor.valid() && !cursor.is_null() && !cursor.is_string())
        return fail(ErrorKind::ProtocolCorrupt, reason::videos::page_cursor_invalid);
    }
    const auto has_more = root.get("has_more");
    if (has_more.valid() && !has_more.is_null() && !has_more.is_bool())
      return fail(ErrorKind::ProtocolCorrupt, reason::videos::page_cursor_invalid);
    if (has_more.is_bool() && has_more.as_bool() && text_of(root.get("last_id")).empty())
      return fail(ErrorKind::ProtocolCorrupt, reason::videos::page_cursor_missing);
    auto meta = json::parse("{\"origin\":" + json::quote(descriptor_.base_url()) +
                            ",\"shape\":" + json::quote(fact->shape) + "}");
    if (!std::holds_alternative<json::Document>(meta))
      return fail(ErrorKind::ProtocolCorrupt, reason::videos::response_json_invalid);
    if (!emit(RawWire{"videos.origin", std::make_shared<const json::Document>(std::move(std::get<json::Document>(meta)))}))
      return false;
    if (!emit(RawWire{"videos.page", wire})) return false;
  }
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) &&
         emit(MessageSeal{{0}}) && emit(Commit{"videos.response+normal_close"});
}

PageOutcome typed_page(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Page page;
  std::string origin, shape;
  for (const auto& raw : completion.raw_events) {
    if (!raw.payload) continue;
    const auto root = raw.payload->root();
    if (raw.type == "videos.origin") {
      origin = text_of(root.get("origin"));
      shape = text_of(root.get("shape"));
    }
  }
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "videos.page" || !raw.payload) continue;
    const auto root = raw.payload->root();
    if (const auto data = root.get("data"); data.is_array()) {
      for (auto item : data.elements()) page.items.push_back(state_of(item, origin, shape));
    }
    page.first_id = text_of(root.get("first_id"));
    page.last_id = text_of(root.get("last_id"));
    if (root.get("has_more").is_bool()) page.has_more = root.get("has_more").as_bool();
  }
  page.attempt = completion.attempt;
  page.raw_events = completion.raw_events;
  return page;
}

DeleteOutcome typed_deleted(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Deleted out;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "videos.deleted" || !raw.payload) continue;
    const auto root = raw.payload->root();
    out.id = text_of(root.get("id"));
    if (root.get("deleted").is_bool()) out.deleted = root.get("deleted").as_bool();
  }
  out.attempt = completion.attempt;
  out.raw_events = completion.raw_events;
  return out;
}
}  // namespace sp::videos
