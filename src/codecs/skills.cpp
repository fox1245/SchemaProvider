#include "codecs/skills.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"

namespace sp::skills {
namespace {
namespace why = reason::skills;
std::string text_of(json::Value v) { return v.is_string() ? std::string(v.as_string()) : std::string{}; }
template <class Check> bool optional_member(json::Value v, Check check) { return !v.valid() || v.is_null() || check(v); }
bool is_string(json::Value v) { return v.is_string(); }
bool is_uint(json::Value v) { return v.is_uint(); }
bool is_bool(json::Value v) { return v.is_bool(); }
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
std::pair<std::string, std::string> parse_delete_subject(std::string_view subject) {
  if (!subject.empty() && subject.front() == '{') {
    auto parsed = json::parse(subject);
    if (const auto* doc = std::get_if<json::Document>(&parsed))
      return {text_of(doc->root().get("id")), text_of(doc->root().get("version"))};
  }
  return {std::string(subject), {}};
}
bool skill_of(json::Value item, std::string_view origin, Skill& out) {
  if (!item.is_object() || !nonempty_string(item.get("id"))) return false;
  for (const char* k : {"name", "description", "default_version", "latest_version"})
    if (!optional_member(item.get(k), is_string)) return false;
  if (!optional_member(item.get("created_at"), is_uint)) return false;
  out.origin = std::string(origin);
  out.id = text_of(item.get("id"));
  out.name = text_of(item.get("name"));
  out.description = text_of(item.get("description"));
  out.default_version = text_of(item.get("default_version"));
  out.latest_version = text_of(item.get("latest_version"));
  out.created_at = uint_of(item.get("created_at"));
  return true;
}
bool version_of(json::Value item, std::string_view origin, SkillVersion& out) {
  if (!item.is_object() || !nonempty_string(item.get("id")) || !nonempty_string(item.get("skill_id")) ||
      !nonempty_string(item.get("version")))
    return false;
  for (const char* k : {"name", "description"})
    if (!optional_member(item.get(k), is_string)) return false;
  if (!optional_member(item.get("created_at"), is_uint)) return false;
  out.origin = std::string(origin);
  out.id = text_of(item.get("id"));
  out.skill_id = text_of(item.get("skill_id"));
  out.version = text_of(item.get("version"));
  out.name = text_of(item.get("name"));
  out.description = text_of(item.get("description"));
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
    if (ev.type == "skills.context" && ev.payload) ctx_val = ev.payload->root();
    else if (ev.type == "skills.response" && ev.payload) resp_doc = ev.payload;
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
  const auto* fact = descriptor_.policy()->endpoint("skills", descriptor_.base_url());
  if (!fact) return fail(ErrorKind::Unsupported, why::endpoint_not_admitted);
  auto parsed = json::parse(body, {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* err = std::get_if<json::ParseError>(&parsed))
    return fail(err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                why::response_json_invalid);
  auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, why::response_not_object);
  const std::string_view origin = descriptor_.base_url();
  switch (kind_) {
    case Kind::Skill: {
      Skill probe;
      if (!skill_of(root, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::skill_invalid);
      break;
    }
    case Kind::Version: {
      SkillVersion probe;
      if (!version_of(root, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::version_invalid);
      break;
    }
    case Kind::Skills:
    case Kind::Versions: {
      const auto data = root.get("data");
      if (!data.is_array()) return fail(ErrorKind::ProtocolCorrupt, why::page_list_required);
      if (data.size() >= limits_.max_parts) return fail(ErrorKind::ResourceLimit, why::page_limit);
      for (auto item : data.elements()) {
        if (kind_ == Kind::Skills) {
          Skill probe;
          if (!skill_of(item, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::skill_invalid);
        } else {
          SkillVersion probe;
          if (!version_of(item, origin, probe)) return fail(ErrorKind::ProtocolCorrupt, why::version_invalid);
        }
      }
      if (!optional_member(root.get("last_id"), is_string) || !optional_member(root.get("has_more"), is_bool))
        return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_invalid);
      if (root.get("has_more").is_bool() && root.get("has_more").as_bool() && !nonempty_string(root.get("last_id")))
        return fail(ErrorKind::ProtocolCorrupt, why::page_cursor_missing);
      break;
    }
    case Kind::Deleted: {
      if (!(root.get("deleted").is_bool() && root.get("deleted").as_bool()) ||
          !optional_member(root.get("id"), is_string) || !optional_member(root.get("version"), is_string))
        return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      const auto [exp_id, exp_ver] = parse_delete_subject(subject_);
      if ((nonempty_string(root.get("id")) && !exp_id.empty() && text_of(root.get("id")) != exp_id) ||
          (nonempty_string(root.get("version")) && !exp_ver.empty() && text_of(root.get("version")) != exp_ver))
        return fail(ErrorKind::ProtocolCorrupt, why::delete_unconfirmed);
      break;
    }
  }
  const std::string_view listed = kind_ == Kind::Skills ? "skills" : kind_ == Kind::Versions ? "versions" : "";
  std::string ctx_json;
  json::BoundedWriter w({limits_.max_content_bytes, limits_.max_json_depth}, &ctx_json);
  w.raw("{\"origin\":").quoted(origin).raw(",\"subject\":").quoted(subject_).raw(",\"kind\":").quoted(listed)
      .raw(",\"max_content_bytes\":").raw(std::to_string(limits_.max_content_bytes))
      .raw(",\"max_json_depth\":").raw(std::to_string(limits_.max_json_depth)).raw("}");
  if (!w.ok()) return fail(ErrorKind::ResourceLimit, why::response_json_invalid);
  auto ctx_parsed = json::parse(ctx_json, {limits_.max_content_bytes, limits_.max_json_depth});
  if (!std::holds_alternative<json::Document>(ctx_parsed))
    return fail(ErrorKind::ProtocolCorrupt, why::response_json_invalid);
  if (!emit(RawWire{"skills.context", std::make_shared<const json::Document>(std::move(std::get<json::Document>(ctx_parsed)))}) ||
      !emit(RawWire{"skills.response", wire}))
    return false;
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{Usage{}}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"skills.response+normal_close"});
}

SkillOutcome typed_skill(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Skill skill;
  if (const auto ctx = context_of(completion)) {
    skill_of(ctx->response, ctx->origin, skill);
    skill.raw = ctx->response_doc;
  }
  skill.attempt = completion.attempt;
  skill.raw_events = completion.raw_events;
  return skill;
}
VersionOutcome typed_version(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  SkillVersion version;
  if (const auto ctx = context_of(completion)) {
    version_of(ctx->response, ctx->origin, version);
    version.raw = ctx->response_doc;
  }
  version.attempt = completion.attempt;
  version.raw_events = completion.raw_events;
  return version;
}
PageOutcome typed_page(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Page page;
  if (const auto ctx = context_of(completion)) {
    const auto data = ctx->response.get("data");
    if (data.is_array()) {
      for (auto item : data.elements()) {
        if (ctx->kind == "versions") {
          SkillVersion v;
          if (version_of(item, ctx->origin, v)) {
            v.raw = copy(item, ctx->limits);
            page.versions.push_back(std::move(v));
          }
        } else {
          Skill s;
          if (skill_of(item, ctx->origin, s)) {
            s.raw = copy(item, ctx->limits);
            page.skills.push_back(std::move(s));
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
    auto [exp_id, exp_ver] = parse_delete_subject(ctx->subject);
    deleted.id = !exp_id.empty() ? std::move(exp_id) : text_of(ctx->response.get("id"));
    deleted.version = !exp_ver.empty() ? std::move(exp_ver) : text_of(ctx->response.get("version"));
  }
  deleted.attempt = completion.attempt;
  deleted.raw_events = completion.raw_events;
  return deleted;
}
}  // namespace sp::skills
