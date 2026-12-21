#include "codecs/live_sessions.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "descriptor/value_schema.h"
#include "json/json.h"
#include <algorithm>
#include <charconv>
#include <cmath>

namespace sp::live_sessions {
namespace {
Error bad(const reason::Reason& message) { return reason::error(ErrorKind::InvalidRequest, message); }
bool token(std::string_view value) {
  return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-';
  });
}
bool valid_uri(std::string_view value) {
  return !value.empty() && value.size() <= 512 &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
}
std::string double_text(double value) {
  char buf[64];
  const auto res = std::to_chars(buf, buf + sizeof(buf), value);
  return std::string(buf, static_cast<std::size_t>(res.ptr - buf));
}
struct Route {
  const descriptor::EndpointFact* fact;
  std::string path;
};
std::variant<Route, Error> route(const descriptor::ValidatedDescriptor& descriptor, std::string_view op) {
  const auto* fact = descriptor.policy()->endpoint("live_sessions", descriptor.base_url());
  if (!fact) return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, op);
  if (!path) return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);
  return Route{fact, std::string(*path)};
}
bool replace_id(std::string& path, std::string_view id) {
  const auto at = path.find("{id}");
  if (at == std::string::npos) return false;
  path.replace(at, 4, id);
  return true;
}
std::string action_subject(std::string_view session_id, std::string_view op) {
  return "{\"session_id\":" + json::quote(session_id) + ",\"operation\":" + json::quote(op) + "}";
}
std::optional<Error> check_extensions(const descriptor::EndpointFact& fact,
                                      const std::shared_ptr<const json::Document>& extensions) {
  if (!extensions) return std::nullopt;
  if (!fact.options) return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::options_not_admitted);
  if (!extensions->root().is_object() || descriptor::check_value(*fact.options, extensions->root()))
    return bad(reason::live_sessions_request::options_invalid);
  return std::nullopt;
}
std::optional<Error> append_voice(json::BoundedWriter& out, const std::string& voice,
                                  const std::optional<std::string>& voice_id) {
  if (voice.empty() && !voice_id) return std::nullopt;
  if (!voice.empty() && voice_id) return bad(reason::live_sessions_request::voice_invalid);
  if (!voice.empty()) {
    if (voice.size() > 128) return bad(reason::live_sessions_request::voice_invalid);
    out.raw(",\"audio\":{\"output\":{\"voice\":").quoted(voice).raw("}}");
  } else {
    if (voice_id->empty() || voice_id->size() > 128) return bad(reason::live_sessions_request::voice_invalid);
    out.raw(",\"audio\":{\"output\":{\"voice\":{\"id\":").quoted(*voice_id).raw("}}}");
  }
  return std::nullopt;
}
void append_extensions(json::BoundedWriter& out, const std::shared_ptr<const json::Document>& extensions) {
  if (!extensions) return;
  for (auto member : extensions->root().members()) out.raw(",").quoted(member.key).raw(":").value(member.value, 2);
}
}  // namespace

