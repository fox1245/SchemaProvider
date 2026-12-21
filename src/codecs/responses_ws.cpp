#include "codecs/responses_ws.h"
#include "codecs/accumulator.h"
#include "codecs/endpoint.h"
#include "codecs/media_input.h"
#include "codecs/reason.h"
#include "codecs/responses.h"
#include "core/media.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <algorithm>
#include <cctype>
#include <deque>
#include <limits>
#include <map>

namespace sp::responses_ws {
namespace {
namespace why = reason::responses_ws;
namespace req_why = reason::responses_ws_request;
constexpr std::size_t max_lanes = 64;
constexpr std::size_t max_pending_per_lane = 64;
constexpr std::size_t max_buffer_decoded_bytes = 262144;  // 256 KiB
constexpr std::size_t max_buffer_event_bytes = 524288;    // 512 KiB

Error bad(const reason::Reason& r) { return reason::error(ErrorKind::InvalidRequest, r); }
Error unsupported(const reason::Reason& r) { return reason::error(ErrorKind::Unsupported, r); }
Error limit_err(const reason::Reason& r) { return reason::error(ErrorKind::ResourceLimit, r); }
Error corrupt(const reason::Reason& r) { return reason::error(ErrorKind::ProtocolCorrupt, r); }

std::string lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return out;
}
std::string text_of(json::Value v) { return v.is_string() ? std::string(v.as_string()) : std::string{}; }
std::optional<std::uint64_t> uint_of(json::Value v) {
  return v.is_uint() ? std::optional<std::uint64_t>(v.as_uint()) : std::nullopt;
}
bool token(std::string_view value, std::size_t limit = 128) {
  return !value.empty() && value.size() <= limit && value != "." && value != ".." &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}
bool audio_mime(std::string_view value) {
  if (value.size() > 127 || !value.starts_with("audio/")) return false;
  const auto subtype = value.substr(6);
  if (subtype.empty() || subtype.find('/') != std::string_view::npos) return false;
  return std::all_of(subtype.begin(), subtype.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           std::string_view("!#$&^_.+-").find(c) != std::string_view::npos;
  });
}
bool reserved_ws_header(std::string_view key) {
  return key == "content-type" || key == "accept" || key == "upgrade" || key == "connection" ||
         key == "sec-websocket-key" || key == "sec-websocket-version" ||
         key == "sec-websocket-extensions" || key == "sec-websocket-protocol" ||
         key == "sec-websocket-accept" || key == "host" || key == "content-length";
}
bool reserved_ws_member(std::string_view key) {
  return key == "type" || key == "stream_id" || key == "generate" || key == "conversation";
}
void strip_native(sp::Outcome& outcome) {
  if (auto* completion = std::get_if<Completion>(&outcome)) {
    for (auto& msg : completion->messages) msg.native.reset();
  } else if (auto* failure = std::get_if<Failure>(&outcome)) {
    for (auto& msg : failure->partial.messages) msg.native.reset();
  }
}
std::optional<std::size_t> decoded_base64_size(std::string_view canonical) {
  if (canonical.empty() || (canonical.size() % 4u) != 0u) return std::nullopt;
  const std::size_t pad = canonical.ends_with("==") ? 2u : canonical.ends_with('=') ? 1u : 0u;
  const std::size_t groups = canonical.size() / 4u;
  if (groups > std::numeric_limits<std::size_t>::max() / 3u) return std::nullopt;
  const std::size_t total = groups * 3u;
  return total >= pad ? std::optional<std::size_t>(total - pad) : std::nullopt;
}
std::variant<std::string, Error> serialize(json::Limits lim, const reason::Reason& on_limit,
                                           const auto& write_fn) {
  json::BoundedWriter measure(lim);
  write_fn(measure);
  if (!measure.ok()) return limit_err(on_limit);
  std::string out;
  out.reserve(measure.size());
  json::BoundedWriter writer(lim, &out);
  write_fn(writer);
  if (!writer.ok()) return limit_err(on_limit);
  return out;
}
bool valid_json_items(const std::vector<std::shared_ptr<const json::Document>>& items, std::size_t max_parts,
                      bool required) {
  if (required && items.empty()) return false;
  if (items.size() > max_parts) return false;
  for (const auto& doc : items)
    if (!doc || !doc->root().is_object()) return false;
  return true;
}
}  // namespace

