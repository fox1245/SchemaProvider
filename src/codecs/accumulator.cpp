#include "codecs/accumulator.h"
#include "codecs/reason.h"
#include "core/interface_contract.h"
#include "core/native.h"
#include "json/json.h"
#include <algorithm>
#include <utility>
#include <limits>

std::uint32_t sp::codec_interface_revision() noexcept { return 7; }
namespace sp {
namespace {
bool incomplete(std::string_view s) {
  size_t depth = 0; bool quoted = false, escaped = false;
  for (char c : s) {
    if (quoted) { if (escaped) escaped = false; else if (c == '\\') escaped = true; else if (c == '"') quoted = false; }
    else if (c == '"') quoted = true;
    else if (c == '{' || c == '[') ++depth;
    else if (c == '}' || c == ']') { if (!depth) return false; --depth; }
  }
  return quoted || depth != 0;
}
bool metadata_size(json::Value value, size_t depth, size_t maximum, size_t max_depth, size_t& size) {
  auto claim = [&](size_t bytes) {
    if (bytes > maximum - std::min(size, maximum)) return false;
    size += bytes; return true;
  };
  if (depth > max_depth || !value.valid() || !claim(8)) return false;
  if (value.is_string()) return claim(value.as_string().size());
  if (value.is_object()) for (auto member : value.members())
    if (!claim(member.key.size()) || !metadata_size(member.value, depth + 1, maximum, max_depth, size)) return false;
  if (value.is_array()) for (auto element : value.elements())
    if (!metadata_size(element, depth + 1, maximum, max_depth, size)) return false;
  return true;
}
bool reasoning_metadata(json::Value value, std::string_view id) {
  if (!value.is_object() || value.get("type").as_string() != "reasoning" ||
      !value.get("id").is_string() || value.get("id").as_string() != id) return false;
  auto strings = [](json::Value values, std::string_view type) {
    if (!values.is_array()) return false;
    for (auto item : values.elements())
      if (!item.is_object() || item.get("type").as_string() != type || !item.get("text").is_string()) return false;
    return true;
  };
  if (!strings(value.get("summary"), "summary_text")) return false;
  const auto content = value.get("content"), encrypted = value.get("encrypted_content"), status = value.get("status");
  return (!content.valid() || strings(content, "reasoning_text")) &&
      (!encrypted.valid() || encrypted.is_null() || encrypted.is_string()) &&
      (!status.valid() || status.is_null() || status.is_string());
}
// A text part opens with whatever string the wire carries, and every family has wires that open it with
// an empty one. The part is applied as usual, so it exists and seals as an empty Text exactly as in a
// buffered response, but an empty delta says nothing and is not shown to the sink.
bool empty_text_delta(const Event& event) {
  const auto* delta = std::get_if<PartDelta>(&event);
  return delta && delta->payload.kind == PartKind::Text && delta->payload.channel == DeltaChannel::Content &&
         delta->payload.bytes.empty();
}
std::size_t add_size(std::size_t a, std::size_t b) {
  return b > std::numeric_limits<std::size_t>::max() - a ? std::numeric_limits<std::size_t>::max() : a + b;
}
std::size_t multiply_size(std::size_t a, std::size_t b) {
  return a && b > std::numeric_limits<std::size_t>::max() / a ? std::numeric_limits<std::size_t>::max() : a * b;
}
std::size_t raw_retention_limit(std::size_t source_bytes) {
  // A valid raw stream document carries at least {"type":"x"}. One additional
  // malformed terminal observation may precede protocol rejection.
  const auto records = source_bytes / std::string_view("{\"type\":\"x\"}").size() + 1;
  const auto fixed = add_size(json::retained_size_bound(0), 2 * sizeof(RawWire) + sizeof(std::shared_ptr<const json::Document>));
  return add_size(add_size(json::retained_size_bound(source_bytes), multiply_size(records, fixed)),
                  multiply_size(source_bytes, 2));
}
}
Accumulator::Accumulator(SemanticLimits limits, Sink sink, std::size_t source_bytes_limit)
    : limits_(limits), sink_(std::move(sink)), raw_bytes_limit_(raw_retention_limit(source_bytes_limit)) {}
bool Accumulator::accept(const Event& event, const Error* failure_override) {
  if (terminal()) return false;
  failure_override_ = failure_override;
  const bool ok = std::visit([this](const auto& e) { return apply(e); }, event);
  failure_override_ = nullptr;
  if (ok && sink_) {
    if (const auto* stop = std::get_if<Stop>(&event); stop && stop->reason.kind != stop_->kind)
      sink_(Event{Stop{*stop_}});
    else if (!empty_text_delta(event)) sink_(event);
  }
  return ok;
}
bool Accumulator::reject(ErrorKind kind, const reason::Reason& message) {
  Error error = reason::error(kind, message);
  Fail e{failure_override_ ? *failure_override_ : std::move(error)};
  apply(e);
  if (sink_) sink_(Event{e});
  return false;
}
bool Accumulator::apply(const Begin&) {
  if (state_ != State::Created) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::begin_duplicate);
  state_ = State::Receiving; return true;
}
bool Accumulator::apply(const MessageBegin& e) {
  if (state_ != State::Receiving || messages_.contains(e.message.value)) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::message_begin_invalid);
  if (messages_.size() >= limits_.max_parts) return reject(ErrorKind::ResourceLimit, reason::accumulator::message_limit);
  messages_.emplace(e.message.value, MessageCursor{Message{e.vendor_id.value_or(""), e.role, {}}, false, e.native_context, {}});
  return true;
}
bool Accumulator::apply(const PartBegin& e) {
  auto m = messages_.find(e.message.value);
  if (state_ != State::Receiving || m == messages_.end() || m->second.sealed || parts_.contains(e.part.value)) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_begin_invalid);
  if (parts_.size() >= limits_.max_parts) return reject(ErrorKind::ResourceLimit, reason::accumulator::part_limit);
  if (m->second.parts_by_order.contains(e.order)) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_order_duplicate);
  const size_t remaining = limits_.max_content_bytes - std::min(content_bytes_, limits_.max_content_bytes);
  size_t header_bytes = 0;
  auto count_header = [&](size_t bytes) {
    if (bytes > remaining - header_bytes) return false;
    header_bytes += bytes; return true;
  };
  if (!count_header(e.header.wire_id.size()) || !count_header(e.header.name.size()) || !count_header(e.header.wire_type.size()))
    return reject(ErrorKind::ResourceLimit, reason::accumulator::part_header_limit);
  if (e.kind == PartKind::Media) {
    const auto& media = e.header.media;
    if (static_cast<unsigned>(media.kind) >= media_kind_count ||
        static_cast<unsigned>(media.source) > static_cast<unsigned>(MediaSource::File))
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::media_header_invalid);
    if (media.data) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::media_header_payload);
    if ((!media.mime.empty() && !mime_syntax(media.mime)) ||
        (media.source == MediaSource::Inline ? !media.reference.empty() : media.reference.empty()))
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::media_description_invalid);
    if (!count_header(media.mime.size()) || !count_header(media.reference.size()) || !count_header(media.name.size()) ||
        !count_header(media.id.size()) || !count_header(media.transcript.size()))
      return reject(ErrorKind::ResourceLimit, reason::accumulator::part_header_limit);
  }
  if (e.header.wire_metadata) {
    const auto root = e.header.wire_metadata->root();
    if (!root.is_object()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_metadata_object_required);
    // Metadata arrives as one bounded immutable object, never as argument fragments.
    auto count_value = [&](auto&& self, json::Value value, size_t depth) -> bool {
      if (depth > limits_.max_json_depth || !count_header(8)) return false;
      if (value.is_string()) return count_header(value.as_string().size());
      if (value.is_object()) for (auto member : value.members())
        if (!count_header(member.key.size()) || !self(self, member.value, depth + 1)) return false;
      if (value.is_array()) for (auto element : value.elements()) if (!self(self, element, depth + 1)) return false;
      return true;
    };
    if (!count_value(count_value, root, 0)) return reject(ErrorKind::ResourceLimit, reason::accumulator::part_metadata_limit);
  }
  content_bytes_ += header_bytes;
  Cursor cursor{e.kind, {e.header.wire_id, e.header.name, e.header.tool_kind, e.header.wire_type, e.header.wire_metadata}, {}, {},
      m->second.native_context && m->second.native_context->family() == "google.generate", false, {}};
  if (e.kind == PartKind::Media) cursor.value.emplace(e.header.media);
  parts_.emplace(e.part.value, std::move(cursor));
  m->second.parts_by_order.emplace(e.order, e.part.value);
  return true;
}
bool Accumulator::apply(const PartDelta& e) {
  auto p = parts_.find(e.part.value);
  if (state_ != State::Receiving || p == parts_.end() || p->second.sealed || p->second.kind != e.payload.kind) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_delta_invalid);
  auto& c = p->second;
  if (e.payload.channel != DeltaChannel::Content && e.payload.channel != DeltaChannel::Signature)
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_delta_channel_invalid);
  if (e.payload.channel == DeltaChannel::Signature && c.kind != PartKind::Thinking)
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_signature_misplaced);
  if (e.payload.bytes.size() > limits_.max_content_bytes - std::min(content_bytes_, limits_.max_content_bytes) || (c.kind == PartKind::ToolCall && e.payload.bytes.size() > limits_.max_tool_bytes - std::min(c.bytes.size(), limits_.max_tool_bytes))) return reject(ErrorKind::ResourceLimit, reason::accumulator::part_content_limit);
  if (e.payload.channel == DeltaChannel::Signature) {
    if (!c.signature) c.signature.emplace();
    c.signature->append(e.payload.bytes);
  } else c.bytes.append(e.payload.bytes);
  content_bytes_ += e.payload.bytes.size(); return true;
}
bool Accumulator::apply(const PartSeal& e) {
  auto p = parts_.find(e.part.value);
  if ((state_ != State::Receiving && state_ != State::Draining) || p == parts_.end()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_seal_invalid);
  auto& c = p->second;
  if (!e.citations.empty()) {
    if (c.kind != PartKind::Text) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::citations_not_text);
    if (!c.sealed) c.citations = e.citations;
  }
  if (e.wire_metadata) {
    const auto metadata = e.wire_metadata->root();
    if (!metadata.is_object() ||
        (c.kind != PartKind::Reasoning && c.kind != PartKind::Opaque && c.kind != PartKind::ToolCall &&
         c.kind != PartKind::Thought && !(c.google_part && (c.kind == PartKind::Text || c.kind == PartKind::Thinking))))
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_native_metadata_invalid);
    if (c.sealed) {
      if (!c.header.wire_metadata || !json::equal(c.header.wire_metadata->root(), metadata))
        return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_native_snapshot_contradiction);
    } else {
      size_t bytes = 0;
      if (!metadata_size(metadata, 0, limits_.max_content_bytes - std::min(content_bytes_, limits_.max_content_bytes),
                         limits_.max_json_depth, bytes))
        return reject(ErrorKind::ResourceLimit, reason::accumulator::part_native_metadata_limit);
      content_bytes_ += bytes;
      c.header.wire_metadata = e.wire_metadata;
    }
  }
  if (!c.sealed && c.kind == PartKind::Reasoning) {
    if (!c.header.wire_metadata || !reasoning_metadata(c.header.wire_metadata->root(), c.header.wire_id))
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::reasoning_item_invalid);
    std::string_view prefix(c.bytes);
    for (auto item : c.header.wire_metadata->root().get("summary").elements()) {
      const auto text = item.get("text").as_string();
      const auto size = std::min(prefix.size(), text.size());
      if (prefix.substr(0, size) != text.substr(0, size))
        return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::reasoning_summary_contradiction);
      prefix.remove_prefix(size);
    }
    if (!prefix.empty()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::reasoning_summary_incomplete);
  }
  if (!c.sealed && c.kind == PartKind::Thought) {
    if (!c.header.wire_metadata || c.header.wire_metadata->root().get("type").as_string() != "thought")
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_step_invalid);
    const auto metadata = c.header.wire_metadata->root();
    const auto signature = metadata.get("signature"), summary = metadata.get("summary");
    if ((signature.valid() && !signature.is_null() && !signature.is_string()) ||
        (summary.valid() && !summary.is_null() && !summary.is_array()))
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_fields_invalid);
    std::string_view prefix(c.bytes);
    for (auto item : summary.elements()) {
      if (!item.is_object() || !item.get("type").is_string())
        return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_summary_content_invalid);
      if (item.get("type").as_string() == "image") {
        const auto data = item.get("data"), uri = item.get("uri"), mime = item.get("mime_type");
        const bool inline_data = data.valid() && !data.is_null(), location = uri.valid() && !uri.is_null();
        if (inline_data == location ||
            (mime.valid() && !mime.is_null() && (!mime.is_string() || !mime_syntax(mime.as_string()))) ||
            (inline_data ? !data.is_string() || !canonical_base64(data.as_string())
                         : !uri.is_string() || !reference_syntax(uri.as_string())))
          return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_image_invalid);
        continue;
      }
      if (item.get("type").as_string() != "text" || !item.get("text").is_string())
        return reject(ErrorKind::Unsupported, reason::accumulator::thought_summary_unsupported);
      const auto text = item.get("text").as_string();
      const auto size = std::min(prefix.size(), text.size());
      if (prefix.substr(0, size) != text.substr(0, size))
        return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_summary_contradiction);
      prefix.remove_prefix(size);
    }
    if (!prefix.empty()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::thought_summary_incomplete);
  }
  if (!c.sealed && c.kind == PartKind::Opaque) {
    if (!c.header.wire_metadata) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::opaque_metadata_missing);
    const auto metadata = c.header.wire_metadata->root();
    if (c.google_part) {
      if (metadata.get("type").valid() || (c.header.wire_type != "empty" && !metadata.get(c.header.wire_type).is_object()))
        return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::opaque_google_invalid);
    } else if (metadata.get("type").as_string() != c.header.wire_type)
      return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::opaque_metadata_invalid);
  }
  if (c.sealed) {
    if (!e.snapshot) return true;
    if (e.snapshot->size() > limits_.max_content_bytes ||
        (c.kind == PartKind::ToolCall && e.snapshot->size() > limits_.max_tool_bytes))
      return reject(ErrorKind::ResourceLimit, reason::accumulator::part_snapshot_limit);
    bool equal = false;
    if (const auto* text = std::get_if<Text>(&*c.value)) equal = text->value == *e.snapshot;
    else if (const auto* refusal = std::get_if<Refusal>(&*c.value)) equal = refusal->text == *e.snapshot;
    else if (const auto* thinking = std::get_if<Thinking>(&*c.value)) equal = thinking->text == *e.snapshot;
    else if (const auto* redacted = std::get_if<RedactedThinking>(&*c.value)) equal = redacted->data == *e.snapshot;
    else if (const auto* media = std::get_if<Media>(&*c.value)) equal = media->data && *media->data == *e.snapshot;
    else if (const auto* result = std::get_if<ServerToolResult>(&*c.value)) {
      auto snapshot = json::parse(*e.snapshot, {limits_.max_content_bytes, limits_.max_json_depth});
      if (const auto* document = std::get_if<json::Document>(&snapshot))
        equal = result->content && json::equal(result->content->root(), document->root());
    }
    else if (const auto* invalid = std::get_if<InvalidToolCall>(&*c.value)) equal = invalid->raw_fragment == *e.snapshot;
    else if (const auto* tool = std::get_if<ToolCall>(&*c.value)) {
      auto snapshot = json::parse(*e.snapshot, {limits_.max_tool_bytes, limits_.max_json_depth});
      if (const auto* document = std::get_if<json::Document>(&snapshot))
        equal = json::equal(tool->input->root(), document->root());
    }
    return equal || reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_sealed_contradiction);
  }
  if (e.snapshot) {
    if (!e.snapshot->starts_with(c.bytes)) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_snapshot_contradiction);
    const auto extra = e.snapshot->size() - c.bytes.size();
    if (extra > limits_.max_content_bytes - std::min(content_bytes_, limits_.max_content_bytes) || (c.kind == PartKind::ToolCall && e.snapshot->size() > limits_.max_tool_bytes)) return reject(ErrorKind::ResourceLimit, reason::accumulator::part_snapshot_limit);
    c.bytes.assign(*e.snapshot); content_bytes_ += extra;
  }
  if (c.kind == PartKind::Media && (std::get<Media>(*c.value).source == MediaSource::Inline ? !canonical_base64(c.bytes) : !c.bytes.empty()))
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::media_payload_invalid);
  c.value = seal_value(c, false); c.sealed = true;
  if (const auto* result = std::get_if<ServerToolResult>(&*c.value); result && !result->content)
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::part_server_result_invalid);
  return true;
}
Part Accumulator::seal_value(Cursor& c, bool partial) {
  if (c.kind == PartKind::Text) return Text{std::move(c.bytes), std::move(c.citations)};
  if (c.kind == PartKind::Refusal) return Refusal{std::move(c.bytes), {}};
  if (c.kind == PartKind::Thinking) return Thinking{std::move(c.bytes), std::move(c.signature)};
  if (c.kind == PartKind::RedactedThinking) return RedactedThinking{std::move(c.bytes)};
  if (c.kind == PartKind::Media) {
    // A truncated inline payload is never exposed as media: partial output keeps the description only.
    std::shared_ptr<const std::string> payload;
    if (std::get<Media>(*c.value).source == MediaSource::Inline && !partial)
      payload = std::make_shared<const std::string>(std::move(c.bytes));
    Media media = std::move(std::get<Media>(*c.value));
    media.data = std::move(payload);
    return media;
  }
  if (c.kind == PartKind::Reasoning) {
    Reasoning result;
    result.id = c.header.wire_id;
    if (!c.header.wire_metadata) {
      if (!c.bytes.empty()) result.summary.push_back(std::move(c.bytes));
      return result;
    }
    const auto item = c.header.wire_metadata->root();
    result.summary.reserve(item.get("summary").size());
    for (auto value : item.get("summary").elements()) result.summary.emplace_back(value.get("text").as_string());
    result.content.reserve(item.get("content").size());
    for (auto value : item.get("content").elements()) result.content.emplace_back(value.get("text").as_string());
    if (item.get("encrypted_content").is_string()) result.encrypted_content = item.get("encrypted_content").as_string();
    if (item.get("status").is_string()) result.status = item.get("status").as_string();
    std::string{}.swap(c.bytes);
    return result;
  }
  if (c.kind == PartKind::Thought) {
    Thought result;
    if (!c.header.wire_metadata) {
      if (!c.bytes.empty()) result.summary.push_back(std::move(c.bytes));
      return result;
    }
    const auto item = c.header.wire_metadata->root();
    result.summary.reserve(item.get("summary").size());
    for (auto value : item.get("summary").elements())
      if (value.get("type").as_string() == "text") result.summary.emplace_back(value.get("text").as_string());
    if (item.get("signature").is_string()) result.signature = item.get("signature").as_string();
    std::string{}.swap(c.bytes);
    return result;
  }
  if (c.kind == PartKind::Opaque) return Opaque{c.header.wire_type, c.header.wire_metadata};
  if (c.kind == PartKind::ServerToolResult) {
    auto parsed = json::parse(c.bytes, {limits_.max_content_bytes, limits_.max_json_depth});
    std::shared_ptr<const json::Document> content;
    if (auto* doc = std::get_if<json::Document>(&parsed); doc && doc->root().is_object()) {
      // Messages names the call `tool_use_id`; Interactions names it `call_id`. A Gemini part holds the result in
      // its data member, whose optional `id` names the call.
      const auto type = doc->root().get("type");
      const auto id = doc->root().get("tool_use_id").valid() ? doc->root().get("tool_use_id") : doc->root().get("call_id");
      const auto data = doc->root().get(c.header.wire_type), data_id = data.get("id");
      if (c.google_part ? data.is_object() && !type.valid() && (!data_id.valid() || (data_id.is_string() && data_id.as_string() == c.header.wire_id))
                        : type.is_string() && id.is_string() && type.as_string() == c.header.wire_type && id.as_string() == c.header.wire_id)
        content = std::make_shared<const json::Document>(std::move(*doc));
    }
    if (content) std::string{}.swap(c.bytes);
    return ServerToolResult{c.header.wire_id, c.header.wire_type, std::move(content)};
  }
  auto invalid = [&](InvalidReason reason) -> Part { return InvalidToolCall{c.header.wire_id, c.header.name, c.header.tool_kind, std::move(c.bytes), reason, c.header.wire_type, c.header.wire_metadata}; };
  const auto is_responses_call = [](std::string_view t) {
    return t == "function_call" || t == "custom_tool_call" || t == "apply_patch_call" ||
           t == "shell_call" || t == "tool_search_call" || t == "computer_call" ||
           t == "video_metadata_call" || t == "video_read_call";
  };
  if (partial || (is_responses_call(c.header.wire_type) && c.header.wire_metadata &&
      c.header.wire_metadata->root().get("status").is_string() &&
      c.header.wire_metadata->root().get("status").as_string() == "incomplete"))
    return invalid(InvalidReason::Truncated);
  if (c.header.wire_type == "functionCall" && stop_ &&
      stop_->kind != StopKind::EndTurn && stop_->kind != StopKind::ToolUse)
    return invalid(stop_->kind == StopKind::MaxTokens ? InvalidReason::Truncated : InvalidReason::Other);
  if (c.bytes.empty()) return invalid(InvalidReason::Empty);
  auto parsed = json::parse(c.bytes, {limits_.max_tool_bytes, limits_.max_json_depth});
  if (auto* error = std::get_if<json::ParseError>(&parsed)) {
    InvalidReason reason = InvalidReason::NotJson;
    if (error->code == json::ParseCode::DuplicateKey) reason = InvalidReason::DuplicateKey;
    else if (error->code == json::ParseCode::DepthExceeded) reason = InvalidReason::DepthExceeded;
    else if (error->code == json::ParseCode::Syntax && stop_ && stop_->kind == StopKind::MaxTokens && incomplete(c.bytes)) reason = InvalidReason::Truncated;
    return invalid(reason);
  }
  auto doc = std::move(std::get<json::Document>(parsed));
  if (!doc.root().is_object()) return invalid(InvalidReason::NotJson);
  if (c.header.wire_id.empty() || c.header.name.empty()) return invalid(InvalidReason::Other);
  std::string{}.swap(c.bytes);
  return ToolCall{c.header.wire_id, c.header.name, c.header.tool_kind, std::make_shared<const json::Document>(std::move(doc)), c.header.wire_type, c.header.wire_metadata};
}
bool Accumulator::apply(const MessageSeal& e) {
  auto m = messages_.find(e.message.value);
  if ((state_ != State::Receiving && state_ != State::Draining) || m == messages_.end() || m->second.sealed) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::message_seal_invalid);
  for (const auto& [order, id] : m->second.parts_by_order) {
    (void)order;
    if (!parts_.at(id).sealed) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::message_part_unsealed);
  }
  if (e.wire_output) {
    if (!e.wire_output->root().is_array()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::message_native_output_invalid);
    size_t bytes = 0;
    if (!metadata_size(e.wire_output->root(), 0,
                       limits_.max_content_bytes - std::min(content_bytes_, limits_.max_content_bytes),
                       limits_.max_json_depth, bytes))
      return reject(ErrorKind::ResourceLimit, reason::accumulator::message_native_output_limit);
    content_bytes_ += bytes;
    m->second.message.wire_output = e.wire_output;
  }
  m->second.sealed = true; return true;
}
bool Accumulator::apply(const RawWire& e) {
  // An HTTP error body may wrap its envelope in a one-element array; keep it as received.
  const bool wrapped_error = e.payload && e.type == http_error_event && e.payload->root().is_array() &&
      e.payload->root().size() == 1 && e.payload->root().at(0).is_object();
  if (e.type.empty() || !e.payload || (!e.payload->root().is_object() && !wrapped_error))
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::raw_event_invalid);
  const auto bytes = add_size(add_size(e.payload->retained_bytes(), sizeof(RawWire)),
      add_size(e.type.capacity(), sizeof(std::shared_ptr<const json::Document>) + 1));
  if (bytes > raw_bytes_limit_ - raw_bytes_)
    return reject(ErrorKind::ResourceLimit, reason::accumulator::raw_retention_limit);
  if (raw_events_.size() == 1) raw_events_.reserve(64);
  raw_events_.push_back(e);
  raw_bytes_ += bytes;
  return true;
}
bool Accumulator::apply(const ResponseEnvelope& e) {
  if (!e.payload || !e.payload->root().is_object())
    return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::envelope_invalid);
  size_t bytes = 0;
  if (!metadata_size(e.payload->root(), 0, limits_.max_content_bytes, limits_.max_json_depth, bytes))
    return reject(ErrorKind::ResourceLimit, reason::accumulator::envelope_limit);
  wire_envelope_ = e.payload;
  return true;
}
bool Accumulator::apply(const UsageUpdate& e) {
  if (state_ != State::Receiving && state_ != State::Draining) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::usage_transition_invalid);
  usage_ = e.snapshot; return true;
}
bool Accumulator::apply(const Stop& e) {
  if (state_ != State::Receiving || e.reason.raw.empty()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::stop_transition_invalid);
  if (e.reason.kind == StopKind::MaxTokens) {
    for (auto& [id, p] : parts_) {
      (void)id;
      if (p.value) if (auto* invalid = std::get_if<InvalidToolCall>(&*p.value);
          invalid && invalid->reason == InvalidReason::NotJson && incomplete(invalid->raw_fragment))
        invalid->reason = InvalidReason::Truncated;
    }
  }
  stop_ = e.reason;
  if (stop_->kind == StopKind::EndTurn) {
    for (const auto& [id, part] : parts_) {
      (void)id;
      // Client intent is known before streamed arguments are sealed, including
      // calls whose arguments later become InvalidToolCall.
      if (part.kind == PartKind::ToolCall && part.header.tool_kind != ToolCallKind::ServerExecuted) {
        stop_->kind = StopKind::ToolUse;
        break;
      }
    }
  }
  state_ = State::Draining; return true;
}
std::vector<Message> Accumulator::take_messages(bool partial) {
  std::vector<Message> result;
  result.reserve(messages_.size());
  for (auto& [id, m] : messages_) {
    (void)id;
    m.message.parts.reserve(m.parts_by_order.size());
    for (const auto& [order, part_id] : m.parts_by_order) {
      (void)order;
      auto& p = parts_.at(part_id);
      m.message.parts.push_back(p.sealed && p.value ? std::move(*p.value) : seal_value(p, partial));
    }
    if (m.native_context && (m.native_context->replay_eligible() || m.native_context->cursor_authority_))
      m.message.native = std::shared_ptr<const NativeReplay>(
        new NativeReplay(std::move(m.native_context), m.message, stop_ ? &*stop_ : nullptr, !partial));
    result.push_back(std::move(m.message));
  }
  parts_.clear();
  messages_.clear();
  return result;
}
void Accumulator::withhold_replay() {
  for (auto& [id, m] : messages_) {
    (void)id;
    if (m.native_context && m.native_context->replay_eligible()) m.native_context = m.native_context->decoding_only();
  }
}
bool Accumulator::apply(const Commit& e) {
  if (state_ != State::Draining || !stop_ || e.evidence.empty()) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::commit_evidence_missing);
  for (const auto& [id, m] : messages_) { (void)id; if (!m.sealed) return reject(ErrorKind::ProtocolCorrupt, reason::accumulator::commit_message_open); }
  auto messages = take_messages(false);
  // A job still running (Pending) has the usage it accrued so far, not its final count.
  if (usage_.stage != UsageStage::Missing) usage_.stage = stop_->kind == StopKind::Pending ? UsageStage::Partial : UsageStage::Final;
  outcome_ = Completion{std::move(messages), std::move(*stop_), std::move(usage_),
      std::move(wire_envelope_), {}, std::move(raw_events_), std::move(served_), std::move(secret_)};
  state_ = State::Terminal; return true;
}
bool Accumulator::apply(const Fail& e) {
  if (terminal()) return false;
  if (usage_.stage != UsageStage::Missing) usage_.stage = UsageStage::Partial;
  outcome_ = Failure{e.error, PartialCompletion{take_messages(true), std::move(usage_),
      std::move(stop_), std::move(wire_envelope_), std::move(raw_events_), std::move(served_)}};
  state_ = State::Terminal; return true;
}
} // namespace sp
