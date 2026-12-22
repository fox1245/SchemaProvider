#include "codecs/messages.h"
#include "codecs/messages_request.h"
#include "codecs/provider_cost.h"
#include "codecs/reason.h"
#include "codecs/served_model.h"
#include "codecs/stop_table.h"
#include "core/native.h"
#include "descriptor/descriptor.h"
#include "descriptor/policy.h"
#include "descriptor/stop_facts.h"
#include "json/json.h"
#include <algorithm>
#include <limits>
#include <utility>

namespace sp::messages {
namespace {
bool count_value(json::Value v) { return v.is_uint() || (v.is_int() && v.as_int() >= 0); }
uint64_t number(json::Value v) { return v.is_uint() ? v.as_uint() : static_cast<uint64_t>(v.as_int()); }
bool nonempty(json::Value v) { return v.is_string() && !v.as_string().empty(); }
bool nullable_string(json::Value v) { return !v.valid() || v.is_null() || v.is_string(); }
// A text block's citation: web_search_result_location and search_result_location name a source, the location kinds
// give character, page or block offsets into the cited document.
Citation citation_of(json::Value citation) {
  Citation cited;
  cited.kind = citation.get("type").as_string();
  for (const char* key : {"url", "source"}) if (citation.get(key).is_string() && cited.url.empty()) cited.url = citation.get(key).as_string();
  for (const char* key : {"title", "document_title"}) if (citation.get(key).is_string() && cited.title.empty()) cited.title = citation.get(key).as_string();
  for (const auto& [from, to] : std::initializer_list<std::pair<const char*, const char*>>{
           {"start_char_index", "end_char_index"}, {"start_page_number", "end_page_number"}, {"start_block_index", "end_block_index"}}) {
    if (count_value(citation.get(from)) && !cited.start) cited.start = number(citation.get(from));
    if (count_value(citation.get(to)) && !cited.end) cited.end = number(citation.get(to));
  }
  auto parsed = json::parse(citation.dump());
  if (std::holds_alternative<json::Document>(parsed)) cited.raw = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  return cited;
}
// A server tool's result block is named after the tool: <tool>_tool_result answers a call named <tool>, or one of
// its variants named <tool>_<variant> (tool_search_tool_regex). A tool the service adds needs no SDK release.
std::string_view result_name(std::string_view type) {
  constexpr std::string_view suffix = "_tool_result";
  if (type.size() <= suffix.size() || !type.ends_with(suffix)) return {};
  return type.substr(0, type.size() - suffix.size());
}
bool result_matches(std::string_view type, std::string_view name) {
  const auto expected = result_name(type);
  return !expected.empty() && (expected == name || (name.size() > expected.size() && name.starts_with(expected) && name[expected.size()] == '_'));
}
// Only tool argument objects may retain duplicate keys as InvalidToolCall.
// Validate every other subtree of a rejected-but-syntactically-valid document.
bool unique_envelope(json::Value v, bool root = false, bool block = false) {
  if (v.is_object()) {
    std::set<std::string_view> names;
    for (auto m : v.members()) {
      if (!names.insert(m.key).second) return false;
      if (block && m.key == "input" && v.get("type").is_string() &&
          (v.get("type").as_string() == "tool_use" || v.get("type").as_string() == "server_tool_use")) continue;
      if (root && m.key == "content" && m.value.is_array()) {
        for (auto item : m.value.elements()) if (!unique_envelope(item, false, true)) return false;
      } else if (!unique_envelope(m.value)) return false;
    }
  } else if (v.is_array()) for (auto item : v.elements()) if (!unique_envelope(item)) return false;
  return true;
}
}
Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Mode mode, Accumulator& accumulator,
             std::shared_ptr<const NativeContext> context, SemanticLimits limits)
    : descriptor_(descriptor), mode_(mode), accumulator_(accumulator), context_(std::move(context)),
      context_valid_(context_ && context_->matches_descriptor(descriptor_)), limits_(limits) {
  served::observe(descriptor_, accumulator_, context_, {});
}
bool Codec::emit(const Event& e) { return accumulator_.accept(e, buffered_failure_ ? &*buffered_failure_ : nullptr); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  if (buffered_failure_ && !closed_) return false;
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)}); return false;
}
void Codec::unknown(json::Value v, std::initializer_list<std::string_view> known) {
  for (auto m : v.members()) if (std::find(known.begin(), known.end(), m.key) == known.end()) ++diagnostics_.unknown_properties;
}
std::shared_ptr<const json::Document> Codec::own(json::Value v) {
  auto parsed = json::parse(v.dump(), {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* doc = std::get_if<json::Document>(&parsed)) return std::make_shared<const json::Document>(std::move(*doc));
  fail(ErrorKind::ProtocolCorrupt, reason::messages::retained_json_invalid); return {};
}
bool Codec::buffered(std::string_view body, Close close) {
  if (closed_ || accumulator_.terminal()) return false;
  if (mode_ != Mode::Buffered || body_seen_) return fail(ErrorKind::Misuse, reason::messages::buffered_unexpected);
  body_seen_ = true;
  if (!close.normal) buffered_failure_ = Error{close.error, "abnormal response close"};
  const bool decoded = document(body, {}, false);
  finish(close);
  return decoded && accumulator_.outcome() && std::holds_alternative<Completion>(*accumulator_.outcome());
}
bool Codec::frame(std::string_view event, std::string_view data) {
  if (closed_ || accumulator_.terminal()) return false;
  if (mode_ != Mode::Sse) return fail(ErrorKind::Misuse, reason::messages::stream_frame_unexpected);
  // A declared routing gateway appends one `[DONE]` sentinel after message_stop. Anything
  // else after message_stop, a repeated sentinel, or a sentinel elsewhere stays corrupt.
  if (done_ && !sentinel_ && data == "[DONE]" && (event.empty() || event == "message" || event == "data") && descriptor::openrouter_gateway(descriptor_)) {
    sentinel_ = true; return true;
  }
  return document(data, event, true);
}
bool Codec::document(std::string_view bytes, std::string_view event, bool streaming) {
  const bool named_error = streaming && event == "error";
  if (!named_error && !context_valid_) return fail(ErrorKind::InvalidConfig, reason::messages::context_required);
  if (bytes.size() > limits_.max_content_bytes - std::min(input_bytes_, limits_.max_content_bytes))
    return fail(named_error ? ErrorKind::RemoteFailure : ErrorKind::ResourceLimit, named_error ? reason::messages::remote_error_event : reason::messages::response_byte_limit);
  input_bytes_ += bytes.size();
  auto parsed = json::parse(bytes, {limits_.max_content_bytes, limits_.max_json_depth});
  std::shared_ptr<const json::Document> wire;
  if (auto* e = std::get_if<json::ParseError>(&parsed)) {
    if (!streaming && e->code == json::ParseCode::DuplicateKey && e->context.root().is_object() && unique_envelope(e->context.root(), true))
      wire = std::make_shared<const json::Document>(std::move(e->context));
    else return fail(named_error ? ErrorKind::RemoteFailure : e->code == json::ParseCode::SizeExceeded || e->code == json::ParseCode::DepthExceeded ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt,
                     named_error ? reason::messages::remote_error_event : reason::messages::response_json_invalid);
  } else wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(named_error ? ErrorKind::RemoteFailure : ErrorKind::ProtocolCorrupt, named_error ? reason::messages::remote_error_event : reason::messages::response_object_required);
  json::Value payload_type, root_error, root_delta, root_usage, root_id, root_model, root_role, root_index, root_content_block, root_message;
  json::Value root_context_mgmt, root_container, root_diagnostics, root_input_tx;
  std::size_t root_count = 0;
  for (auto m : root.members()) {
    ++root_count;
    const auto k = m.key;
    if (k == "type") payload_type = m.value;
    else if (k == "error") root_error = m.value;
    else if (k == "delta") root_delta = m.value;
    else if (k == "usage") root_usage = m.value;
    else if (k == "id") root_id = m.value;
    else if (k == "model") root_model = m.value;
    else if (k == "role") root_role = m.value;
    else if (k == "index") root_index = m.value;
    else if (k == "content_block") root_content_block = m.value;
    else if (k == "message") root_message = m.value;
    else if (k == "context_management") root_context_mgmt = m.value;
    else if (k == "container") root_container = m.value;
    else if (k == "diagnostics") root_diagnostics = m.value;
    else if (k == "input_transformations") root_input_tx = m.value;
  }
  std::string wire_type = named_error ? std::string(event)
      : nonempty(payload_type) ? std::string(payload_type.as_string())
      : !streaming ? "messages.buffered" : std::string(event);
  if (named_error) {
    // The classification takes precedence over a failure to retain the document, and carries no code there.
    const Error remote{ErrorKind::RemoteFailure, std::string(reason::messages::remote_error_event.message)};
    if (!accumulator_.accept(RawWire{std::move(wire_type), wire}, &remote)) return false;
    return fail(remote.kind, reason::messages::remote_error_event);
  }
  if (root_error.valid() || (payload_type.is_string() && payload_type.as_string() == "error")) {
    // The classification takes precedence over a failure to retain the document, and carries no code there.
    const Error remote{ErrorKind::RemoteFailure, std::string(reason::messages::remote_error_response.message)};
    if (!accumulator_.accept(RawWire{std::move(wire_type), wire},
                             buffered_failure_ ? &*buffered_failure_ : &remote)) return false;
    return fail(remote.kind, reason::messages::remote_error_response);
  }
  if (!emit(RawWire{std::move(wire_type), wire})) return false;
  if (!payload_type.is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::response_type_required);
  const auto type = payload_type.as_string();
  if (!streaming) return message(root, false);
  if (event != type) return fail(ErrorKind::ProtocolCorrupt, reason::messages::event_type_mismatch);
  if (type == "ping") { diagnostics_.unknown_properties += root_count - 1; return true; }
  if (done_) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stream_event_after_stop);
  if (type == "message_start") {
    diagnostics_.unknown_properties += root_count - (payload_type.valid() ? 1 : 0) - (root_message.valid() ? 1 : 0);
    if (begun_) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_start_duplicate);
    return message(root_message, true);
  }
  if (type != "content_block_start" && type != "content_block_delta" && type != "content_block_stop" && type != "message_delta" && type != "message_stop") return fail(ErrorKind::Unsupported, reason::messages::event_unknown);
  if (!begun_) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stream_event_before_start);
  const bool is_openrouter = descriptor::openrouter_gateway(descriptor_);
  if (root_id.valid() || root_model.valid() || root_role.valid() || is_openrouter) {
    if ((root_id.valid() && !nonempty(root_id)) || (root_model.valid() && !nonempty(root_model)) ||
        (root_role.valid() && (!root_role.is_string() || root_role.as_string() != "assistant")))
      return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_invalid);
    if (begun_ && ((root_id.valid() && root_id.as_string() != generation_) || (root_model.valid() && root_model.as_string() != model_)))
      return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_changed);
    if (is_openrouter) {
      switch (served::observe_upstream(descriptor_, root, upstream_, accumulator_)) {
        case served::UpstreamSeen::Conflict: return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_changed);
        case served::UpstreamSeen::Unusable: ++diagnostics_.unknown_properties; break;
        case served::UpstreamSeen::Fine: break;
      }
    }
  }
  const auto upstream_key = served::upstream_key(descriptor_);
  if (type == "message_delta") {
    // Threshold compaction reports `context_management` beside the delta, not in it.
    unknown(root, {"type", "delta", "usage", "id", "model", "context_management", descriptor_.usage_path().front(), upstream_key});
    if (!all_blocks_closed()) return false;
    message_delta_ = true;
    auto d = root_delta;
    if (!d.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_delta_required);
    unknown(d, {"stop_reason", "stop_sequence", "stop_details", "container", "id", "model", "role", "input_transformations", "context_management", upstream_key});
    if (!identity(d, false) || !metadata(d) || ((root_context_mgmt.valid() || root_container.valid() || root_diagnostics.valid() || root_input_tx.valid()) && !metadata(root)) ||
        !usage(descriptor_.usage_path().size() == 1 && descriptor_.usage_path()[0] == "usage" ? root_usage : usage_at(root), false)) return false;
    return terminal(d);
  }
  if (type == "message_stop") {
    std::size_t known_count = 1 + (root_id.valid() ? 1 : 0) + (root_model.valid() ? 1 : 0);
    if (!upstream_key.empty() && upstream_key != "type" && upstream_key != "id" && upstream_key != "model" && root.get(upstream_key).valid()) ++known_count;
    diagnostics_.unknown_properties += root_count - known_count;
    if (!all_blocks_closed()) return false;
    done_ = true; return true;
  }
  if (message_delta_ || stopped_) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stream_content_after_delta);
  if (!count_value(root_index)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_index_required);
  const auto position = number(root_index);
  if (position >= limits_.max_parts || position >= std::numeric_limits<uint32_t>::max()) return fail(ErrorKind::ResourceLimit, reason::messages::block_index_limit);
  if (type == "content_block_start") {
    std::size_t known_count = 2 + (root_content_block.valid() ? 1 : 0) + (root_id.valid() ? 1 : 0) + (root_model.valid() ? 1 : 0);
    if (!upstream_key.empty() && root.get(upstream_key).valid()) ++known_count;
    diagnostics_.unknown_properties += root_count - known_count;
    return block(root_content_block, position, true);
  }
  if (type == "content_block_delta") {
    std::size_t known_count = 2 + (root_delta.valid() ? 1 : 0) + (root_id.valid() ? 1 : 0) + (root_model.valid() ? 1 : 0);
    if (!upstream_key.empty() && root.get(upstream_key).valid()) ++known_count;
    diagnostics_.unknown_properties += root_count - known_count;
    return delta(root_delta, position);
  }
  std::size_t known_count = 2 + (root_id.valid() ? 1 : 0) + (root_model.valid() ? 1 : 0);
  if (!upstream_key.empty() && root.get(upstream_key).valid()) ++known_count;
  diagnostics_.unknown_properties += root_count - known_count;
  return end_block(position);
}
bool Codec::identity(json::Value v, bool required) {
  auto id = v.get("id"), model = v.get("model"), role = v.get("role");
  if ((required && (!id.valid() || !model.valid() || !role.valid())) ||
      (id.valid() && !nonempty(id)) || (model.valid() && !nonempty(model)) ||
      (role.valid() && (!role.is_string() || role.as_string() != "assistant"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_invalid);
  // Another name than the request never fails a billed response; it is recorded and classified,
  // and an unexplained one withholds replay authority. The name must stay stable, below.
  if (model.valid() && !begun_) served::observe(descriptor_, accumulator_, context_, model.as_string());
  if (begun_ && ((id.valid() && id.as_string() != generation_) || (model.valid() && model.as_string() != model_))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_changed);
  // A gateway names the serving upstream in the message object; the first usable name is kept and another one is a different message.
  switch (served::observe_upstream(descriptor_, v, upstream_, accumulator_)) {
    case served::UpstreamSeen::Conflict: return fail(ErrorKind::ProtocolCorrupt, reason::messages::identity_changed);
    case served::UpstreamSeen::Unusable: ++diagnostics_.unknown_properties; break;
    case served::UpstreamSeen::Fine: break;
  }
  return true;
}
bool Codec::metadata(json::Value v) {
  for (auto key : {"container", "context_management", "diagnostics", "input_transformations"}) {
    auto item = v.get(key);
    if (!item.valid() || item.is_null()) continue;
    const bool array = std::string_view(key) == "input_transformations";
    if (array ? !item.is_array() : !item.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::metadata_invalid);
    if (array && item.size() == 0) continue;
    // The code-execution container (also opened by dynamic filtering in the web tools) and
    // cache diagnostics describe the response; they do not change its content. They stay in
    // the retained raw wire observations. Server-side context edits still change what was answered.
    const std::string_view name(key);
    if (name == "container" || name == "diagnostics") continue;
    // Threshold compaction reports here that it applied no context edit: its summary is a block of the content.
    if (name == "context_management") {
      unknown(item, {"applied_edits"});
      const auto edits = item.get("applied_edits");
      if (!edits.valid() || edits.is_null() || (edits.is_array() && edits.size() == 0)) continue;
      if (!edits.is_array()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::metadata_invalid);
    }
    return fail(ErrorKind::Unsupported, reason::messages::metadata_unsupported);
  }
  return true;
}
bool Codec::message(json::Value v, bool streaming) {
  if (!v.is_object() || !v.get("type").is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_object_required);
  if (v.get("type").as_string() != "message") return fail(ErrorKind::Unsupported, reason::messages::message_type_unknown);
  if (begun_) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_duplicate);
  unknown(v, {"id", "type", "role", "model", "content", "usage", "stop_reason", "stop_sequence", "stop_details", "container", "diagnostics", "context_management", "input_transformations", descriptor_.usage_path().front(), served::upstream_key(descriptor_)});
  if (!identity(v, true) || !metadata(v)) return false;
  auto content = v.get("content");
  if (!content.is_array() || (streaming && content.size())) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_content_invalid);
  if (!usage_at(v).is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_object_required);
  generation_ = v.get("id").as_string(); model_ = v.get("model").as_string();
  if (!emit(Begin{generation_}) || !emit(MessageBegin{{0}, generation_, Role::Assistant, context_})) return false;
  begun_ = true;
  // A buffered body seals each block as it reads it, so a failure-class stop value fails it before any block: the usage
  // is kept, as for any failure, and terminal() refuses the word.
  if (const auto reason = v.get("stop_reason"); !streaming && reason.is_string() && descriptor::failure_stop(reason.as_string()))
    return usage(usage_at(v), true, streaming) && terminal(v, streaming);
  uint64_t index = 0;
  for (auto item : content.elements()) if (!block(item, index++, false)) return false;
  if (!usage(usage_at(v), true, streaming)) return false;
  return terminal(v, streaming);
}
bool Codec::all_blocks_closed() {
  uint64_t expected = 0;
  for (const auto& [index, b] : blocks_) if (index != expected++ || !b.closed) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_lifecycle_incomplete);
  return true;
}
bool Codec::terminal(json::Value v, bool initial) {
  auto reason = v.get("stop_reason"), sequence = v.get("stop_sequence"), details = v.get("stop_details");
  if (!reason.valid() || (!reason.is_null() && !nonempty(reason)) || !nullable_string(sequence) || (details.valid() && !details.is_null() && !details.is_object())) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stop_fields_invalid);
  if (details.is_object()) {
    if (!nonempty(details.get("type")) || !nullable_string(details.get("category")) || !nullable_string(details.get("explanation"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stop_details_invalid);
    if (details.get("type").as_string() != "refusal") return fail(ErrorKind::Unsupported, reason::messages::stop_details_unknown);
  }
  if (initial && (!reason.is_null() || sequence.is_string() || details.is_object())) return fail(ErrorKind::ProtocolCorrupt, reason::messages::message_start_terminal_fields);
  if (reason.is_null()) {
    if (sequence.is_string() || details.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stop_reason_missing);
    return true;
  }
  // A failure-class word (no stop table may list one) fails the call before a stop is emitted.
  if (const auto failure = descriptor::failure_stop_class(reason.as_string())) {
    if (*failure == descriptor::FailureStop::Cancelled) return fail(ErrorKind::Cancelled, reason::messages::stop_cancelled);
    if (*failure == descriptor::FailureStop::Incomplete) return fail(ErrorKind::Unsupported, reason::messages::stop_reason_unsupported);
    return fail(ErrorKind::RemoteFailure, reason::messages::remote_failure_stop);
  }
  StopReason next{table_stop(descriptor_, reason.as_string()), std::string(reason.as_string())};
  if (sequence.is_string()) next.sequence = std::string(sequence.as_string());
  if (details.is_object()) next.details = own(details);
  if ((next.kind == StopKind::StopSequence) != next.sequence.has_value() || (next.details && next.kind != StopKind::Refusal)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stop_metadata_contradiction);
  if (stop_) {
    if (stop_->raw != next.raw || stop_->sequence != next.sequence || bool(stop_->details) != bool(next.details) || (next.details && !json::equal(stop_->details->root(), next.details->root()))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::stop_reason_contradiction);
    return true;
  }
  if (!emit(Stop{next})) return false;
  stop_ = std::move(next); stopped_ = true; return true;
}
bool Codec::caller(json::Value v) {
  if (!v.valid()) return true;
  if (!v.is_object() || !nonempty(v.get("type"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::caller_invalid);
  const auto type = v.get("type").as_string();
  if (type == "direct") {
    if (v.get("tool_id").valid()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::caller_direct_with_id);
    return true;
  }
  // A server tool calling a client tool (programmatic calling) is named by its type, which the policy admits.
  const auto& tools = descriptor_.family_policy().server_tools;
  if (std::none_of(tools.begin(), tools.end(), [&](const auto& fact) { return !fact.client && fact.type == type; }))
    return fail(ErrorKind::Unsupported, reason::messages::caller_type_unknown);
  return nonempty(v.get("tool_id")) || fail(ErrorKind::ProtocolCorrupt, reason::messages::caller_id_required);
}
bool Codec::block(json::Value v, uint64_t index, bool streaming) {
  if (index >= limits_.max_parts || index >= std::numeric_limits<uint32_t>::max() || blocks_.size() >= limits_.max_parts) return fail(ErrorKind::ResourceLimit, reason::messages::block_count_limit);
  if (blocks_.contains(index)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_index_duplicate);
  if (!v.is_object() || !nonempty(v.get("type"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_type_required);
  const auto type = v.get("type").as_string();
  PartKind kind;
  PartHeader header;
  std::string storage;
  std::string_view bytes;
  bool initial_input = false;
  std::vector<Citation> block_citations;
  if (type == "text") {
    kind = PartKind::Text;
    unknown(v, {"type", "text", "citations"});
    if (!v.get("text").is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_text_required);
    // Citations (web_search_result_location, char_location, ...) become citations of the text; the retained wire
    // keeps them as received.
    auto citations = v.get("citations");
    if (citations.valid() && !citations.is_null()) {
      if (!citations.is_array()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_citations_invalid);
      if (citations.size() > limits_.max_parts) return fail(ErrorKind::ResourceLimit, reason::messages::block_citation_limit);
      for (auto citation : citations.elements()) {
        if (!citation.is_object() || !nonempty(citation.get("type"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_citation_invalid);
        block_citations.push_back(citation_of(citation));
      }
    }
    bytes = v.get("text").as_string();
  } else if (type == "thinking") {
    kind = PartKind::Thinking; unknown(v, {"type", "thinking", "signature"});
    if (!v.get("thinking").is_string() || (v.get("signature").valid() && !v.get("signature").is_string())) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_thinking_invalid);
    bytes = v.get("thinking").as_string();
  } else if (type == "redacted_thinking") {
    kind = PartKind::RedactedThinking; unknown(v, {"type", "data"});
    if (!v.get("data").is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_redacted_data_required);
    bytes = v.get("data").as_string();
  } else if (type == "tool_use" || type == "server_tool_use" || type == "mcp_tool_use") {
    kind = PartKind::ToolCall;
    if (!nonempty(v.get("id")) || !nonempty(v.get("name")) || !v.get("input").is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_tool_invalid);
    if (type == "mcp_tool_use" && !nonempty(v.get("server_name"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_mcp_server_missing);
    if (!caller(v.get("caller"))) return false;
    const auto toolset = v.get("toolset_name");
    if (type == "tool_use" && (!nullable_string(toolset) || (toolset.is_string() &&
        (toolset.as_string().empty() || toolset.as_string().size() > 64 ||
         !std::all_of(toolset.as_string().begin(), toolset.as_string().end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
         }))))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_toolset_invalid);
    header.wire_id = v.get("id").as_string(); header.name = v.get("name").as_string(); header.wire_type = type;
    header.tool_kind = type == "tool_use" ? ToolCallKind::ClientExecuted : ToolCallKind::ServerExecuted;
    if (calls_.contains(header.wire_id) || context_->server_tool_name(header.wire_id)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_tool_id_duplicate);
    std::string extras = "{";
    for (auto m : v.members()) if (m.key != "type" && m.key != "id" && m.key != "name" && m.key != "input") {
      if (extras.size() > 1) extras += ',';
      extras += json::quote(m.key); extras += ':'; extras += m.value.dump();
    }
    if (extras.size() > 1) {
      extras += '}'; auto doc = json::parse(extras, {limits_.max_content_bytes, limits_.max_json_depth});
      if (!std::holds_alternative<json::Document>(doc)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_tool_metadata_invalid);
      header.wire_metadata = std::make_shared<const json::Document>(std::move(std::get<json::Document>(doc)));
    }
    // An MCP call is answered by `mcp_tool_result`, so it pairs as a call of the tool `mcp`.
    calls_.emplace(header.wire_id, Call{type == "mcp_tool_use" ? std::string("mcp") : header.name, header.tool_kind, index});
    initial_input = v.get("input").size() != 0;
    if (!streaming || initial_input) { storage = v.get("input").dump(); bytes = storage; }
  } else if (!result_name(type).empty()) {
    kind = PartKind::ServerToolResult;
    if (!nonempty(v.get("tool_use_id"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_server_result_identity_invalid);
    if (!caller(v.get("caller"))) return false;
    header.wire_id = v.get("tool_use_id").as_string(); header.wire_type = type;
    auto call = calls_.find(header.wire_id);
    bool correlated = false;
    if (call != calls_.end()) correlated = call->second.kind == ToolCallKind::ServerExecuted && call->second.index < index && result_matches(type, call->second.name);
    else if (auto name = context_->server_tool_name(header.wire_id)) correlated = result_matches(type, *name);
    if (!correlated || !results_.insert(header.wire_id).second) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_server_result_uncorrelated);
    if (!server_content(type, v.get("content"))) return false;
    storage = v.dump(); bytes = storage;
  } else if (std::any_of(descriptor_.family_policy().response_blocks.begin(), descriptor_.family_policy().response_blocks.end(),
                         [&](const auto& fact) { return fact.type == type; })) {
    // A block the policy keeps whole (`fallback`, `mcp_tool_listing`): retained as captured and replayed in place.
    kind = PartKind::Opaque;
    header.wire_type = type;
    header.wire_metadata = own(v);
    if (!header.wire_metadata) return false;
  } else return fail(ErrorKind::Unsupported, reason::messages::block_type_unsupported);
  Block binding{LocalId{static_cast<uint32_t>(index + 1)}, kind};
  binding.initial_input = initial_input;
  binding.citations = std::move(block_citations);
  if (kind == PartKind::Opaque && streaming) { binding.kept_type = std::string(type); binding.kept_start = header.wire_metadata; }
  if (!emit(PartBegin{{0}, binding.local, kind, std::move(header), index})) return false;
  if (kind != PartKind::Opaque && (kind != PartKind::ToolCall || !streaming || initial_input) && !emit(PartDelta{binding.local, {kind, bytes}})) return false;
  if (kind == PartKind::Thinking && v.get("signature").valid()) {
    if (!emit(PartDelta{binding.local, {kind, v.get("signature").as_string(), DeltaChannel::Signature}})) return false;
    binding.signature_started = !v.get("signature").as_string().empty();
  }
  blocks_.emplace(index, binding);
  return streaming || end_block(index);
}
bool Codec::delta(json::Value v, uint64_t index) {
  auto found = blocks_.find(index);
  if (found == blocks_.end() || found->second.closed) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_block_closed);
  if (!v.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_type_required);
  json::Value delta_type, delta_text, delta_thinking, delta_signature, delta_partial_json, delta_citation;
  std::size_t delta_count = 0;
  for (auto m : v.members()) {
    ++delta_count;
    const auto k = m.key;
    if (k == "type") delta_type = m.value;
    else if (k == "text") delta_text = m.value;
    else if (k == "thinking") delta_thinking = m.value;
    else if (k == "signature") delta_signature = m.value;
    else if (k == "partial_json") delta_partial_json = m.value;
    else if (k == "citation") delta_citation = m.value;
  }
  if (!nonempty(delta_type)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_type_required);
  auto& b = found->second;
  auto type = delta_type.as_string();
  if (b.kind == PartKind::Opaque && !b.kept_type.empty() && type == b.kept_type + "_delta") {
    // A kept block streams as its start, then `<type>_delta` events whose members it takes: a string member is
    // appended to the text so far (a threshold `compaction` block starts with `content: null`), any other value
    // replaces it.
    if (!b.kept_changed)
      for (auto member : b.kept_start->root().members())
        b.kept.push_back({std::string(member.key), member.value.dump(),
                          member.value.is_string() ? std::optional<std::string>(std::string(member.value.as_string())) : std::nullopt});
    for (auto member : v.members()) {
      if (member.key == "type") continue;
      auto kept = std::find_if(b.kept.begin(), b.kept.end(), [&](const KeptMember& m) { return m.key == member.key; });
      if (kept == b.kept.end()) kept = b.kept.insert(b.kept.end(), KeptMember{std::string(member.key), "null", std::nullopt});
      if (member.value.is_string()) {
        if (!kept->text) kept->text.emplace();
        if (member.value.as_string().size() > limits_.max_content_bytes - std::min(kept->text->size(), limits_.max_content_bytes))
          return fail(ErrorKind::ResourceLimit, reason::messages::delta_kept_block_limit);
        kept->text->append(member.value.as_string());
      } else { kept->raw = member.value.dump(); kept->text.reset(); }
    }
    b.kept_changed = true;
    return true;
  }
  json::Value text;
  DeltaChannel channel = DeltaChannel::Content;
  if (type == "text_delta" && b.kind == PartKind::Text) text = delta_text;
  else if (type == "thinking_delta" && b.kind == PartKind::Thinking) {
    if (b.signature_started) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_thinking_after_signature);
    text = delta_thinking;
  } else if (type == "signature_delta" && b.kind == PartKind::Thinking) { text = delta_signature; channel = DeltaChannel::Signature; b.signature_started = true; }
  else if (type == "input_json_delta" && b.kind == PartKind::ToolCall) text = delta_partial_json;
  else if (type == "citations_delta" && b.kind == PartKind::Text) {
    diagnostics_.unknown_properties += delta_count - 1 - (delta_citation.valid() ? 1 : 0);
    const auto citation = delta_citation;
    if (!citation.is_object() || !nonempty(citation.get("type"))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_citation_invalid);
    if (b.citations.size() >= limits_.max_parts) return fail(ErrorKind::ResourceLimit, reason::messages::block_citation_limit);
    b.citations.push_back(citation_of(citation));
    return true;
  }
  else if (type == "citations_delta" || type == "refusal_delta") return fail(ErrorKind::Unsupported, reason::messages::delta_unsupported);
  else if (type == "text_delta" || type == "thinking_delta" || type == "signature_delta" || type == "input_json_delta") return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_kind_mismatch);
  else return fail(ErrorKind::Unsupported, reason::messages::delta_unknown);
  diagnostics_.unknown_properties += delta_count - 1 - (text.valid() ? 1 : 0);
  if (!text.is_string()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_string_required);
  if (b.kind == PartKind::ToolCall && !text.as_string().empty()) {
    if (b.initial_input) return fail(ErrorKind::ProtocolCorrupt, reason::messages::delta_tool_snapshot_mixed);
    b.argument_bytes = true;
  }
  return emit(PartDelta{b.local, {b.kind, text.as_string(), channel}});
}
bool Codec::end_block(uint64_t index) {
  auto found = blocks_.find(index);
  if (found == blocks_.end() || found->second.closed) return fail(ErrorKind::ProtocolCorrupt, reason::messages::block_stop_without_open);
  auto& b = found->second;
  // The empty initial object is not an argument prefix. Supply it only for a call
  // that never received actual JSON bytes (empty delta strings do not count).
  if (mode_ == Mode::Sse && b.kind == PartKind::ToolCall && !b.initial_input && !b.argument_bytes)
    if (!emit(PartDelta{b.local, {b.kind, "{}"}})) return false;
  std::shared_ptr<const json::Document> kept;
  if (b.kept_changed) {
    std::string text = "{";
    for (const auto& member : b.kept) {
      if (text.size() > 1) text += ',';
      text += json::quote(member.key); text += ':'; text += member.text ? json::quote(*member.text) : member.raw;
    }
    text += '}';
    auto parsed = json::parse(text, {limits_.max_content_bytes, limits_.max_json_depth});
    if (!std::holds_alternative<json::Document>(parsed)) return fail(ErrorKind::ResourceLimit, reason::messages::delta_kept_block_limit);
    kept = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  }
  if (!emit(PartSeal{b.local, {}, std::move(kept), b.kind == PartKind::Text ? std::move(b.citations) : std::vector<Citation>{}})) return false;
  b.closed = true; return true;
}
bool Codec::server_content(std::string_view outer, json::Value v) {
  auto corrupt = [&] { return fail(ErrorKind::ProtocolCorrupt, reason::messages::server_result_content_invalid); };
  auto strings = [](json::Value item, std::initializer_list<std::string_view> keys) {
    for (auto key : keys) if (!item.get(key).is_string()) return false;
    return true;
  };
  // An MCP tool's result: a string, or text blocks (which may carry citations).
  if (outer == "mcp_tool_result") {
    if (v.is_string()) return true;
    if (!v.is_array()) return corrupt();
    for (auto item : v.elements()) {
      if (!item.is_object() || !strings(item, {"type", "text"})) return corrupt();
      if (item.get("type").as_string() != "text") ++diagnostics_.unknown_properties;
    }
    return true;
  }
  if (outer == "web_search_tool_result" && v.is_array()) {
    for (auto item : v.elements()) {
      if (!item.is_object() || !strings(item, {"type", "encrypted_content", "title", "url"}) ||
          item.get("type").as_string() != "web_search_result" || !nullable_string(item.get("page_age"))) return corrupt();
    }
    return true;
  }
  if (!v.is_object() || !nonempty(v.get("type"))) return corrupt();
  const auto type = v.get("type").as_string();
  if (type == std::string(outer) + "_error") {
    if (!nonempty(v.get("error_code")) || !nullable_string(v.get("error_message"))) return corrupt();
    return true;
  }
  if (outer == "web_fetch_tool_result" && type == "web_fetch_result") {
    auto doc = v.get("content"), source = doc.get("source"), citations = doc.get("citations");
    if (!strings(v, {"url"}) || !nullable_string(v.get("retrieved_at")) ||
        !doc.is_object() || !strings(doc, {"type"}) || doc.get("type").as_string() != "document" ||
        !nullable_string(doc.get("title")) || !source.is_object() || !strings(source, {"type", "data", "media_type"})) return corrupt();
    if (citations.valid() && !citations.is_null() && (!citations.is_object() || !citations.get("enabled").is_bool())) return corrupt();
    // Another document source stays in the retained block: the answer is not refused for it.
    if (!((source.get("type").as_string() == "base64" && source.get("media_type").as_string() == "application/pdf") ||
          (source.get("type").as_string() == "text" && source.get("media_type").as_string() == "text/plain"))) ++diagnostics_.unknown_properties;
    return true;
  }
  const bool code = outer == "code_execution_tool_result" && (type == "code_execution_result" || type == "encrypted_code_execution_result");
  const bool bash = outer == "bash_code_execution_tool_result" && type == "bash_code_execution_result";
  if (code || bash) {
    auto output = v.get("content"), rc = v.get("return_code");
    if (!output.is_array() || (!rc.is_int() && !rc.is_uint()) || !strings(v, {"stderr"}) ||
        !v.get(type == "encrypted_code_execution_result" ? "encrypted_stdout" : "stdout").is_string()) return corrupt();
    for (auto file : output.elements()) if (!file.is_object() || !strings(file, {"type", "file_id"}) ||
        file.get("type").as_string() != (bash ? "bash_code_execution_output" : "code_execution_output")) return corrupt();
    return true;
  }
  if (outer == "text_editor_code_execution_tool_result") {
    if (type == "text_editor_code_execution_create_result") return v.get("is_file_update").is_bool() || corrupt();
    if (type == "text_editor_code_execution_view_result") {
      if (!strings(v, {"content", "file_type"})) return corrupt();
      const auto file = v.get("file_type").as_string();
      if (file != "text" && file != "image" && file != "pdf") ++diagnostics_.unknown_properties;
      for (auto key : {"num_lines", "start_line", "total_lines"}) {
        auto n = v.get(key); if (n.valid() && !n.is_null() && !count_value(n)) return corrupt();
      }
      return true;
    }
    if (type == "text_editor_code_execution_str_replace_result") {
      auto lines = v.get("lines");
      if (lines.valid() && !lines.is_null()) {
        if (!lines.is_array()) return corrupt();
        for (auto line : lines.elements()) if (!line.is_string()) return corrupt();
      }
      for (auto key : {"new_lines", "new_start", "old_lines", "old_start"}) {
        auto n = v.get(key); if (n.valid() && !n.is_null() && !count_value(n)) return corrupt();
      }
      return true;
    }
  }
  if (outer == "tool_search_tool_result" && type == "tool_search_tool_search_result") {
    auto refs = v.get("tool_references");
    if (!refs.is_array()) return corrupt();
    for (auto ref : refs.elements()) if (!ref.is_object() || !nonempty(ref.get("tool_name")) ||
        !ref.get("type").is_string() || ref.get("type").as_string() != "tool_reference") return corrupt();
    return true;
  }
  // A result shape the SDK does not know (a new tool, or a new kind of result) stays whole in the retained block and
  // is counted as unknown; the billed answer is not refused for it.
  ++diagnostics_.unknown_properties;
  return true;
}
void Codec::conflict(std::string_view key, std::string_view detail) {
  usage_.quality = UsageQuality::Inconsistent;
  for (const auto& c : usage_.conflicts) if (c.counter == key && c.detail == detail) return;
  usage_.conflicts.push_back({std::string(key), std::string(detail)});
}
bool Codec::counter(json::Value v, std::optional<Count>& target, std::string_view key, bool nullable) {
  if (!v.valid() || (nullable && v.is_null())) return true;
  if (!count_value(v)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_counter_invalid);
  const auto n = number(v);
  if (target && n < target->value) conflict(key, "cumulative counter regressed");
  else target = Count{n, Evidence::Reported};
  return true;
}
bool Codec::usage_leaves(json::Value value, const std::string& prefix) {
  // Iteration subusage and provider-specific counters stay separately addressed;
  // they are never added to the authoritative aggregate counters.
  if (value.is_null()) return true;
  if (value.is_object()) {
    for (auto member : value.members()) if (!usage_leaves(member.value, prefix + "." + std::string(member.key))) return false;
    return true;
  }
  if (value.is_array()) {
    size_t index = 0;
    for (auto item : value.elements()) if (!usage_leaves(item, prefix + "." + std::to_string(index++))) return false;
    return true;
  }
  // Labels of an iteration (its type, the advisor's model) are not counters.
  if (value.is_string() && (prefix.ends_with(".type") || prefix.ends_with(".model") || prefix.ends_with(".service_tier") ||
                            prefix.ends_with(".inference_geo") || prefix.ends_with(".speed"))) return true;
  if (!count_value(value)) { ++diagnostics_.unknown_properties; return true; }
  std::optional<Count> count;
  auto found = usage_.extra.find(prefix);
  if (found != usage_.extra.end()) count = found->second;
  if (!counter(value, count, prefix)) return false;
  if (count) usage_.extra[prefix] = *count;
  return true;
}
json::Value Codec::usage_at(json::Value root) const {
  for (const auto& member : descriptor_.usage_path()) {
    if (!root.is_object()) return {};
    root = root.get(member);
  }
  return root;
}
bool Codec::usage(json::Value v, bool initial, bool placeholder_output) {
  if (!v.is_object() || !v.get("output_tokens").valid() || (initial && !v.get("input_tokens").valid())) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_counters_missing);
  usage_.stage = UsageStage::Partial;
  // A compaction iteration summarized the conversation inside this request: message_start counted the input before
  // it, and the top-level counters that follow count what remained. They replace the earlier ones.
  const auto iterations = v.get("iterations");
  bool compacted = false;
  if (iterations.is_array())
    for (auto item : iterations.elements())
      compacted = compacted || (item.is_object() && item.get("type").is_string() && item.get("type").as_string() == "compaction");
  if (compacted && !initial) { usage_.input_uncached.reset(); usage_.cache_read.reset(); usage_.cache_write.reset(); }
  // The streaming message_start reports a placeholder output count (the first token, often none), not the count so
  // far. It is validated and remembered, so a later cumulative count below it is still a conflict, but
  // it is no evidence of the output until message_delta reports the cumulative count: a stream cut
  // before that has input evidence and no output evidence, which is not the same as zero output.
  std::optional<Count> started;
  if (!counter(v.get("input_tokens"), usage_.input_uncached, "input_tokens", !initial) ||
      !counter(v.get("output_tokens"), placeholder_output ? started : usage_.output_total, "output_tokens") ||
      !counter(v.get("cache_read_input_tokens"), usage_.cache_read, "cache_read_input_tokens", true) ||
      !counter(v.get("cache_creation_input_tokens"), usage_.cache_write, "cache_creation_input_tokens", true)) return false;
  if (placeholder_output && started) started_output_ = started->value;
  else if (started_output_ && usage_.output_total && usage_.output_total->value < *started_output_) {
    conflict("output_tokens", "cumulative counter regressed");
    usage_.output_total = Count{*started_output_, Evidence::Reported};
  }
  for (auto key : {"cache_creation", "server_tool_use", "output_tokens_details"}) {
    auto detail = v.get(key);
    if (!detail.valid() || detail.is_null()) continue;
    if (!detail.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_details_invalid);
    for (auto member : detail.members()) {
      if (std::string_view(key) == "output_tokens_details" && member.key == "thinking_tokens") {
        if (!counter(member.value, usage_.reasoning, "thinking_tokens")) return false;
      } else {
        const bool known =
            (std::string_view(key) == "cache_creation" && (member.key == "ephemeral_5m_input_tokens" || member.key == "ephemeral_1h_input_tokens")) ||
            (std::string_view(key) == "server_tool_use" && (member.key == "web_search_requests" || member.key == "web_fetch_requests"));
        if (!known) {
          ++diagnostics_.unknown_properties;
          if (!count_value(member.value)) continue;
        }
        const std::string address = std::string(key) + "." + std::string(member.key);
        std::optional<Count> count;
        auto found = usage_.extra.find(address);
        if (found != usage_.extra.end()) count = found->second;
        if (!counter(member.value, count, address)) return false;
        if (count) usage_.extra[address] = *count;
      }
    }
  }
  if (iterations.valid() && !iterations.is_null()) {
    if (!iterations.is_array()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_iterations_invalid);
    // Compaction iterations are billed beside the top-level counters, which leave them out. Their sums are kept
    // as compaction.<counter> for pricing.
    std::map<std::string, std::uint64_t, std::less<>> compaction;
    for (auto iteration : iterations.elements()) {
      if (!iteration.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_iteration_invalid);
      const bool summary = iteration.get("type").is_string() && iteration.get("type").as_string() == "compaction";
      for (auto key : {"input_tokens", "output_tokens", "cache_read_input_tokens", "cache_creation_input_tokens"}) {
        auto n = iteration.get(key);
        if (n.valid() && !n.is_null() && !count_value(n)) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_iteration_counter_invalid);
        if (!summary || !n.valid() || n.is_null()) continue;
        auto& total = compaction[key];
        if (number(n) > std::numeric_limits<uint64_t>::max() - total) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_sum_overflow);
        total += number(n);
      }
    }
    if (!usage_leaves(iterations, "iterations")) return false;
    for (const auto& [key, total] : compaction) {
      const auto address = "compaction." + key;
      auto found = usage_.extra.find(address);
      if (found != usage_.extra.end() && total < found->second.value) conflict(address, "cumulative counter regressed");
      else usage_.extra[address] = Count{total, Evidence::Derived};
    }
  }
  for (auto key : {"service_tier", "inference_geo", "speed"}) if (!nullable_string(v.get(key))) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_metadata_invalid);
  // Monetary members are typed provider cost, never token leaves or unknown counters.
  usage_.provider_cost = codecs::provider_cost(v, descriptor_);
  unknown(v, {"input_tokens", "output_tokens", "cache_read_input_tokens", "cache_creation_input_tokens", "cache_creation", "server_tool_use", "output_tokens_details", "iterations", "service_tier", "inference_geo", "speed", "cost", "cost_details", "is_byok"});
  auto sum = [&](uint64_t a, uint64_t b, uint64_t& out) {
    if (b > std::numeric_limits<uint64_t>::max() - a) return fail(ErrorKind::ProtocolCorrupt, reason::messages::usage_sum_overflow);
    out = a + b; return true;
  };
  if (usage_.input_uncached && usage_.cache_read && usage_.cache_write) {
    uint64_t total;
    if (!sum(usage_.input_uncached->value, usage_.cache_read->value, total) || !sum(total, usage_.cache_write->value, total)) return false;
    usage_.input_total = Count{total, Evidence::Derived};
  }
  if (usage_.input_total && usage_.output_total) {
    uint64_t total;
    if (!sum(usage_.input_total->value, usage_.output_total->value, total)) return false;
    usage_.total = Count{total, Evidence::Derived};
  }
  if (usage_.reasoning && usage_.output_total && usage_.reasoning->value > usage_.output_total->value) conflict("reasoning", "reasoning subset exceeds output total");
  const auto five = usage_.extra.find("cache_creation.ephemeral_5m_input_tokens");
  const auto hour = usage_.extra.find("cache_creation.ephemeral_1h_input_tokens");
  if (five != usage_.extra.end() && hour != usage_.extra.end() && usage_.cache_write) {
    uint64_t total;
    if (!sum(five->second.value, hour->second.value, total)) return false;
    if (total != usage_.cache_write->value) conflict("cache_write", "cache creation detail differs from aggregate");
  }
  return emit(UsageUpdate{usage_});
}
void Codec::finish(Close close) {
  if (closed_ || accumulator_.terminal()) { closed_ = true; return; }
  closed_ = true;
  if (!close.normal) { fail(close.error, reason::transport::response_close); return; }
  if (!begun_ || !stopped_ || (mode_ == Mode::Sse && !done_)) { fail(ErrorKind::Truncated, reason::messages::terminal_missing); return; }
  if (!all_blocks_closed() || !emit(MessageSeal{{0}})) return;
  emit(Commit{mode_ == Mode::Sse ? "messages.stop_reason+message_stop+normal_close" : "messages.stop_reason+normal_close"});
}
std::variant<Usage, Error> decode_usage(const descriptor::ValidatedDescriptor& descriptor, std::string_view usage_json) {
  const auto required = [] {
    Error error = reason::error(ErrorKind::ProtocolCorrupt, reason::messages::usage_object_required);
    return error;
  };
  if (descriptor.family() != "anthropic.messages") {
    Error error = reason::error(ErrorKind::Misuse, reason::messages::usage_wrong_family);
    return error;
  }
  const auto& resources = descriptor.policy()->resources();
  auto parsed = json::parse(usage_json, {resources.json_bytes, resources.json_depth});
  auto* document = std::get_if<json::Document>(&parsed);
  if (!document || !document->root().is_object()) return required();
  // The object sits where the descriptor says a response keeps it.
  std::string nested(usage_json);
  const auto& path = descriptor.usage_path();
  for (auto member = path.rbegin(); member != path.rend(); ++member) nested = "{" + json::quote(*member) + ":" + nested + "}";
  const std::string body = nested.substr(0, nested.size() - 1) +
      R"(,"type":"message","id":"usage","role":"assistant","model":"usage","content":[],"stop_reason":"end_turn","stop_sequence":null})";
  // The codec reads a response against the request's context, so a minimal request supplies one.
  Request request;
  request.model = "usage";
  request.account_scope = "usage";
  request.messages.push_back(Message::user_text("."));
  auto encoded = encode(descriptor, request, false);
  if (auto* failure = std::get_if<Error>(&encoded)) return std::move(*failure);
  const SemanticLimits limits;
  Accumulator accumulator(limits);
  Codec codec(descriptor, Mode::Buffered, accumulator, std::get<EncodedRequest>(encoded).context, limits);
  codec.buffered(body, Close{});
  const auto& outcome = accumulator.outcome();
  if (const auto* completion = outcome ? std::get_if<Completion>(&*outcome) : nullptr) return completion->usage;
  if (const auto* failure = outcome ? std::get_if<Failure>(&*outcome) : nullptr) return failure->error;
  return required();
}
} // namespace sp::messages