std::variant<Connection, Error> connect(const descriptor::ValidatedDescriptor& descriptor, std::string_view api_key) {
  if (descriptor.family() != "openai.responses")
    return reason::error(ErrorKind::InvalidConfig, req_why::descriptor_family_mismatch);
  const auto* fact = descriptor.policy()->endpoint("responses_ws", descriptor.base_url());
  if (!fact) return unsupported(req_why::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, "connect");
  if (!path) return unsupported(req_why::path_missing);
  const std::string_view base = descriptor.base_url();
  std::string url;
  if (base.starts_with("https://")) url = "wss://" + std::string(base.substr(8));
  else if (base.starts_with("http://")) url = "ws://" + std::string(base.substr(7));
  else return unsupported(req_why::endpoint_not_admitted);
  url.append(*path);

  Connection out;
  out.url = std::move(url);
  for (const auto& [name, value] : descriptor.headers()) {
    const auto folded = lower(name);
    if (!reserved_ws_header(folded)) out.headers.emplace_back(name, value);
  }
  for (const auto& [name, value] : fact->headers) {
    const auto folded = lower(name);
    if (reserved_ws_header(folded)) continue;
    const bool overridden = std::any_of(descriptor.headers().begin(), descriptor.headers().end(),
                                        [&](const auto& h) { return lower(h.first) == folded; });
    if (!overridden) out.headers.emplace_back(name, value);
  }
  auto cred = endpoints::credential(fact->auth, api_key);
  if (auto* err = std::get_if<Error>(&cred)) return *err;
  if (auto& header = std::get<0>(cred)) {
    const auto folded = lower(header->first);
    std::erase_if(out.headers, [&](const auto& h) { return lower(h.first) == folded; });
    out.headers.push_back({std::move(header->first), std::move(header->second)});
  }
  return out;
}

struct Codec::Impl {
  struct PendingTurn {
    std::shared_ptr<const NativeContext> context;
    bool native_eligible = false;
  };
  struct ActiveTurn {
    std::shared_ptr<const NativeContext> context;
    std::unique_ptr<Accumulator> accumulator;
    std::unique_ptr<responses::Codec> codec;
    std::string response_id;
    bool native_eligible = false;
  };
  struct Lane {
    std::deque<PendingTurn> pending;
    std::optional<ActiveTurn> active;
    std::shared_ptr<const NativeContext> steered_context;
    bool empty() const { return !active && pending.empty() && !steered_context; }
  };

  Impl(const descriptor::ValidatedDescriptor& d, SemanticLimits lim) : descriptor(d), limits(lim) {}

  const descriptor::ValidatedDescriptor& descriptor;
  SemanticLimits limits;
  std::map<std::string, Lane> lanes;

  void prune_lane(std::map<std::string, Lane>::iterator it) {
    if (it != lanes.end() && it->second.empty()) lanes.erase(it);
  }

  std::optional<Error> check_descriptor() const {
    if (descriptor.family() != "openai.responses")
      return reason::error(ErrorKind::InvalidConfig, req_why::descriptor_family_mismatch);
    const auto* fact = descriptor.policy()->endpoint("responses_ws", descriptor.base_url());
    if (!fact) return unsupported(req_why::endpoint_not_admitted);
    if (!descriptor::endpoint_path(*fact, "connect")) return unsupported(req_why::path_missing);
    return std::nullopt;
  }