std::string_view operation(const Create&) noexcept { return "create"; }
std::string_view operation(const Fork&) noexcept { return "fork"; }
std::string_view operation(const DownloadRecording&) noexcept { return "content"; }
std::string_view operation(const Accept&) noexcept { return "accept"; }
std::string_view operation(const Reject&) noexcept { return "reject"; }
std::string_view operation(const Hangup&) noexcept { return "hangup"; }
std::string_view operation(const Refer&) noexcept { return "refer"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Create& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!token(call.model)) return bad(reason::live_sessions_request::model_invalid);
  if (call.sdp.empty()) return bad(reason::live_sessions_request::sdp_required);
  const auto& resources = descriptor.policy()->resources();
  if (call.instructions.size() > resources.request_bytes || call.sdp.size() > resources.request_bytes)
    return bad(reason::live_sessions_request::bounds_exceeded);
  if (call.speech_eagerness && !detail::valid_speech_eagerness(*call.speech_eagerness))
    return bad(reason::live_sessions_request::speech_eagerness_invalid);
  if (call.safety_identifier && (call.safety_identifier->empty() || call.safety_identifier->size() > 256))
    return bad(reason::live_sessions_request::bounds_exceeded);
  if (call.idle_timeout_s && *call.idle_timeout_s == 0)
    return bad(reason::live_sessions_request::idle_timeout_invalid);
  if (call.wake_policy_vad_threshold &&
      (!call.wake_policy_speech || !std::isfinite(*call.wake_policy_vad_threshold) ||
       *call.wake_policy_vad_threshold < 0.0 || *call.wake_policy_vad_threshold > 1.0))
    return bad(reason::live_sessions_request::wake_policy_invalid);
  if (call.delegation && !detail::valid_delegation_doc(*call.delegation, false))
    return bad(reason::live_sessions_request::delegation_invalid);
  if (call.triggers && !call.triggers->root().is_array())
    return bad(reason::live_sessions_request::triggers_invalid);
  if (call.initial_input && (!call.initial_input->root().is_array() || call.initial_input->root().size() > 128))
    return bad(reason::live_sessions_request::initial_input_invalid);
  if (call.client_config && !call.client_config->root().is_object())
    return bad(reason::live_sessions_request::client_config_invalid);
  if (auto err = check_extensions(*fact, call.extensions)) return *err;

  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{\"session\":{\"model\":").quoted(call.model);
  if (auto err = append_voice(out, call.voice, call.voice_id)) return *err;
  if (!call.instructions.empty()) out.raw(",\"instructions\":").quoted(call.instructions);
  if (call.store) out.raw(",\"store\":").raw(*call.store ? "true" : "false");
  if (call.speech_eagerness) out.raw(",\"speech_eagerness\":").quoted(*call.speech_eagerness);
  if (call.safety_identifier) out.raw(",\"safety_identifier\":").quoted(*call.safety_identifier);
  if (call.idle_timeout_s) out.raw(",\"idle_timeout_s\":").raw(std::to_string(*call.idle_timeout_s));
  if (call.wake_policy_speech) {
    out.raw(",\"wake_policy\":{\"type\":\"speech\"");
    if (call.wake_policy_vad_threshold) out.raw(",\"vad_threshold\":").raw(double_text(*call.wake_policy_vad_threshold));
    out.raw("}");
  }
  if (call.delegation) out.raw(",\"delegation\":").value(call.delegation->root(), 2);
  if (call.triggers) out.raw(",\"triggers\":").value(call.triggers->root(), 2);
  if (call.initial_input) out.raw(",\"input\":").value(call.initial_input->root(), 2);
  if (call.client_config) out.raw(",\"client\":").value(call.client_config->root(), 2);
  append_extensions(out, call.extensions);
  out.raw("},\"transport\":{\"type\":\"webrtc\",\"sdp\":").quoted(call.sdp).raw("}}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::live_sessions_request::bounds_exceeded);
  Encoded encoded{std::move(path), std::move(body), call.model, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Fork& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (call.sdp.empty()) return bad(reason::live_sessions_request::sdp_required);
  const auto& resources = descriptor.policy()->resources();
  if (call.sdp.size() > resources.request_bytes) return bad(reason::live_sessions_request::bounds_exceeded);
  if (call.delegation && !detail::valid_delegation_doc(*call.delegation, true))
    return bad(reason::live_sessions_request::delegation_invalid);
  if (call.client_config && !call.client_config->root().is_object())
    return bad(reason::live_sessions_request::client_config_invalid);
  if (auto err = check_extensions(*fact, call.extensions)) return *err;
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);

  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{\"transport\":{\"type\":\"webrtc\",\"sdp\":").quoted(call.sdp).raw("}");
  const bool has_ext = call.extensions && call.extensions->root().size() > 0;
  const bool has_session = call.store.has_value() || call.delegation || call.client_config || has_ext;
  if (has_session) {
    out.raw(",\"session\":{");
    bool first = true;
    const auto sep = [&]() {
      if (!first) out.raw(",");
      first = false;
    };
    if (call.store) { sep(); out.raw("\"store\":").raw(*call.store ? "true" : "false"); }
    if (call.delegation) { sep(); out.raw("\"delegation\":").value(call.delegation->root(), 2); }
    if (call.client_config) { sep(); out.raw("\"client\":").value(call.client_config->root(), 2); }
    if (call.extensions) {
      for (auto member : call.extensions->root().members()) {
        sep();
        out.quoted(member.key).raw(":").value(member.value, 2);
      }
    }
    out.raw("}");
  }
  out.raw("}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::live_sessions_request::bounds_exceeded);
  Encoded encoded{std::move(path), std::move(body), call.session_id, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const DownloadRecording& call) {
  if (!call.max_bytes) return bad(reason::live_sessions_request::download_limit_invalid);
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);
  Encoded encoded{std::move(path), {}, call.session_id, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.method = "GET";
  encoded.content_type.clear();
  encoded.accept = "*/*";
  encoded.sink = call.path;
  encoded.sink_limit = call.max_bytes;
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Accept& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (!token(call.model)) return bad(reason::live_sessions_request::model_invalid);
  const auto& resources = descriptor.policy()->resources();
  if (call.instructions.size() > resources.request_bytes)
    return bad(reason::live_sessions_request::bounds_exceeded);
  if (call.speech_eagerness && !detail::valid_speech_eagerness(*call.speech_eagerness))
    return bad(reason::live_sessions_request::speech_eagerness_invalid);
  if (call.safety_identifier && (call.safety_identifier->empty() || call.safety_identifier->size() > 256))
    return bad(reason::live_sessions_request::bounds_exceeded);
  if (call.delegation && !detail::valid_delegation_doc(*call.delegation, false))
    return bad(reason::live_sessions_request::delegation_invalid);
  if (call.triggers && !call.triggers->root().is_array())
    return bad(reason::live_sessions_request::triggers_invalid);
  if (call.initial_input && (!call.initial_input->root().is_array() || call.initial_input->root().size() > 128))
    return bad(reason::live_sessions_request::initial_input_invalid);
  if (auto err = check_extensions(*fact, call.extensions)) return *err;
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);

  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{\"session\":{\"type\":\"live\",\"model\":").quoted(call.model);
  if (auto err = append_voice(out, call.voice, call.voice_id)) return *err;
  if (!call.instructions.empty()) out.raw(",\"instructions\":").quoted(call.instructions);
  if (call.store) out.raw(",\"store\":").raw(*call.store ? "true" : "false");
  if (call.speech_eagerness) out.raw(",\"speech_eagerness\":").quoted(*call.speech_eagerness);
  if (call.safety_identifier) out.raw(",\"safety_identifier\":").quoted(*call.safety_identifier);
  if (call.delegation) out.raw(",\"delegation\":").value(call.delegation->root(), 2);
  if (call.triggers) out.raw(",\"triggers\":").value(call.triggers->root(), 2);
  if (call.initial_input) out.raw(",\"input\":").value(call.initial_input->root(), 2);
  append_extensions(out, call.extensions);
  out.raw("}}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::live_sessions_request::bounds_exceeded);
  Encoded encoded{std::move(path), std::move(body), call.model, fact->charge_on_accept, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.accept = "*/*";
  encoded.context.job = action_subject(call.session_id, operation(call));
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Reject& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (call.status_code < 300 || call.status_code > 699) return bad(reason::live_sessions_request::status_code_invalid);
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);
  Encoded encoded{std::move(path), "{\"status_code\":" + std::to_string(call.status_code) + "}",
                  call.session_id, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.accept = "*/*";
  encoded.context.job = action_subject(call.session_id, operation(call));
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Hangup& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);
  Encoded encoded{std::move(path), {}, call.session_id, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.content_type.clear();
  encoded.accept = "*/*";
  encoded.context.job = action_subject(call.session_id, operation(call));
  return encoded;
}

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor, const Refer& call) {
  auto found = route(descriptor, operation(call));
  if (auto* error = std::get_if<Error>(&found)) return *error;
  auto& [fact, path] = std::get<Route>(found);
  if (!detail::valid_session_id(call.session_id)) return bad(reason::live_sessions_request::session_id_invalid);
  if (!valid_uri(call.target_uri)) return bad(reason::live_sessions_request::target_uri_invalid);
  if (!replace_id(path, call.session_id))
    return reason::error(ErrorKind::Unsupported, reason::live_sessions_request::path_missing);
  Encoded encoded{std::move(path), "{\"target_uri\":" + json::quote(call.target_uri) + "}",
                  call.session_id, false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  encoded.accept = "*/*";
  encoded.context.job = action_subject(call.session_id, operation(call));
  return encoded;
}
}  // namespace sp::live_sessions
