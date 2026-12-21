#include "codecs/realtime_translations.h"
#include "codecs/media_input.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "descriptor/value_schema.h"
#include "json/json.h"
#include <algorithm>
#include <charconv>
#include <cmath>

namespace sp::realtime_translations {
namespace {
Error bad(const reason::Reason& message) { return reason::error(ErrorKind::InvalidRequest, message); }
bool token(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 128 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}
bool valid_target_language(std::string_view value) noexcept {
  return !value.empty() && value.size() <= 64 &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_';
         });
}
bool valid_noise_reduction(std::string_view value) noexcept {
  return value == "near_field" || value == "far_field" || value == "off";
}
bool valid_output_speed(double value) noexcept {
  return std::isfinite(value) && value >= 0.25 && value <= 1.5;
}
bool valid_voice_text(std::string_view value) noexcept {
  if (value.empty() || value.size() > 128 || !media_input::valid_utf8(value)) return false;
  return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 0x20 && c != 0x7f; });
}
const descriptor::AudioFormatFact* format_of(const std::vector<descriptor::AudioFormatFact>& formats,
                                             std::string_view mime) {
  const auto found = std::find_if(formats.begin(), formats.end(),
                                  [&](const descriptor::AudioFormatFact& f) { return f.mime == mime; });
  return found == formats.end() ? nullptr : &*found;
}
std::string wire_format(const descriptor::AudioFormatFact& format) {
  const auto semicolon = format.mime.find(';');
  std::string out = "{\"type\":" + json::quote(format.mime.substr(0, semicolon));
  if (semicolon != std::string::npos) out += ",\"rate\":" + std::to_string(format.rate);
  return out + "}";
}
std::string format_speed(double value) {
  char buf[64];
  const auto [ptr, ec] = std::to_chars(buf, buf + sizeof buf, value);
  if (ec != std::errc{}) return "1";
  return std::string(buf, ptr);
}
}  // namespace

std::string_view operation(const CreateClientSecret&) noexcept { return "create_client_secret"; }

std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor& descriptor,
                                    const CreateClientSecret& request) {
  const auto* fact = descriptor.policy()->endpoint("realtime_translations", descriptor.base_url());
  if (!fact) return reason::error(ErrorKind::Unsupported, reason::realtime_translations_request::endpoint_not_admitted);
  const auto path = descriptor::endpoint_path(*fact, operation(request));
  if (!path) return reason::error(ErrorKind::Unsupported, reason::realtime_translations_request::path_missing);
  if (request.expires_after_seconds && *request.expires_after_seconds == 0)
    return bad(reason::realtime_translations_request::expires_after_invalid);
  if (request.model && !token(*request.model))
    return bad(reason::realtime_translations_request::model_invalid);
  if (request.target_language && !valid_target_language(*request.target_language))
    return bad(reason::realtime_translations_request::target_language_invalid);
  if (request.voice && !valid_voice_text(*request.voice))
    return bad(reason::realtime_translations_request::voice_invalid);
  if (request.output_speed && !valid_output_speed(*request.output_speed))
    return bad(reason::realtime_translations_request::output_speed_invalid);
  const descriptor::AudioFormatFact* in_fmt = nullptr;
  const descriptor::AudioFormatFact* out_fmt = nullptr;
  if (request.input_audio) {
    in_fmt = format_of(fact->audio_input, *request.input_audio);
    if (!in_fmt) return bad(reason::realtime_translations_request::audio_format_invalid);
  }
  if (request.output_audio) {
    out_fmt = format_of(fact->audio_output, *request.output_audio);
    if (!out_fmt) return bad(reason::realtime_translations_request::audio_format_invalid);
  }
  if (request.noise_reduction && !valid_noise_reduction(*request.noise_reduction))
    return bad(reason::realtime_translations_request::noise_reduction_invalid);
  if (request.transcription_model && !token(*request.transcription_model))
    return bad(reason::realtime_translations_request::transcription_model_invalid);
  if (request.extensions) {
    if (!fact->options)
      return reason::error(ErrorKind::Unsupported, reason::realtime_translations_request::options_not_admitted);
    if (!request.extensions->root().is_object() ||
        descriptor::check_value(*fact->options, request.extensions->root()))
      return bad(reason::realtime_translations_request::options_invalid);
  }

  const bool has_audio_in = in_fmt || request.noise_reduction.has_value() || request.transcription_model.has_value();
  const bool has_audio_out = out_fmt || request.target_language.has_value() || request.voice.has_value() ||
                             request.output_speed.has_value();
  const bool has_session = request.model.has_value() || has_audio_in || has_audio_out ||
                             (request.extensions && request.extensions->root().size() > 0);
  const auto& resources = descriptor.policy()->resources();
  std::string body;
  json::BoundedWriter out({resources.request_bytes, resources.json_depth}, &body);
  out.raw("{");
  bool first = true;
  if (request.expires_after_seconds) {
    out.raw("\"expires_after\":{\"anchor\":\"created_at\",\"seconds\":")
        .raw(std::to_string(*request.expires_after_seconds)).raw("}");
    first = false;
  }
  if (has_session) {
    if (!first) out.raw(",");
    out.raw("\"session\":{");
    bool sfirst = true;
    const auto ssep = [&]() {
      if (!sfirst) out.raw(",");
      sfirst = false;
    };
    if (request.model) {
      ssep();
      out.raw("\"model\":").quoted(*request.model);
    }
    if (has_audio_in || has_audio_out) {
      ssep();
      out.raw("\"audio\":{");
      if (has_audio_in) {
        out.raw("\"input\":{");
        bool ifirst = true;
        const auto isep = [&]() {
          if (!ifirst) out.raw(",");
          ifirst = false;
        };
        if (in_fmt) {
          isep();
          out.raw("\"format\":").raw(wire_format(*in_fmt));
        }
        if (request.noise_reduction) {
          isep();
          out.raw("\"noise_reduction\":");
          if (*request.noise_reduction == "off") out.raw("null");
          else out.raw("{\"type\":").quoted(*request.noise_reduction).raw("}");
        }
        if (request.transcription_model) {
          isep();
          out.raw("\"transcription\":{\"model\":").quoted(*request.transcription_model).raw("}");
        }
        out.raw("}");
      }
      if (has_audio_out) {
        if (has_audio_in) out.raw(",");
        out.raw("\"output\":{");
        bool ofirst = true;
        const auto osep = [&]() {
          if (!ofirst) out.raw(",");
          ofirst = false;
        };
        if (out_fmt) {
          osep();
          out.raw("\"format\":").raw(wire_format(*out_fmt));
        }
        if (request.target_language) {
          osep();
          out.raw("\"language\":").quoted(*request.target_language);
        }
        if (request.voice) {
          osep();
          out.raw("\"voice\":").quoted(*request.voice);
        }
        if (request.output_speed) {
          osep();
          out.raw("\"speed\":").raw(format_speed(*request.output_speed));
        }
        out.raw("}");
      }
      out.raw("}");
    }
    if (request.extensions) {
      for (auto member : request.extensions->root().members()) {
        ssep();
        out.quoted(member.key).raw(":").value(member.value, 2);
      }
    }
    out.raw("}");
  }
  out.raw("}");
  if (!out.ok()) return reason::error(ErrorKind::ResourceLimit, reason::realtime_translations_request::size_limit);
  Encoded encoded{std::string(*path), std::move(body), request.model.value_or(std::string()), false, fact->auth};
  endpoints::add_fact_headers(encoded, *fact);
  return encoded;
}
}  // namespace sp::realtime_translations