  std::variant<std::string, Error> encode_create(const CreateResponse& req) {
    if (auto err = check_descriptor()) return *err;
    const auto& res = descriptor.policy()->resources();
    if (req.request.lifecycle != responses::Lifecycle::Create) return bad(req_why::lifecycle_unsupported);
    if (req.request.background.has_value()) return bad(req_why::background_unsupported);
    if (req.stream_id && !token(*req.stream_id)) return bad(req_why::stream_id_invalid);
    if (req.conversation && !token(*req.conversation)) return bad(req_why::conversation_invalid);
    if (req.conversation && req.request.previous_response_id) return bad(req_why::conversation_cursor_conflict);
    if (!valid_json_items(req.extra_input_items, res.request_parts, false)) return bad(req_why::extra_input_invalid);

    const std::string lane_key = req.stream_id.value_or(std::string{});
    const auto existing_lane = lanes.find(lane_key);
    if (existing_lane == lanes.end() && lanes.size() >= max_lanes) return limit_err(req_why::lane_limit);
    if (existing_lane != lanes.end() && existing_lane->second.pending.size() >= max_pending_per_lane)
      return limit_err(req_why::lane_limit);

    bool replace_input = false;
    responses::EncodedRequest encoded;
    if (req.request.messages.empty() && ((req.generate && !*req.generate) || !req.extra_input_items.empty())) {
      responses::Request local = req.request;
      local.messages.push_back(Message::user_text("x"));
      auto res_enc = responses::encode(descriptor, local, true);
      if (auto* err = std::get_if<Error>(&res_enc)) return *err;
      encoded = std::get<responses::EncodedRequest>(std::move(res_enc));
      replace_input = true;
    } else {
      auto res_enc = responses::encode(descriptor, req.request, true);
      if (auto* err = std::get_if<Error>(&res_enc)) return *err;
      encoded = std::get<responses::EncodedRequest>(std::move(res_enc));
    }

    const json::Limits lim{res.request_bytes, res.json_depth};
    auto parsed = json::parse(encoded.body, lim);
    if (auto* err = std::get_if<json::ParseError>(&parsed))
      return err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                 ? limit_err(req_why::size_limit)
                 : bad(req_why::extra_input_invalid);
    const auto root = std::get<json::Document>(parsed).root();
    if (!root.is_object()) return bad(req_why::extra_input_invalid);
    for (auto member : root.members()) {
      if (reserved_ws_member(member.key)) return bad(req_why::extra_input_invalid);
    }

    auto serialized = serialize(lim, req_why::size_limit, [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"response.create\"");
      if (req.stream_id) w.raw(",\"stream_id\":").quoted(*req.stream_id);
      if (req.generate) w.raw(",\"generate\":").raw(*req.generate ? "true" : "false");
      if (req.conversation) w.raw(",\"conversation\":").quoted(*req.conversation);
      const auto stream_member = descriptor.request_stream_member();
      const auto input_member = descriptor.request_messages_member();
      for (auto member : root.members()) {
        if (member.key == stream_member) continue;
        if (member.key == input_member) {
          w.raw(",").quoted(input_member).raw(":[");
          bool comma = false;
          if (!replace_input && member.value.is_array()) {
            for (auto elem : member.value.elements()) {
              if (comma) w.raw(",");
              comma = true;
              w.value(elem, 2);
            }
          }
          for (const auto& extra : req.extra_input_items) {
            if (comma) w.raw(",");
            comma = true;
            w.value(extra->root(), 2);
          }
          w.raw("]");
        } else {
          w.raw(",").quoted(member.key).raw(":").value(member.value, 1);
        }
      }
      w.raw("}");
    });
    if (auto* err = std::get_if<Error>(&serialized)) return *err;

    const bool native_eligible =
        (!req.generate.has_value() || *req.generate) && !req.conversation.has_value() && req.extra_input_items.empty();
    lanes[lane_key].pending.push_back({std::move(encoded.context), native_eligible});
    return std::get<std::string>(std::move(serialized));
  }

  std::variant<std::string, Error> encode_steer(const SteerResponse& req) {
    if (auto err = check_descriptor()) return *err;
    if (!token(req.previous_response_id)) return bad(req_why::previous_response_id_invalid);
    const auto& res = descriptor.policy()->resources();
    if (const auto* text = std::get_if<std::string>(&req.input)) {
      if (text->empty() || !media_input::valid_utf8(*text) || text->find('\0') != std::string::npos)
        return bad(req_why::steer_input_invalid);
    } else {
      const auto& items = std::get<std::vector<std::shared_ptr<const json::Document>>>(req.input);
      if (!valid_json_items(items, res.request_parts, true)) return bad(req_why::steer_input_invalid);
    }
    const json::Limits lim{res.request_bytes, res.json_depth};
    return serialize(lim, req_why::size_limit, [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"response.steer\",\"previous_response_id\":")
          .quoted(req.previous_response_id)
          .raw(",\"input\":");
      if (const auto* text = std::get_if<std::string>(&req.input)) {
        w.quoted(*text);
      } else {
        const auto& items = std::get<std::vector<std::shared_ptr<const json::Document>>>(req.input);
        w.raw("[");
        for (std::size_t i = 0; i < items.size(); ++i) {
          if (i) w.raw(",");
          w.value(items[i]->root(), 2);
        }
        w.raw("]");
      }
      w.raw("}");
    });
  }

  std::variant<std::string, Error> encode_buffer_create(const CreateContentPartBuffer& req) {
    if (auto err = check_descriptor()) return *err;
    if (req.buffer_id && !token(*req.buffer_id)) return bad(req_why::buffer_id_invalid);
    if (req.stream_id && !token(*req.stream_id)) return bad(req_why::stream_id_invalid);
    if (req.content) {
      if (!req.format.empty() || !req.mime_type.empty()) return bad(req_why::buffer_content_invalid);
      const auto root = req.content->root();
      if (!root.is_object() || !root.get("type").is_string() || root.get("type").as_string().empty())
        return bad(req_why::buffer_content_invalid);
    } else {
      if (!token(req.content_type, 64)) return bad(req_why::buffer_content_invalid);
      if (req.format.empty() && req.mime_type.empty()) return bad(req_why::buffer_content_invalid);
      if (!req.format.empty() && !token(req.format, 32)) return bad(req_why::buffer_content_invalid);
      if (!req.mime_type.empty() && !audio_mime(req.mime_type)) return bad(req_why::buffer_content_invalid);
    }
    const auto& res = descriptor.policy()->resources();
    const json::Limits lim{res.request_bytes, res.json_depth};
    return serialize(lim, req_why::size_limit, [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"content_part_buffer.create\"");
      if (req.buffer_id) w.raw(",\"buffer_id\":").quoted(*req.buffer_id);
      if (req.stream_id) w.raw(",\"stream_id\":").quoted(*req.stream_id);
      w.raw(",\"content\":");
      if (req.content) {
        w.value(req.content->root(), 1);
      } else {
        w.raw("{\"type\":").quoted(req.content_type);
        if (!req.format.empty()) w.raw(",\"format\":").quoted(req.format);
        if (!req.mime_type.empty()) w.raw(",\"mime_type\":").quoted(req.mime_type);
        w.raw("}");
      }
      w.raw("}");
    });
  }

  std::variant<std::string, Error> encode_buffer_append(const AppendContentPartBuffer& req) {
    if (auto err = check_descriptor()) return *err;
    if (!token(req.buffer_id)) return bad(req_why::buffer_id_invalid);
    if (req.stream_id && !token(*req.stream_id)) return bad(req_why::stream_id_invalid);
    if (req.data.empty()) return bad(req_why::buffer_data_invalid);
    const auto decoded_bytes = decoded_base64_size(req.data);
    if (!decoded_bytes) return bad(req_why::buffer_data_invalid);
    if (*decoded_bytes > max_buffer_decoded_bytes) return limit_err(req_why::buffer_chunk_limit);
    if (!canonical_base64(req.data)) return bad(req_why::buffer_data_invalid);
    const auto& res = descriptor.policy()->resources();
    const json::Limits lim{std::min<std::size_t>(res.request_bytes, max_buffer_event_bytes), res.json_depth};
    return serialize(lim, req_why::buffer_chunk_limit, [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"content_part_buffer.append\"");
      if (req.stream_id) w.raw(",\"stream_id\":").quoted(*req.stream_id);
      w.raw(",\"buffer_id\":").quoted(req.buffer_id).raw(",\"data\":").quoted(req.data).raw("}");
    });
  }

  std::variant<std::string, Error> encode_buffer_delete(const DeleteContentPartBuffer& req) {
    if (auto err = check_descriptor()) return *err;
    if (!token(req.buffer_id)) return bad(req_why::buffer_id_invalid);
    if (req.stream_id && !token(*req.stream_id)) return bad(req_why::stream_id_invalid);
    const auto& res = descriptor.policy()->resources();
    const json::Limits lim{res.request_bytes, res.json_depth};
    return serialize(lim, req_why::size_limit, [&](json::BoundedWriter& w) {
      w.raw("{\"type\":\"content_part_buffer.delete\"");
      if (req.stream_id) w.raw(",\"stream_id\":").quoted(*req.stream_id);
      w.raw(",\"buffer_id\":").quoted(req.buffer_id).raw("}");
    });
  }

  std::variant<std::vector<ServerEvent>, Error> decode_frame(bool binary, std::string_view payload) {
    if (binary) return corrupt(why::binary_frame_unsupported);
    if (descriptor.family() != "openai.responses")
      return reason::error(ErrorKind::InvalidConfig, why::descriptor_family_mismatch);
    const auto* fact = descriptor.policy()->endpoint("responses_ws", descriptor.base_url());
    if (!fact) return unsupported(why::endpoint_not_admitted);
    if (!descriptor::endpoint_path(*fact, "connect")) return unsupported(why::path_missing);

    auto parsed = json::parse(payload, {limits.max_content_bytes, limits.max_json_depth});
    if (auto* err = std::get_if<json::ParseError>(&parsed))
      return err->code == json::ParseCode::SizeExceeded || err->code == json::ParseCode::DepthExceeded
                 ? limit_err(why::frame_json_invalid)
                 : corrupt(why::frame_json_invalid);
    auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
    const auto root = wire->root();
    if (!root.is_object()) return corrupt(why::frame_not_object);
    const auto type_val = root.get("type");
    if (!type_val.is_string() || type_val.as_string().empty()) return corrupt(why::event_type_required);
    const std::string type(type_val.as_string());

    std::string stream_id;
    if (const auto sid = root.get("stream_id"); sid.valid() && !sid.is_null()) {
      if (!sid.is_string() || sid.as_string().empty()) return corrupt(why::stream_id_invalid);
      stream_id = std::string(sid.as_string());
    }

    std::vector<ServerEvent> out;
    if (type == "error") {
      ErrorEvent ev;
      ev.stream_id = stream_id;
      ev.raw = wire;
      ev.error = reason::error(ErrorKind::RemoteFailure, why::remote_error);
      if (const auto err_obj = root.get("error"); err_obj.valid() && !err_obj.is_null()) {
        if (!err_obj.is_object()) return corrupt(why::event_invalid);
        ev.error_type = text_of(err_obj.get("type"));
        ev.code = text_of(err_obj.get("code"));
        ev.message = text_of(err_obj.get("message"));
        ev.param = text_of(err_obj.get("param"));
        if (const auto st = err_obj.get("status"); st.valid() && !st.is_null()) {
          if (!st.is_uint() || st.as_uint() < 100 || st.as_uint() > 599) return corrupt(why::event_invalid);
          ev.status = static_cast<int>(st.as_uint());
        }
        ev.error.vendor_code = ev.code;
      }
      if (const auto st = root.get("status"); !ev.status && st.valid() && !st.is_null()) {
        if (!st.is_uint() || st.as_uint() < 100 || st.as_uint() > 599) return corrupt(why::event_invalid);
        ev.status = static_cast<int>(st.as_uint());
      }
      const auto lane_err = ev.error;
      const std::string err_code = ev.code;
      const std::string err_param = ev.param;
      out.push_back(std::move(ev));
      if (auto it = lanes.find(stream_id); it != lanes.end()) {
        if (it->second.active) {
          auto& active = *it->second.active;
          (void)active.codec->frame("error", payload);
          active.codec->finish({true, ErrorKind::Truncated});
          sp::Outcome outcome = active.accumulator->outcome()
                                    ? *active.accumulator->outcome()
                                    : sp::Outcome{Failure{lane_err, {}}};
          if (auto* fail = std::get_if<Failure>(&outcome); fail && !err_code.empty() && fail->error.vendor_code.empty())
            fail->error.vendor_code = err_code;
          if (!active.native_eligible) strip_native(outcome);
          std::string resp_id = active.response_id;
          it->second.active.reset();
          out.push_back(ResponseTerminal{stream_id, std::move(resp_id), std::move(outcome)});
        } else if (it->second.steered_context) {
          it->second.steered_context.reset();
        } else if (!it->second.pending.empty() &&
                   err_param != "buffer_id" &&
                   !err_code.starts_with("buffer_") &&
                   !err_code.starts_with("content_part_buffer") &&
                   !err_code.starts_with("steer_")) {
          it->second.pending.pop_front();
        }
        prune_lane(it);
      }
      return out;
    }

    if (type == "response.steer.accepted" || type == "response.steer.pending" || type == "response.steer.failed") {
      SteerEvent ev;
      ev.kind = type == "response.steer.accepted" ? SteerEventKind::Accepted
                : type == "response.steer.pending" ? SteerEventKind::Pending
                                                   : SteerEventKind::Failed;
      ev.stream_id = stream_id;
      ev.sequence_number = uint_of(root.get("sequence_number"));
      if (const auto steer = root.get("steer"); steer.is_object()) {
        ev.steer_id = text_of(steer.get("id"));
        ev.previous_response_id = text_of(steer.get("previous_response_id"));
      }
      if (ev.previous_response_id.empty()) ev.previous_response_id = text_of(root.get("previous_response_id"));
      if (const auto err_obj = root.get("error"); err_obj.is_object()) {
        ev.error_code = text_of(err_obj.get("code"));
        ev.error_message = text_of(err_obj.get("message"));
      }
      ev.raw = wire;
      out.push_back(std::move(ev));
      return out;
    }

    if (type == "content_part_buffer.created" || type == "content_part_buffer.appended" ||
        type == "content_part_buffer.deleted") {
      ContentPartBufferEvent ev;
      ev.kind = type == "content_part_buffer.created" ? BufferEventKind::Created
                : type == "content_part_buffer.appended" ? BufferEventKind::Appended
                                                         : BufferEventKind::Deleted;
      ev.stream_id = stream_id;
      ev.buffer_id = text_of(root.get("buffer_id"));
      ev.expires_at = uint_of(root.get("expires_at"));
      ev.bytes = uint_of(root.get("bytes"));
      ev.raw = wire;
      out.push_back(std::move(ev));
      return out;
    }

    if (type.starts_with("response.")) {
      ResponseStreamEvent ev;
      ev.type = type;
      ev.stream_id = stream_id;
      const auto resp = root.get("response");
      ev.response_id = resp.is_object() ? text_of(resp.get("id")) : text_of(root.get("response_id"));
      const auto item = root.get("item");
      ev.item_id = item.is_object() ? text_of(item.get("id")) : text_of(root.get("item_id"));
      ev.sequence_number = uint_of(root.get("sequence_number"));
      if (const auto d = root.get("delta"); d.is_string()) ev.delta = std::string(d.as_string());
      ev.raw = wire;
      const std::string event_resp_id = ev.response_id;
      out.push_back(std::move(ev));

      auto it = lanes.find(stream_id);
      if (it == lanes.end()) return out;
      auto& lane = it->second;
      if (type == "response.created" && !lane.active) {
        std::shared_ptr<const NativeContext> ctx;
        bool native_eligible = false;
        // Steering continuation takes precedence over pipelined pending turns so a steered
        // successor never steals the next turn's context or leaks Message::native.
        if (lane.steered_context) {
          ctx = std::move(lane.steered_context);
          lane.steered_context.reset();
          native_eligible = false;
        } else if (!lane.pending.empty()) {
          ctx = std::move(lane.pending.front().context);
          native_eligible = lane.pending.front().native_eligible;
          lane.pending.pop_front();
        }
        if (ctx) {
          ActiveTurn active;
          active.context = ctx;
          active.accumulator = std::make_unique<Accumulator>(limits);
          active.codec = std::make_unique<responses::Codec>(
              descriptor, responses::Mode::Sse, *active.accumulator, std::move(ctx), limits);
          active.response_id = event_resp_id;
          active.native_eligible = native_eligible;
          lane.active = std::move(active);
        }
      }
      if (!lane.active) {
        prune_lane(it);
        return out;
      }
      auto& active = *lane.active;
      if (active.response_id.empty() && !event_resp_id.empty()) active.response_id = event_resp_id;
      const bool steered =
          type == "response.incomplete" && resp.is_object() &&
          resp.get("incomplete_details").is_object() &&
          text_of(resp.get("incomplete_details").get("reason")) == "steered";
      (void)active.codec->frame(type, payload);
      const bool is_terminal = type == "response.completed" || type == "response.incomplete" ||
                               type == "response.done" || type == "response.failed" ||
                               type == "response.cancelled" || active.accumulator->terminal();
      if (is_terminal) {
        active.codec->finish({true, ErrorKind::Truncated});
        sp::Outcome outcome = active.accumulator->outcome()
                                  ? *active.accumulator->outcome()
                                  : sp::Outcome{Failure{corrupt(why::event_invalid), {}}};
        if (!active.native_eligible) strip_native(outcome);
        std::string final_id = active.response_id;
        if (steered && std::holds_alternative<Completion>(outcome)) lane.steered_context = active.context;
        lane.active.reset();
        out.push_back(ResponseTerminal{stream_id, std::move(final_id), std::move(outcome)});
        prune_lane(it);
      }
      return out;
    }

    out.push_back(UnmodelledEvent{type, std::move(stream_id), std::move(wire)});
    return out;
  }

  std::vector<ServerEvent> finish_all(ErrorKind close_error) {
    std::vector<ServerEvent> out;
    for (auto it = lanes.begin(); it != lanes.end(); ++it) {
      if (it->second.active) {
        auto& active = *it->second.active;
        active.codec->finish({false, close_error});
        sp::Outcome outcome = active.accumulator->outcome()
                                  ? *active.accumulator->outcome()
                                  : sp::Outcome{Failure{reason::error(close_error, why::event_invalid), {}}};
        if (!active.native_eligible) strip_native(outcome);
        out.push_back(ResponseTerminal{it->first, active.response_id, std::move(outcome)});
        it->second.active.reset();
      }
      it->second.pending.clear();
      it->second.steered_context.reset();
    }
    lanes.clear();
    return out;
  }
};

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, SemanticLimits limits)
    : impl_(std::make_unique<Impl>(descriptor, limits)) {}
Codec::Codec(Codec&&) noexcept = default;
Codec& Codec::operator=(Codec&&) noexcept = default;
Codec::~Codec() = default;

std::variant<std::string, Error> Codec::encode(const ClientEvent& event) {
  return std::visit([&](const auto& ev) -> std::variant<std::string, Error> {
    using T = std::decay_t<decltype(ev)>;
    if constexpr (std::is_same_v<T, CreateResponse>) return impl_->encode_create(ev);
    else if constexpr (std::is_same_v<T, SteerResponse>) return impl_->encode_steer(ev);
    else if constexpr (std::is_same_v<T, CreateContentPartBuffer>) return impl_->encode_buffer_create(ev);
    else if constexpr (std::is_same_v<T, AppendContentPartBuffer>) return impl_->encode_buffer_append(ev);
    else return impl_->encode_buffer_delete(ev);
  }, event);
}
std::variant<std::vector<ServerEvent>, Error> Codec::decode(bool binary, std::string_view payload) {
  return impl_->decode_frame(binary, payload);
}
std::vector<ServerEvent> Codec::finish(ErrorKind close_error) {
  return impl_->finish_all(close_error);
}
}  // namespace sp::responses_ws
