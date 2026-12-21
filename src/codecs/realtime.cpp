#include "codecs/realtime.h"
#include "codecs/endpoint.h"
#include "codecs/live_sessions.h"
#include "codecs/media_input.h"
#include "codecs/reason.h"
#include "codecs/served_model.h"
#include "core/media.h"
#include "descriptor/policy.h"
#include "descriptor/stop_facts.h"
#include "descriptor/value_schema.h"
#include "json/json.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <map>
#include <set>

namespace sp::realtime {
namespace {
// A refusal of the setup or a command, with the code of the check.
Error refusal(ErrorKind kind, const reason::Reason& message) {
  Error error = reason::error(kind, message);
  return error;
}
Error bad(const reason::Reason& message) { return refusal(ErrorKind::InvalidRequest, message); }
Error unsupported(const reason::Reason& message) { return refusal(ErrorKind::Unsupported, message); }
bool token(std::string_view value) {
  return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}
bool interaction_id_valid(std::string_view value) {
  return !value.empty() && value.size() <= 256 && value != "." && value.find("..") == std::string_view::npos &&
         std::all_of(value.begin(), value.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-' || c == '=';
         });
}
bool header_token_valid(std::string_view value) {
  return !value.empty() && value.size() <= 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return c >= 0x21 && c < 0x7f && c != '"' && c != '\\';
  });
}
std::string text_of(json::Value value) { return value.is_string() ? std::string(value.as_string()) : std::string(); }
std::optional<std::uint64_t> optional_u64(json::Value value) {
  return value.is_uint() ? std::optional<std::uint64_t>(value.as_uint()) : std::nullopt;
}
std::string_view user_action_kind_name(UserActionKind kind) noexcept {
  switch (kind) {
    case UserActionKind::KeyDown: return "key_down";
    case UserActionKind::KeyUp: return "key_up";
    case UserActionKind::KeyClick: return "key_click";
  }
  return {};
}
std::string_view user_action_key_name(UserActionKey key) noexcept {
  switch (key) {
    case UserActionKey::KeyW: return "key_w";
    case UserActionKey::KeyA: return "key_a";
    case UserActionKey::KeyS: return "key_s";
    case UserActionKey::KeyD: return "key_d";
    case UserActionKey::ArrowUp: return "arrow_up";
    case UserActionKey::ArrowDown: return "arrow_down";
    case UserActionKey::ArrowLeft: return "arrow_left";
    case UserActionKey::ArrowRight: return "arrow_right";
    case UserActionKey::KeyE: return "key_e";
    case UserActionKey::Space: return "space";
  }
  return {};
}
bool world_reference_uri_valid(std::string_view uri) noexcept {
  if (uri.empty() || uri.size() > 4096) return false;
  const bool valid_chars = std::all_of(uri.begin(), uri.end(), [](unsigned char c) {
    return c >= 0x21 && c <= 0x7e && c != '"' && c != '\\';
  });
  if (!valid_chars) return false;
  if (uri.starts_with("files/")) {
    const auto id = uri.substr(6);
    return token(id) && id != "." && id.find("..") == std::string_view::npos;
  }
  std::size_t prefix = 0;
  if (uri.starts_with("https://")) prefix = 8;
  else if (uri.starts_with("gs://")) prefix = 5;
  else return false;
  return uri.size() > prefix && uri[prefix] != '/';
}
bool valid_image_mime(std::string_view mime) noexcept {
  return !mime.empty() && mime.find_first_of("#%") == std::string_view::npos && mime_kind(mime) == MediaKind::Image;
}
bool has_non_whitespace(std::string_view text) noexcept {
  return std::any_of(text.begin(), text.end(), [](char c) {
    return c != ' ' && c != '\t' && c != '\r' && c != '\n';
  });
}
std::optional<Count> counter(json::Value value) {
  if (!value.is_uint()) return std::nullopt;
  return Count{value.as_uint(), Evidence::Reported};
}
const descriptor::EndpointFact* fact_of(const descriptor::ValidatedDescriptor& descriptor,
                                          Endpoint selected = Endpoint::Auto) {
  std::string_view endpoint;
  if (selected == Endpoint::OpenAILive) endpoint = "live_sessions";
  else if (selected == Endpoint::OpenAITranslations) endpoint = "realtime_translations";
  else endpoint = descriptor.family() == "google.interactions" ? "live_interactions" : "realtime";
  return descriptor.policy()->endpoint(endpoint, descriptor.base_url());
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
bool has_translation_setup_fields(const Setup& setup) noexcept {
  return setup.target_language.has_value() || setup.echo_target_language.has_value() ||
         setup.noise_reduction.has_value() || setup.output_speed.has_value();
}
bool has_google_live_transcription_options(const Setup& setup) noexcept {
  return !setup.transcription_language_codes.empty() || !setup.transcription_vocabulary.empty();
}
std::optional<Error> validate_google_bidi_extras(const descriptor::ValidatedDescriptor& descriptor,
                                                 const Setup& setup) {
  if (setup.noise_reduction || setup.output_speed)
    return unsupported(reason::realtime_request::translation_setup_invalid);
  if (setup.target_language || setup.echo_target_language) {
    if (setup.target_language && !valid_target_language(*setup.target_language))
      return bad(reason::realtime_request::target_language_invalid);
    if (setup.output.size() != 1 || setup.output.front() != Modality::Audio ||
        !setup.instructions.empty() || !setup.tools.empty())
      return bad(reason::realtime_request::translation_setup_invalid);
  }
  if (has_google_live_transcription_options(setup)) {
    if (!setup.input_transcription && !setup.output.empty())
      return bad(reason::realtime_request::transcription_config_invalid);
    const auto& resources = descriptor.policy()->resources();
    if (setup.transcription_language_codes.size() > 32 ||
        setup.transcription_language_codes.size() > resources.request_parts)
      return bad(reason::realtime_request::transcription_config_invalid);
    {
      std::set<std::string_view> seen;
      for (const auto& code : setup.transcription_language_codes)
        if (!valid_target_language(code) || !seen.insert(code).second)
          return bad(reason::realtime_request::transcription_config_invalid);
    }
    if (descriptor::over_limit(descriptor, "transcription_vocabulary", setup.transcription_vocabulary.size()) ||
        setup.transcription_vocabulary.size() > resources.request_parts)
      return bad(reason::realtime_request::transcription_config_invalid);
    {
      std::set<std::string_view> seen;
      for (const auto& term : setup.transcription_vocabulary) {
        if (term.empty() || term.size() > 256 || !media_input::valid_utf8(term))
          return bad(reason::realtime_request::transcription_config_invalid);
        bool has_non_space = false;
        for (std::size_t i = 0; i < term.size(); ++i) {
          const auto c = static_cast<unsigned char>(term[i]);
          if (c < 0x20 || c == 0x7f) return bad(reason::realtime_request::transcription_config_invalid);
          if (c == 0xc2 && i + 1 < term.size()) {
            const auto next = static_cast<unsigned char>(term[i + 1]);
            if (next >= 0x80 && next <= 0x9f) return bad(reason::realtime_request::transcription_config_invalid);
          }
          if (c != ' ') has_non_space = true;
        }
        if (!has_non_space || !seen.insert(term).second)
          return bad(reason::realtime_request::transcription_config_invalid);
      }
    }
  }
  return std::nullopt;
}
bool has_translation_update_fields(const UpdateConfig& update) noexcept {
  return update.target_language.has_value() || update.voice.has_value() || update.noise_reduction.has_value() ||
         update.output_speed.has_value() || update.input_transcription.has_value() ||
         update.transcription_model.has_value();
}
std::string format_speed(double value) {
  char buf[64];
  const auto [ptr, ec] = std::to_chars(buf, buf + sizeof buf, value);
  if (ec != std::errc{}) return "1";
  return std::string(buf, ptr);
}
// The format of `formats` a setup names; the first when it names none.
const descriptor::AudioFormatFact* format_of(const std::vector<descriptor::AudioFormatFact>& formats, std::string_view mime) {
  if (mime.empty()) return formats.empty() ? nullptr : &formats.front();
  const auto found = std::find_if(formats.begin(), formats.end(), [&](const descriptor::AudioFormatFact& format) { return format.mime == mime; });
  return found == formats.end() ? nullptr : &*found;
}
// A turn's usage keeps what the provider reports beside the totals: the tokens of each modality, and the counts that
// have no typed place. The same key as the chat codecs use where there is one.
void modality_counts(json::Value usage, std::string_view key, Usage& value) {
  const auto details = usage.get(key);
  if (!details.is_array()) return;
  for (auto item : details.elements())
    if (const auto modality = item.get("modality"); modality.is_string())
      if (const auto count = counter(item.get("tokenCount"))) value.extra[std::string(key) + "." + std::string(modality.as_string())] = *count;
}
Usage google_usage(json::Value usage) {
  Usage value;
  value.input_total = counter(usage.get("promptTokenCount"));
  value.output_total = counter(usage.get("responseTokenCount"));
  value.total = counter(usage.get("totalTokenCount"));
  value.cache_read = counter(usage.get("cachedContentTokenCount"));
  // Live's total leaves the thoughts out, so they are not a share of the output as they are in a chat usage.
  for (const auto key : {"thoughtsTokenCount", "toolUsePromptTokenCount"})
    if (const auto count = counter(usage.get(key))) value.extra[key] = *count;
  for (const auto key : {"promptTokensDetails", "cacheTokensDetails", "responseTokensDetails", "toolUsePromptTokensDetails"}) modality_counts(usage, key, value);
  // For pricing: the input's image tokens, which bill at their own rate (pricing::realtime_image_tokens).
  if (const auto image = value.extra.find("promptTokensDetails.IMAGE"); image != value.extra.end()) value.extra[std::string(pricing::realtime_image_tokens)] = image->second;
  value.stage = UsageStage::Final;
  return value;
}
bool quote_into(std::string_view text, std::string& quoted) {
  quoted = json::quote(text);
  return !quoted.empty();
}
std::optional<Count> read_usage_count(json::Value node, std::string_view name, Usage& out) {
  if (!node.valid() || node.is_null()) return std::nullopt;
  if (node.is_uint()) return Count{node.as_uint(), Evidence::Reported};
  out.quality = UsageQuality::Inconsistent;
  out.conflicts.push_back({std::string(name), "usage counter must be a non-negative integer"});
  return std::nullopt;
}
Usage interactions_usage(json::Value usage, bool final) {
  Usage value;
  value.input_total = read_usage_count(usage.get("total_input_tokens"), "total_input_tokens", value);
  const auto response = read_usage_count(usage.get("total_output_tokens"), "total_output_tokens", value);
  value.reasoning = read_usage_count(usage.get("total_thought_tokens"), "total_thought_tokens", value);
  if (response && value.reasoning) {
    if (value.reasoning->value <= std::numeric_limits<std::uint64_t>::max() - response->value) {
      value.output_total = Count{response->value + value.reasoning->value, Evidence::Derived};
    } else {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"output_total", "usage arithmetic overflow"});
    }
  } else if (response) {
    value.output_total = response;
  } else if (value.reasoning) {
    value.output_total = Count{value.reasoning->value, Evidence::Derived};
  }
  value.cache_read = read_usage_count(usage.get("total_cached_tokens"), "total_cached_tokens", value);
  if (value.input_total && value.cache_read) {
    if (value.cache_read->value > value.input_total->value) {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"cache_read", "cached input exceeds input total"});
    } else {
      value.input_uncached = Count{value.input_total->value - value.cache_read->value, Evidence::Derived};
    }
  }
  const auto tool = read_usage_count(usage.get("total_tool_use_tokens"), "total_tool_use_tokens", value);
  if (tool && value.input_total && tool->value > value.input_total->value) {
    value.quality = UsageQuality::Inconsistent;
    value.conflicts.push_back({"total_tool_use_tokens", "tool-use prompt subset exceeds input"});
  }
  value.provider_reported_total = read_usage_count(usage.get("total_tokens"), "total_tokens", value);
  if (value.input_total && value.output_total) {
    if (value.output_total->value <= std::numeric_limits<std::uint64_t>::max() - value.input_total->value) {
      value.total = Count{value.input_total->value + value.output_total->value, Evidence::Derived};
    } else {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"total", "usage arithmetic overflow"});
    }
  } else if (value.provider_reported_total) {
    value.total = value.provider_reported_total;
  }
  if (value.total && value.provider_reported_total && value.total->value != value.provider_reported_total->value) {
    value.quality = UsageQuality::Inconsistent;
    value.conflicts.push_back({"total", "reported total disagrees with input plus responses plus thoughts"});
  }
  auto flatten = [&](auto& self, json::Value node, const std::string& path) -> void {
    if (node.is_object()) {
      for (auto member : node.members()) {
        if (path.empty() && (member.key == "total_input_tokens" || member.key == "total_thought_tokens" ||
                             member.key == "total_cached_tokens" || member.key == "total_tokens"))
          continue;
        self(self, member.value, path.empty() ? std::string(member.key) : path + "." + std::string(member.key));
      }
    } else if (node.is_array()) {
      for (std::size_t i = 0; i < node.size(); ++i) {
        const auto item = node.at(i), modality = item.get("modality");
        if (!item.is_object() || !modality.is_string() || modality.as_string().empty()) {
          self(self, item, path + "." + std::to_string(i));
          continue;
        }
        const auto keyed = path + "." + std::string(modality.as_string());
        if (value.extra.contains(keyed)) {
          value.quality = UsageQuality::Inconsistent;
          value.conflicts.push_back({keyed, "duplicate modality in usage breakdown"});
          continue;
        }
        for (auto member : item.members())
          if (member.key != "modality")
            self(self, member.value, member.key == "tokens" ? keyed : keyed + "." + std::string(member.key));
      }
    } else if (node.is_number()) {
      if (const auto count = read_usage_count(node, path, value)) value.extra.emplace(path, *count);
    }
  };
  flatten(flatten, usage, {});
  value.stage = final ? UsageStage::Final : UsageStage::Partial;
  return value;
}
// Every unsigned integer below `node` that has no typed place, by its dotted path (`input_token_details.audio_tokens`).
void leaves(json::Value node, const std::string& path, Usage& value) {
  if (node.is_object()) {
    for (auto member : node.members()) leaves(member.value, path.empty() ? std::string(member.key) : path + "." + std::string(member.key), value);
    return;
  }
  constexpr std::string_view typed[]{"input_tokens", "output_tokens", "total_tokens", "input_token_details.cached_tokens", "output_token_details.reasoning_tokens"};
  if (std::find(std::begin(typed), std::end(typed), path) != std::end(typed)) return;
  if (const auto count = counter(node)) value.extra[path] = *count;
}
Usage openai_usage(json::Value usage) {
  Usage value;
  value.input_total = counter(usage.get("input_tokens"));
  value.output_total = counter(usage.get("output_tokens"));
  value.total = counter(usage.get("total_tokens"));
  value.cache_read = counter(usage.get("input_token_details").get("cached_tokens"));
  value.reasoning = counter(usage.get("output_token_details").get("reasoning_tokens"));
  leaves(usage, {}, value);
  // The input by modality sums to the input total (live turns of 2026-11-20: 726 = 21 + 705 + 0); counters that do not
  // contradict it.
  const auto details = usage.get("input_token_details");
  const auto text = counter(details.get("text_tokens")), audio = counter(details.get("audio_tokens")), image = counter(details.get("image_tokens"));
  if (value.input_total && text && audio && image) {
    const auto most = std::numeric_limits<std::uint64_t>::max();
    const bool fits = audio->value <= most - text->value && image->value <= most - text->value - audio->value;
    if (!fits || text->value + audio->value + image->value != value.input_total->value) {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"input_tokens", "text, audio and image input tokens differ from the input total"});
    }
  }
  value.stage = UsageStage::Final;
  return value;
}
// A Google duration (`10s`, `1.5s`).
std::optional<std::chrono::milliseconds> duration_of(std::string_view text) {
  if (text.size() < 2 || text.back() != 's') return std::nullopt;
  text.remove_suffix(1);
  double seconds = 0;
  try { std::size_t used = 0; seconds = std::stod(std::string(text), &used); if (used != text.size()) return std::nullopt; }
  catch (...) { return std::nullopt; }
  if (!std::isfinite(seconds) || seconds < 0 || seconds > 86400) return std::nullopt;
  return std::chrono::milliseconds(static_cast<std::int64_t>(seconds * 1000));
}
std::shared_ptr<const json::Document> document(std::string_view text, SemanticLimits limits) {
  auto parsed = json::parse(text, {limits.max_content_bytes, limits.max_json_depth});
  if (!std::holds_alternative<json::Document>(parsed)) return nullptr;
  return std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
}

// A failure of the session the server's messages caused.
Error reject(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  return error;
}
// One model turn, assembled into the chat outcome a consumer reads.
class Turn {
 public:
  void audio(std::string_view pcm, std::string_view mime) {
    pcm_.append(pcm);
    if (mime_.empty()) mime_ = std::string(mime);
    active_ = true;
  }
  void text(std::string_view value) { text_.append(value); active_ = true; }
  void transcript(std::string_view value) { transcript_.append(value); active_ = true; }
  void set_transcript(std::string value) { transcript_ = std::move(value); active_ = true; }
  void tool_call(std::string id, std::string name, std::string arguments) { calls_.push_back({std::move(id), std::move(name), std::move(arguments)}); active_ = true; }
  void usage(Usage usage) { usage_ = std::move(usage); }
  // A transcription session's turn is the user's utterance.
  void user_text(std::string_view value) { text_.append(value); role_ = Role::User; active_ = true; }
  bool active() const { return active_; }
  // The turn as a Completion, through the accumulator so it keeps the chat invariants; then a fresh turn.
  std::variant<Completion, Error> commit(std::string id, StopReason stop, SemanticLimits limits, ServedModel model) {
    Accumulator accumulator(limits);
    accumulator.served_model(std::move(model));
    std::uint32_t local = 0;
    std::uint64_t order = 0;
    bool ok = accumulator.accept(Begin{id}) && accumulator.accept(MessageBegin{{0}, id.empty() ? std::nullopt : std::optional<std::string>(id), role_, nullptr});
    const auto part = [&](PartKind kind, PartHeader header, std::string_view bytes) {
      const LocalId at{++local};
      ok = ok && accumulator.accept(PartBegin{{0}, at, kind, std::move(header), order++}) &&
           (bytes.empty() || accumulator.accept(PartDelta{at, {kind, bytes}})) && accumulator.accept(PartSeal{at, {}});
    };
    if (!text_.empty()) part(PartKind::Text, {}, text_);
    if (!pcm_.empty()) {
      PartHeader header;
      header.media.kind = MediaKind::Audio;
      header.media.source = MediaSource::Inline;
      header.media.mime = mime_;
      header.media.transcript = transcript_;
      const auto encoded = base64_encode(pcm_);
      part(PartKind::Media, std::move(header), encoded);
    } else if (!transcript_.empty()) {
      part(PartKind::Text, {}, transcript_);
    }
    for (auto& call : calls_) {
      PartHeader header;
      header.wire_id = call.id;
      header.name = call.name;
      part(PartKind::ToolCall, std::move(header), call.arguments.empty() ? std::string_view("{}") : std::string_view(call.arguments));
    }
    ok = ok && accumulator.accept(UsageUpdate{usage_}) && accumulator.accept(Stop{std::move(stop)}) && accumulator.accept(MessageSeal{{0}}) &&
         accumulator.accept(Commit{"realtime.turn"});
    *this = Turn{};
    if (!accumulator.outcome()) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::turn_unassembled);
    if (auto* failure = std::get_if<Failure>(&*accumulator.outcome())) return failure->error;
    (void)ok;
    return std::get<Completion>(*accumulator.outcome());
  }
 private:
  struct Call { std::string id, name, arguments; };
  std::string pcm_, mime_, text_, transcript_;
  std::vector<Call> calls_;
  Usage usage_;
  Role role_ = Role::Assistant;
  bool active_ = false;
};


// A codec and the audio formats of its endpoint's fact: the ones a session may choose, and the ones it chose.
class FormatCodec : public Codec {
 public:
  std::uint32_t input_rate() const noexcept override { return input_.rate; }
  std::uint32_t input_bytes_per_second() const noexcept override { return input_.rate * input_.sample_bytes; }
 protected:
  FormatCodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact, SemanticLimits limits)
      : inputs_(fact.audio_input), outputs_(fact.audio_output), input_(inputs_.front()), output_(outputs_.front()), limits_(limits),
        descriptor_(descriptor) {}
  // The model of a turn: the setup's, and the one the provider reports serving, classified as a chat response's is.
  ServedModel served() const { return ServedModel{requested_, reported_, served::relation(descriptor_, requested_, reported_)}; }
  std::optional<Error> choose(const Setup& setup) {
    requested_ = setup.model;
    const auto* in = format_of(inputs_, setup.input_audio);
    const auto* out = format_of(outputs_, setup.output_audio);
    if (!in || !out) return bad(reason::realtime_request::audio_format_invalid);
    input_ = *in;
    output_ = *out;
    return std::nullopt;
  }
  // The `format` member of an OpenAI session: the media type, and the sample rate when the type names one.
  static std::string wire_format(const descriptor::AudioFormatFact& format) {
    const auto semicolon = format.mime.find(';');
    std::string out = "{\"type\":" + json::quote(format.mime.substr(0, semicolon));
    if (semicolon != std::string::npos) out += ",\"rate\":" + std::to_string(format.rate);
    return out + "}";
  }
  std::vector<descriptor::AudioFormatFact> inputs_, outputs_;
  descriptor::AudioFormatFact input_, output_;
  SemanticLimits limits_;
  descriptor::ValidatedDescriptor descriptor_;
  // The setup's model, and the model the provider names for the session (empty: none named).
  std::string requested_, reported_;
};

// Google Live (`BidiGenerateContent`): one JSON object per message, either way.
class GoogleCodec final : public FormatCodec {
 public:
  GoogleCodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact, SemanticLimits limits) : FormatCodec(descriptor, fact, limits) {}
  std::variant<std::vector<Frame>, Error> open(const Setup& setup) override {
    if (auto err = validate_google_bidi_extras(descriptor_, setup)) return *err;
    if (auto error = choose(setup)) return *error;
    if (!setup.turn_detection) return unsupported(reason::realtime_request::turn_detection_unsupported);
    // A transcription model answers in text only; it refuses AUDIO.
    transcribing_ = setup.output.empty();
    const auto& resources = descriptor_.policy()->resources();
    std::string out;
    json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
    w.raw("{\"setup\":{\"model\":").quoted("models/" + setup.model).raw(",\"generationConfig\":{\"responseModalities\":[");
    for (std::size_t i = 0; i < setup.output.size(); ++i)
      w.raw(i ? "," : "").raw(setup.output[i] == Modality::Audio ? "\"AUDIO\"" : "\"TEXT\"");
    if (transcribing_) w.raw("\"TEXT\"");
    w.raw("]");
    if (!setup.voice.empty())
      w.raw(",\"speechConfig\":{\"voiceConfig\":{\"prebuiltVoiceConfig\":{\"voiceName\":").quoted(setup.voice).raw("}}}");
    if (setup.target_language || setup.echo_target_language) {
      w.raw(",\"translationConfig\":{");
      bool tc_comma = false;
      if (setup.target_language) {
        w.raw("\"targetLanguageCode\":").quoted(*setup.target_language);
        tc_comma = true;
      }
      if (setup.echo_target_language) {
        if (tc_comma) w.raw(",");
        w.raw(*setup.echo_target_language ? "\"echoTargetLanguage\":true" : "\"echoTargetLanguage\":false");
      }
      w.raw("}");
    }
    w.raw("}");
    if (!setup.instructions.empty())
      w.raw(",\"systemInstruction\":{\"parts\":[{\"text\":").quoted(setup.instructions).raw("}],\"role\":\"user\"}");
    if (setup.input_transcription || transcribing_) {
      w.raw(",\"inputAudioTranscription\":{");
      bool tx_comma = false;
      if (!setup.transcription_language_codes.empty()) {
        w.raw("\"languageCodes\":[");
        for (std::size_t i = 0; i < setup.transcription_language_codes.size(); ++i) {
          if (i) w.raw(",");
          w.quoted(setup.transcription_language_codes[i]);
        }
        w.raw("]");
        tx_comma = true;
      }
      if (!setup.transcription_vocabulary.empty()) {
        if (tx_comma) w.raw(",");
        w.raw("\"customVocabulary\":[");
        for (std::size_t i = 0; i < setup.transcription_vocabulary.size(); ++i) {
          if (i) w.raw(",");
          w.quoted(setup.transcription_vocabulary[i]);
        }
        w.raw("]");
      }
      w.raw("}");
    }
    if (setup.output_transcription) w.raw(",\"outputAudioTranscription\":{}");
    if (setup.resume) {
      if (setup.resume->empty()) w.raw(",\"sessionResumption\":{}");
      else w.raw(",\"sessionResumption\":{\"handle\":").quoted(*setup.resume).raw("}");
    }
    if (!setup.tools.empty()) {
      w.raw(",\"tools\":[{\"functionDeclarations\":[");
      for (std::size_t i = 0; i < setup.tools.size(); ++i) {
        const auto& tool = setup.tools[i];
        w.raw(i ? "," : "").raw("{\"name\":").quoted(tool.name).raw(",\"description\":").quoted(tool.description);
        if (tool.parameters) w.raw(",\"parameters\":").value(tool.parameters->root(), 5);
        w.raw("}");
      }
      w.raw("]}]");
    }
    if (setup.extensions)
      for (auto member : setup.extensions->root().members())
        w.raw(",").quoted(member.key).raw(":").value(member.value, 2);
    w.raw("}}");
    if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
    return std::vector<Frame>{{false, std::move(out)}};
  }
  std::variant<std::vector<Frame>, Error> encode(const Command& command) override {
    if (const auto* audio = std::get_if<Audio>(&command))
      return std::vector<Frame>{{false, "{\"realtimeInput\":{\"audio\":{\"data\":\"" + base64_encode(audio->pcm) + "\",\"mimeType\":" + json::quote(input_.mime) + "}}}"}};
    if (std::holds_alternative<EndAudio>(command)) return std::vector<Frame>{{false, "{\"realtimeInput\":{\"audioStreamEnd\":true}}"}};
    if (const auto* text = std::get_if<Text>(&command))
      return std::vector<Frame>{{false, "{\"clientContent\":{\"turns\":[{\"role\":\"user\",\"parts\":[{\"text\":" + json::quote(text->text) + "}]}],\"turnComplete\":true}}"}};
    if (const auto* result = std::get_if<ToolResult>(&command)) {
      if (!token(result->call_id) || result->name.empty()) return bad(reason::realtime_request::tool_result_invalid);
      return std::vector<Frame>{{false, "{\"toolResponse\":{\"functionResponses\":[{\"id\":" + json::quote(result->call_id) + ",\"name\":" + json::quote(result->name) +
                                            ",\"response\":" + (result->output ? result->output->root().dump() : std::string("{}")) + "}]}}"}};
    }
    // Google answers by itself.
    if (std::holds_alternative<Respond>(command)) return std::vector<Frame>{};
    if (std::holds_alternative<Cancel>(command)) return unsupported(reason::realtime_request::cancel_unsupported);
    if (std::holds_alternative<VideoFrame>(command)) return unsupported(reason::realtime_request::video_unsupported);
    return unsupported(reason::realtime_request::command_unsupported);
  }
  std::variant<std::vector<Event>, Error> decode(bool, std::string_view data) override {
    auto wire = document(data, limits_);
    if (!wire || !wire->root().is_object()) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
    const auto root = wire->root();
    std::vector<Event> events;
    // A tool-call turn is committed by the message that ends it, which carries its usage; content of another turn
    // closes it first.
    if (held_ && starts_turn(root))
      if (auto error = commit(events, StopReason{StopKind::ToolUse, "tool_call"})) return *error;
    // Google also sends empty messages while a session idles.
    bool modelled = root.size() == 0;
    if (root.get("setupComplete").valid()) { events.push_back(Ready{}); modelled = true; }
    if (const auto activity = root.get("voiceActivity").get("type"); activity.is_string()) {
      modelled = true;
      if (activity.as_string() == "ACTIVITY_START") events.push_back(SpeechStarted{});
      else if (activity.as_string() == "ACTIVITY_END") events.push_back(SpeechStopped{});
    }
    // Usage comes with the message that ends a turn; the turn keeps the latest.
    if (const auto usage = root.get("usageMetadata"); usage.is_object()) {
      turn_.usage(google_usage(usage));
      modelled = true;
    }
    bool interrupted = false, complete = false;
    if (const auto content = root.get("serverContent"); content.is_object()) {
      modelled = true;
      if (const auto parts = content.get("modelTurn").get("parts"); parts.is_array()) {
        for (auto part : parts.elements()) {
          if (const auto inline_data = part.get("inlineData"); inline_data.is_object()) {
            std::string pcm;
            if (!base64_decode(text_of(inline_data.get("data")), pcm)) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
            const auto mime = text_of(inline_data.get("mimeType"));
            turn_.audio(pcm, mime);
            events.push_back(AudioDelta{std::move(pcm), mime});
          } else if (part.get("text").is_string()) {
            turn_.text(part.get("text").as_string());
            events.push_back(TextDelta{std::string(part.get("text").as_string())});
          }
        }
      }
      if (const auto interim = content.get("interimInputTranscription").get("text"); interim.is_string())
        events.push_back(Transcript{true, std::string(interim.as_string()), true});
      if (const auto input = content.get("inputTranscription").get("text"); input.is_string()) {
        events.push_back(Transcript{true, std::string(input.as_string())});
        if (transcribing_) {
          turn_.user_text(input.as_string());
          if (auto error = commit(events, StopReason{StopKind::EndTurn, "transcribed"})) return *error;
        }
      }
      if (const auto output = content.get("outputTranscription").get("text"); output.is_string()) {
        turn_.transcript(output.as_string());
        events.push_back(Transcript{false, std::string(output.as_string())});
      }
      interrupted = content.get("interrupted").is_bool() && content.get("interrupted").as_bool();
      complete = content.get("turnComplete").is_bool() && content.get("turnComplete").as_bool();
    }
    if (const auto call = root.get("toolCall").get("functionCalls"); call.is_array()) {
      modelled = true;
      for (auto item : call.elements()) {
        const auto args = item.get("args");
        auto arguments = args.valid() ? document(args.dump(), limits_) : document("{}", limits_);
        turn_.tool_call(text_of(item.get("id")), text_of(item.get("name")), args.valid() ? args.dump() : "{}");
        events.push_back(ToolCallEvent{text_of(item.get("id")), text_of(item.get("name")), std::move(arguments)});
      }
      // The model waits for the results: its turn ends with the calls, and Google ends it with `turnComplete` and the
      // turn's usage in a message of its own, a moment later.
      held_ = true;
    }
    if (interrupted) {
      events.push_back(TurnAborted{});
      if (auto error = commit(events, StopReason{StopKind::Unknown, "interrupted"})) return *error;
    } else if (complete) {
      const bool calls = held_;
      if (auto error = commit(events, calls ? StopReason{StopKind::ToolUse, "tool_call"} : StopReason{StopKind::EndTurn, "turn_complete"})) return *error;
    }
    if (const auto cancelled = root.get("toolCallCancellation").get("ids"); cancelled.is_array()) {
      modelled = true;
      ToolCallsCancelled event;
      for (auto id : cancelled.elements()) event.ids.push_back(text_of(id));
      events.push_back(std::move(event));
    }
    if (const auto update = root.get("sessionResumptionUpdate"); update.is_object()) {
      modelled = true;
      events.push_back(ResumptionUpdate{text_of(update.get("newHandle")), update.get("resumable").is_bool() && update.get("resumable").as_bool()});
    }
    if (const auto away = root.get("goAway"); away.is_object()) {
      modelled = true;
      events.push_back(DrainNotice{duration_of(text_of(away.get("timeLeft")))});
    }
    if (!modelled) events.push_back(Unmodelled{wire});
    return events;
  }
  std::variant<std::vector<Event>, Error> finish() override {
    std::vector<Event> events;
    if (held_)
      if (auto error = commit(events, StopReason{StopKind::ToolUse, "tool_call"})) return *error;
    return events;
  }
 private:
  // Whether a server message carries the content of a turn, as opposed to ending one or reporting on the session.
  static bool starts_turn(json::Value root) {
    if (root.get("toolCall").valid()) return true;
    const auto content = root.get("serverContent");
    return content.is_object() && (content.get("modelTurn").valid() || content.get("inputTranscription").valid() || content.get("outputTranscription").valid() ||
                                   content.get("interimInputTranscription").valid() || (content.get("interrupted").is_bool() && content.get("interrupted").as_bool()));
  }
  std::optional<Error> commit(std::vector<Event>& events, StopReason stop) {
    held_ = false;
    if (!turn_.active()) return std::nullopt;
    auto turn = turn_.commit({}, std::move(stop), limits_, served());
    if (auto* error = std::get_if<Error>(&turn)) return *error;
    events.push_back(TurnCommitted{std::move(std::get<Completion>(turn))});
    return std::nullopt;
  }
  Turn turn_;
  bool transcribing_ = false;
  // The turn holds tool calls and waits for the message that ends it.
  bool held_ = false;
};

// OpenAI Realtime (`/v1/realtime`): typed JSON events, either way.
class OpenAICodec final : public FormatCodec {
 public:
  OpenAICodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact, SemanticLimits limits) : FormatCodec(descriptor, fact, limits) {}
  std::variant<std::vector<Frame>, Error> open(const Setup& setup) override {
    if (has_translation_setup_fields(setup)) return unsupported(reason::realtime_request::translation_setup_invalid);
    if (has_google_live_transcription_options(setup)) return unsupported(reason::realtime_request::transcription_config_invalid);
    if (auto error = choose(setup)) return *error;
    transcribing_ = setup.output.empty();
    if (transcribing_) {
      // The transcription model takes no turn detection: the host ends each utterance with EndAudio.
      std::string session = "{\"type\":\"transcription\",\"audio\":{\"input\":{\"format\":" + wire_format(input_) + ","
                            "\"transcription\":{\"model\":" + json::quote(setup.model) + "},\"turn_detection\":null}}";
      if (setup.extensions) for (auto member : setup.extensions->root().members()) session += "," + json::quote(member.key) + ":" + member.value.dump();
      return std::vector<Frame>{{false, "{\"type\":\"session.update\",\"session\":" + session + "}}"}};
    }
    std::string session = "{\"type\":\"realtime\"";
    if (!setup.instructions.empty()) session += ",\"instructions\":" + json::quote(setup.instructions);
    session += ",\"output_modalities\":[";
    for (std::size_t i = 0; i < setup.output.size(); ++i) session.append(i ? "," : "").append(setup.output[i] == Modality::Audio ? "\"audio\"" : "\"text\"");
    session += "],\"audio\":{\"input\":{\"format\":" + wire_format(input_);
    if (setup.input_transcription) {
      if (setup.transcription_model.empty()) return bad(reason::realtime_request::transcription_model_required);
      session += ",\"transcription\":{\"model\":" + json::quote(setup.transcription_model) + "}";
    }
    // Without turn detection the host ends each utterance (EndAudio) and asks for each answer (Respond).
    if (!setup.turn_detection) session += ",\"turn_detection\":null";
    session += "},\"output\":{\"format\":" + wire_format(output_);
    if (!setup.voice.empty()) session += ",\"voice\":" + json::quote(setup.voice);
    session += "}}";
    if (!setup.tools.empty()) {
      session += ",\"tools\":[";
      for (std::size_t i = 0; i < setup.tools.size(); ++i) {
        const auto& tool = setup.tools[i];
        session.append(i ? "," : "").append("{\"type\":\"function\",\"name\":").append(json::quote(tool.name)).append(",\"description\":").append(json::quote(tool.description));
        if (tool.parameters) session.append(",\"parameters\":").append(tool.parameters->root().dump());
        session += "}";
      }
      session += "]";
    }
    if (setup.extensions) for (auto member : setup.extensions->root().members()) session += "," + json::quote(member.key) + ":" + member.value.dump();
    if (setup.resume) return unsupported(reason::realtime_request::resume_unsupported);
    return std::vector<Frame>{{false, "{\"type\":\"session.update\",\"session\":" + session + "}}"}};
  }
  std::variant<std::vector<Frame>, Error> encode(const Command& command) override {
    if (const auto* audio = std::get_if<Audio>(&command))
      return std::vector<Frame>{{false, "{\"type\":\"input_audio_buffer.append\",\"audio\":\"" + base64_encode(audio->pcm) + "\"}"}};
    if (std::holds_alternative<EndAudio>(command)) return std::vector<Frame>{{false, "{\"type\":\"input_audio_buffer.commit\"}"}};
    if (const auto* text = std::get_if<Text>(&command))
      return std::vector<Frame>{{false, "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":\"input_text\",\"text\":" +
                                            json::quote(text->text) + "}]}}"}};
    if (const auto* result = std::get_if<ToolResult>(&command)) {
      if (!token(result->call_id)) return bad(reason::realtime_request::tool_result_invalid);
      // OpenAI takes the output as a string.
      return std::vector<Frame>{{false, "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"function_call_output\",\"call_id\":" + json::quote(result->call_id) +
                                            ",\"output\":" + json::quote(result->output ? result->output->root().dump() : std::string("{}")) + "}}"}};
    }
    if (std::holds_alternative<Respond>(command)) return std::vector<Frame>{{false, "{\"type\":\"response.create\"}"}};
    if (std::holds_alternative<Cancel>(command)) return std::vector<Frame>{{false, "{\"type\":\"response.cancel\"}"}};
    if (std::holds_alternative<VideoFrame>(command)) return unsupported(reason::realtime_request::video_unsupported);
    return unsupported(reason::realtime_request::command_unsupported);
  }
  std::variant<std::vector<Event>, Error> decode(bool, std::string_view data) override {
    auto wire = document(data, limits_);
    if (!wire || !wire->root().is_object() || !wire->root().get("type").is_string()) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
    const auto root = wire->root();
    const auto type = root.get("type").as_string();
    std::vector<Event> events;
    if (type == "session.created") {
      events.push_back(Ready{text_of(root.get("session").get("id"))});
      if (const auto model = root.get("session").get("model"); model.is_string()) reported_ = std::string(model.as_string());
    }
    else if (type == "error") {
      const auto error = root.get("error");
      Error value = reject(ErrorKind::RemoteFailure, reason::realtime::session_provider_error);
      value.vendor_code = text_of(error.get("code"));
      events.push_back(ProviderError{std::move(value)});
    } else if (type == "input_audio_buffer.speech_started") events.push_back(SpeechStarted{});
    else if (type == "input_audio_buffer.speech_stopped") events.push_back(SpeechStopped{});
    else if (type == "conversation.item.input_audio_transcription.delta") {
      auto& so_far = partial_[text_of(root.get("item_id"))];
      so_far += text_of(root.get("delta"));
      events.push_back(Transcript{true, so_far, true});
    } else if (type == "conversation.item.input_audio_transcription.completed") {
      partial_.erase(text_of(root.get("item_id")));
      const auto transcript = text_of(root.get("transcript"));
      events.push_back(Transcript{true, transcript});
      if (transcribing_) {
        turn_.user_text(transcript);
        if (const auto usage = root.get("usage"); usage.is_object()) turn_.usage(openai_usage(usage));
        auto turn = turn_.commit(text_of(root.get("item_id")), StopReason{StopKind::EndTurn, "transcribed"}, limits_, served());
        if (auto* error = std::get_if<Error>(&turn)) return *error;
        events.push_back(TurnCommitted{std::move(std::get<Completion>(turn))});
      }
    }
    else if (type == "response.created") {
      response_ = text_of(root.get("response").get("id"));
      if (const auto model = root.get("response").get("model"); model.is_string()) reported_ = std::string(model.as_string());
    }
    else if (type == "response.output_audio.delta") {
      std::string pcm;
      if (!base64_decode(text_of(root.get("delta")), pcm)) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
      turn_.audio(pcm, output_.mime);
      events.push_back(AudioDelta{std::move(pcm), output_.mime});
    } else if (type == "response.output_text.delta") {
      turn_.text(text_of(root.get("delta")));
      events.push_back(TextDelta{text_of(root.get("delta"))});
    } else if (type == "response.output_audio_transcript.delta") {
      turn_.transcript(text_of(root.get("delta")));
      events.push_back(Transcript{false, text_of(root.get("delta"))});
    } else if (type == "response.output_audio_transcript.done") {
      turn_.set_transcript(text_of(root.get("transcript")));
    } else if (type == "response.function_call_arguments.done") {
      const auto arguments = text_of(root.get("arguments"));
      turn_.tool_call(text_of(root.get("call_id")), text_of(root.get("name")), arguments);
      events.push_back(ToolCallEvent{text_of(root.get("call_id")), text_of(root.get("name")), document(arguments.empty() ? "{}" : arguments, limits_)});
    } else if (type == "response.done") {
      const auto response = root.get("response");
      const auto status = text_of(response.get("status"));
      if (const auto usage = response.get("usage"); usage.is_object()) turn_.usage(openai_usage(usage));
      if (status == "cancelled") events.push_back(TurnAborted{});
      // `error`, `failed` and `cancelled` are failure-class statuses (`incomplete` is read by its reason below). All
      // but `cancelled`, which aborts the turn, are the provider's error.
      const bool failure_class = status != "incomplete" && descriptor::failure_stop(status);
      if (failure_class && status != "cancelled") {
        events.push_back(ProviderError{reject(ErrorKind::RemoteFailure, reason::realtime::session_provider_error)});
        // Apart from `failed`, whose turn is committed below, such a response commits no turn, and what it carried
        // does not reach the next one.
        if (status != "failed") {
          turn_ = Turn{};
          return events;
        }
      }
      // A realtime response has no stop table: its lifecycle statuses are mapped here. An incomplete response is read
      // by the reason its status_details state, so a blocked response is not a truncated one, and is MaxTokens when it
      // states none. Any other status, or a reason the codec does not know, is Unknown with that value as its raw
      // stop, never EndTurn.
      std::string raw = status == "cancelled" ? "interrupted" : status;
      StopKind kind = status == "completed" ? StopKind::EndTurn : StopKind::Unknown;
      if (status == "incomplete") {
        kind = StopKind::MaxTokens;
        if (const auto reason = response.get("status_details").get("reason"); reason.is_string() && !reason.as_string().empty()) {
          raw = std::string(reason.as_string());
          kind = raw == "max_output_tokens" ? StopKind::MaxTokens : raw == "content_filter" ? StopKind::ContentFilter : StopKind::Unknown;
        }
      }
      // A stop the codec cannot name ends a turn even without content, so that it is delivered.
      const bool unnamed = kind == StopKind::Unknown && !raw.empty() && !failure_class;
      if (turn_.active() || status == "completed" || unnamed) {
        auto turn = turn_.commit(text_of(response.get("id")), StopReason{kind, raw}, limits_, served());
        if (auto* error = std::get_if<Error>(&turn)) return *error;
        events.push_back(TurnCommitted{std::move(std::get<Completion>(turn))});
      }
    } else if (type.starts_with("session.") || type.starts_with("input_audio_buffer.") || type.starts_with("conversation.") ||
               type.starts_with("response.") || type == "rate_limits.updated") {
      // Bookkeeping the session carries for the provider's own clients; the turn events above cover what it says.
    } else {
      events.push_back(Unmodelled{wire});
    }
    return events;
  }
 private:
  Turn turn_;
  std::string response_;
  bool transcribing_ = false;
  // Each utterance's transcript so far, by item, while OpenAI streams it.
  std::map<std::string, std::string> partial_;
};

// Google Live Interactions (`/v1beta/interactions/live`): turnless full-duplex `event_type` messages with
// optional `{"events":[...]}` batching. Reusable over WebSocket or host-supplied WebRTC DataChannels.
class GoogleLiveInteractionsCodec final : public FormatCodec {
 public:
  GoogleLiveInteractionsCodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact, SemanticLimits limits)
      : FormatCodec(descriptor, fact, limits) {}
  std::variant<std::vector<Frame>, Error> open(const Setup& setup) override {
    if (has_translation_setup_fields(setup)) return unsupported(reason::realtime_request::translation_setup_invalid);
    if (has_google_live_transcription_options(setup)) return unsupported(reason::realtime_request::transcription_config_invalid);
    if (auto error = choose(setup)) return *error;
    if (setup.output.empty()) return bad(reason::realtime_request::transcription_setup_invalid);
    if (setup.resume) return unsupported(reason::realtime_request::resume_unsupported);
    if (setup.input_mode && *setup.input_mode != "immediate" && *setup.input_mode != "silent")
      return bad(reason::realtime_request::input_mode_invalid);
    if (setup.interaction_id) {
      if (!interaction_id_valid(*setup.interaction_id)) return bad(reason::realtime_request::interaction_id_invalid);
      std::string quoted_id;
      if (!quote_into(*setup.interaction_id, quoted_id)) return bad(reason::realtime_request::interaction_id_invalid);
      std::string out = "{\"event_type\":\"interaction.connect\",\"id\":" + quoted_id;
      if (setup.connect_background) out += ",\"background\":true";
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (!token(setup.model)) return bad(reason::realtime_request::model_invalid);
    const std::size_t limit = descriptor_.policy()->resources().request_bytes;
    if (setup.voice.size() > 128 || setup.instructions.size() > limit)
      return bad(reason::realtime_request::setup_bounds);
    if (setup.previous_interaction_id && !interaction_id_valid(*setup.previous_interaction_id))
      return bad(reason::realtime_request::interaction_id_invalid);
    if (setup.thinking_level && !token(*setup.thinking_level)) return bad(reason::realtime_request::setup_bounds);
    std::string quoted_inst, quoted_voice, quoted_mode, quoted_prev, quoted_model, quoted_think;
    if (!quote_into(setup.model, quoted_model)) return bad(reason::realtime_request::model_invalid);
    if (!setup.instructions.empty() && !quote_into(setup.instructions, quoted_inst))
      return bad(reason::realtime_request::setup_bounds);
    if (setup.input_mode && !quote_into(*setup.input_mode, quoted_mode))
      return bad(reason::realtime_request::input_mode_invalid);
    if (setup.previous_interaction_id && !quote_into(*setup.previous_interaction_id, quoted_prev))
      return bad(reason::realtime_request::interaction_id_invalid);
    if (!setup.voice.empty() && !quote_into(setup.voice, quoted_voice))
      return bad(reason::realtime_request::setup_bounds);
    if (setup.thinking_level && !quote_into(*setup.thinking_level, quoted_think))
      return bad(reason::realtime_request::setup_bounds);
    if (setup.extensions && !setup.extensions->root().is_object())
      return bad(reason::realtime_request::options_invalid);
    std::string out = "{\"event_type\":\"interaction.create\",\"model\":" + quoted_model +
                      ",\"store\":" + (setup.store.value_or(false) ? "true" : "false");
    if (!setup.instructions.empty()) out += ",\"system_instruction\":" + quoted_inst;
    if (setup.input_mode) out += ",\"input_mode\":" + quoted_mode;
    if (setup.previous_interaction_id) out += ",\"previous_interaction_id\":" + quoted_prev;
    if (!setup.tools.empty()) {
      if (auto err = append_tools(out, setup.tools, limit)) return *err;
    }
    std::string gen_cfg;
    const auto add_gen = [&](std::string_view key, const std::string& val) {
      if (!gen_cfg.empty()) gen_cfg += ',';
      gen_cfg += json::quote(key) + ":" + val;
    };
    if (!setup.voice.empty()) add_gen("speech_config", "[{\"voice\":" + quoted_voice + "}]");
    if (!setup.turn_detection || setup.standby_idle_timeout_seconds) {
      std::string audio_cfg = "{";
      if (!setup.turn_detection) audio_cfg += "\"vad_mode\":\"manual\"";
      if (setup.standby_idle_timeout_seconds) {
        if (audio_cfg.size() > 1) audio_cfg += ',';
        audio_cfg += "\"standby_config\":{\"idle_timeout_seconds\":" + std::to_string(*setup.standby_idle_timeout_seconds) + "}";
      }
      add_gen("audio_config", audio_cfg + "}");
    }
    if (setup.thinking_level) add_gen("thinking_level", quoted_think);
    if (setup.thinking_summaries) add_gen("thinking_summaries", json::quote(*setup.thinking_summaries ? "auto" : "none"));
    if (setup.max_output_tokens) add_gen("max_output_tokens", std::to_string(*setup.max_output_tokens));
    if (!gen_cfg.empty()) out += ",\"generation_config\":{" + gen_cfg + "}";
    if (setup.extensions)
      for (auto member : setup.extensions->root().members()) out += "," + json::quote(member.key) + ":" + member.value.dump();
    return std::vector<Frame>{{false, out + "}"}};
  }
  std::variant<std::vector<Frame>, Error> encode(const Command& command) override {
    if (const auto* audio = std::get_if<Audio>(&command))
      return std::vector<Frame>{{false, "{\"event_type\":\"input.audio.append\",\"data\":\"" + base64_encode(audio->pcm) + "\"}"}};
    if (std::holds_alternative<EndAudio>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"input.audio.stop\"}"}};
    if (std::holds_alternative<ActivityStart>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"input.audio.activity_start\"}"}};
    if (std::holds_alternative<ActivityEnd>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"input.audio.activity_end\"}"}};
    if (const auto* video = std::get_if<VideoFrame>(&command)) {
      std::string qd, qm, qs;
      if (video->data.empty() || !canonical_base64(video->data) || base64_decoded_size(video->data) == 0 ||
          !video->mime_type.starts_with("image/") || !mime_syntax(video->mime_type) || !token(video->stream_id) ||
          !quote_into(video->data, qd) || !quote_into(video->mime_type, qm) || !quote_into(video->stream_id, qs))
        return bad(reason::realtime_request::video_frame_invalid);
      return std::vector<Frame>{{false, "{\"event_type\":\"input.video.append\",\"data\":" + qd +
                                        ",\"mime_type\":" + qm + ",\"stream_id\":" + qs + "}"}};
    }
    if (const auto* text = std::get_if<Text>(&command)) {
      std::string qt;
      if (text->text.size() > descriptor_.policy()->resources().request_bytes || !quote_into(text->text, qt))
        return bad(reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, "{\"event_type\":\"input\",\"content\":[{\"type\":\"text\",\"text\":" + qt + "}]}"}};
    }
    if (const auto* result = std::get_if<ToolResult>(&command)) {
      std::string qc, qn;
      if (!token(result->call_id) || result->name.empty() || result->name.size() > 128 ||
          !quote_into(result->call_id, qc) || !quote_into(result->name, qn) ||
          (result->output && !result->output->root().valid()))
        return bad(reason::realtime_request::tool_result_invalid);
      return std::vector<Frame>{{false, "{\"event_type\":\"function_result\",\"call_id\":" + qc +
                                        ",\"name\":" + qn +
                                        ",\"result\":" + (result->output ? result->output->root().dump() : std::string("{}")) +
                                        ",\"is_error\":" + (result->is_error ? "true}" : "false}")}};
    }
    if (const auto* update = std::get_if<UpdateConfig>(&command)) {
      if (update->delegation || update->triggers || has_translation_update_fields(*update))
        return unsupported(reason::realtime_request::command_unsupported);
      if (!update->instructions && !update->tools) return bad(reason::realtime_request::update_config_empty);
      const std::size_t limit = descriptor_.policy()->resources().request_bytes;
      std::string out = "{\"event_type\":\"interaction.update\"";
      if (update->instructions) {
        std::string qi;
        if (update->instructions->size() > limit || !quote_into(*update->instructions, qi))
          return bad(reason::realtime_request::setup_bounds);
        out += ",\"system_instruction\":" + qi;
      }
      if (update->tools) {
        if (auto err = append_tools(out, *update->tools, limit)) return *err;
      }
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* ws = std::get_if<WorldSetup>(&command)) {
      if (!ws->prompt && !ws->reference_image) return bad(reason::realtime_request::world_setup_invalid);
      const auto& resources = descriptor_.policy()->resources();
      if (ws->prompt) {
        if (ws->prompt->size() > resources.request_bytes)
          return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
        if (ws->prompt->empty() || !has_non_whitespace(*ws->prompt) || !media_input::valid_utf8(*ws->prompt))
          return bad(reason::realtime_request::world_setup_invalid);
      }
      if (ws->reference_image) {
        const auto& img = *ws->reference_image;
        const bool has_data = !img.data.empty();
        const bool has_uri = !img.uri.empty();
        if (has_data == has_uri) return bad(reason::realtime_request::world_setup_invalid);
        if (has_data) {
          if (img.data.size() > resources.request_bytes ||
              (img.data.size() >= 4 && (img.data.size() / 4) * 3 - 2 > resources.image_decoded_bytes))
            return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
          if (!canonical_base64(img.data) || base64_decoded_size(img.data) == 0)
            return bad(reason::realtime_request::world_setup_invalid);
          if (!valid_image_mime(img.mime_type)) return bad(reason::realtime_request::world_setup_invalid);
          if (base64_decoded_size(img.data) > resources.image_decoded_bytes)
            return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
          if (!media_signature_matches(mime_essence(img.mime_type), img.data))
            return bad(reason::realtime_request::world_setup_invalid);
        } else {
          if (!world_reference_uri_valid(img.uri)) return bad(reason::realtime_request::world_setup_invalid);
          if (!img.mime_type.empty() && !valid_image_mime(img.mime_type))
            return bad(reason::realtime_request::world_setup_invalid);
        }
      }
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"event_type\":\"world_setup\"");
      if (ws->prompt) w.raw(",\"world_prompt\":{\"text\":").quoted(*ws->prompt).raw("}");
      if (ws->reference_image) {
        const auto& img = *ws->reference_image;
        w.raw(",\"reference_image\":{");
        if (!img.data.empty()) {
          w.raw("\"mime_type\":").quoted(img.mime_type).raw(",\"data\":").quoted(img.data);
        } else {
          w.raw("\"uri\":").quoted(img.uri);
          if (!img.mime_type.empty()) w.raw(",\"mime_type\":").quoted(img.mime_type);
        }
        w.raw("}");
      }
      w.raw("}");
      if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* ua = std::get_if<UserAction>(&command)) {
      const auto action = user_action_kind_name(ua->action);
      const auto input = user_action_key_name(ua->input);
      if (action.empty() || input.empty()) return bad(reason::realtime_request::user_action_invalid);
      return std::vector<Frame>{{false, "{\"event_type\":\"user_action\",\"action\":" + json::quote(action) +
                                        ",\"input\":" + json::quote(input) + "}"}};
    }
    if (std::holds_alternative<Complete>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"interaction.complete\"}"}};
    if (std::holds_alternative<Cancel>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"interaction.cancel\"}"}};
    if (std::holds_alternative<Disconnect>(command))
      return std::vector<Frame>{{false, "{\"event_type\":\"interaction.disconnect\"}"}};
    if (std::holds_alternative<Respond>(command)) return std::vector<Frame>{};
    return unsupported(reason::realtime_request::command_unsupported);
  }
  std::variant<std::vector<Frame>, Error> encode_batch(const std::vector<Command>& commands) override {
    std::vector<std::string> items;
    items.reserve(commands.size());
    for (const auto& command : commands) {
      auto encoded = encode(command);
      if (auto* error = std::get_if<Error>(&encoded)) return *error;
      for (auto& frame : std::get<std::vector<Frame>>(encoded)) items.push_back(std::move(frame.data));
    }
    if (items.empty()) return std::vector<Frame>{};
    if (items.size() == 1) return std::vector<Frame>{{false, std::move(items.front())}};
    const std::size_t limit = descriptor_.policy()->resources().request_bytes;
    std::size_t total = 13;
    for (std::size_t i = 0; i < items.size(); ++i) {
      const std::size_t extra = (i ? 1u : 0u) + items[i].size();
      if (extra > limit || total > limit - extra)
        return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      total += extra;
    }
    std::string out;
    out.reserve(total);
    out = "{\"events\":[";
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i) out += ',';
      out += items[i];
    }
    return std::vector<Frame>{{false, out + "]}"}};
  }
  std::variant<std::vector<Event>, Error> decode(bool, std::string_view data) override {
    auto wire = document(data, limits_);
    if (!wire || !wire->root().is_object()) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
    const auto root = wire->root();
    std::vector<json::Value> items;
    bool batched = false;
    if (const auto batch = root.get("events"); batch.valid()) {
      if (!batch.is_array()) return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
      batched = true;
      for (auto el : batch.elements()) items.push_back(el);
    } else {
      items.push_back(root);
    }
    std::vector<Event> events;
    for (const auto item : items) {
      if (!item.is_object() || !item.get("event_type").is_string() || item.get("event_type").as_string().empty())
        return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
      const auto ev = item.get("event_type").as_string();
      if (ev == "interaction.created" || ev == "interaction.connected") {
        std::string id = text_of(item.get("interaction_id"));
        if (id.empty()) id = text_of(item.get("interaction").get("id"));
        if (!id.empty()) interaction_id_ = id;
        if (const auto model = item.get("model"); model.is_string()) reported_ = std::string(model.as_string());
        events.push_back(Ready{std::move(id)});
      } else if (ev == "interaction.status_update") {
        StatusUpdate update;
        update.interaction_id = text_of(item.get("interaction_id"));
        if (update.interaction_id.empty()) update.interaction_id = interaction_id_;
        update.status = text_of(item.get("status"));
        update.continuation_token = text_of(item.get("continuation_token"));
        update.event_id = text_of(item.get("event_id"));
        if (const auto usage = item.get("usage"); usage.is_object()) update.usage = interactions_usage(usage, false);
        events.push_back(std::move(update));
      } else if (ev == "interaction.requires_reconnection") {
        std::string id = text_of(item.get("interaction_id"));
        if (id.empty()) id = interaction_id_;
        events.push_back(DrainNotice{duration_of(text_of(item.get("time_left"))), true, std::move(id),
                                     text_of(item.get("continuation_token"))});
      } else if (ev == "interaction.completed" || ev == "interaction.cancelled" || ev == "interaction.canceled") {
        const auto inter = item.get("interaction");
        StatusUpdate update;
        update.interaction_id = text_of(item.get("interaction_id"));
        if (update.interaction_id.empty() && inter.is_object()) update.interaction_id = text_of(inter.get("id"));
        if (update.interaction_id.empty()) update.interaction_id = interaction_id_;
        update.status = text_of(item.get("status"));
        if (update.status.empty() && inter.is_object()) update.status = text_of(inter.get("status"));
        if (update.status.empty()) update.status = ev == "interaction.completed" ? "completed" : "cancelled";
        update.continuation_token = text_of(item.get("continuation_token"));
        update.event_id = text_of(item.get("event_id"));
        const auto usage = item.get("usage").is_object() ? item.get("usage") : (inter.is_object() ? inter.get("usage") : json::Value{});
        if (usage.is_object()) update.usage = interactions_usage(usage, true);
        update.terminal = true;
        events.push_back(std::move(update));
      } else if (ev == "error") {
        const auto err = item.get("error");
        Error value = reject(ErrorKind::RemoteFailure, reason::realtime::session_provider_error);
        value.vendor_code = err.is_object() ? text_of(err.get("code")) : text_of(item.get("code"));
        events.push_back(ProviderError{std::move(value)});
      } else if (ev == "output.audio.start") {
        const auto sid = text_of(item.get("stream_id"));
        const auto mime = text_of(item.get("mime_type"));
        if (!mime.empty()) stream_mimes_[sid] = mime;
      } else if (ev == "output.audio.append") {
        std::string pcm;
        if (!base64_decode(text_of(item.get("data")), pcm))
          return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
        auto sid = text_of(item.get("stream_id"));
        std::string mime = text_of(item.get("mime_type"));
        if (mime.empty()) {
          const auto found = stream_mimes_.find(sid);
          mime = found != stream_mimes_.end() ? found->second : output_.mime;
        }
        events.push_back(AudioDelta{std::move(pcm), std::move(mime), std::move(sid)});
      } else if (ev == "output.audio.stop") {
        stream_mimes_.erase(text_of(item.get("stream_id")));
      } else if (ev == "output.interrupted") {
        events.push_back(TurnAborted{});
      } else if (ev == "output.transcript.start") {
        const auto tid = text_of(item.get("transcript_id"));
        const bool input = text_of(item.get("source")) == "user";
        transcripts_[tid] = TranscriptStream{input, text_of(item.get("stream_id"))};
      } else if (ev == "output.transcript.delta") {
        const auto tid = text_of(item.get("transcript_id"));
        TranscriptStream meta;
        if (const auto found = transcripts_.find(tid); found != transcripts_.end()) meta = found->second;
        if (const auto src = item.get("source"); src.is_string()) meta.input = src.as_string() == "user";
        if (const auto sid = item.get("stream_id"); sid.is_string()) meta.stream_id = std::string(sid.as_string());
        const auto text_val = item.get("text");
        std::string text = text_val.is_string() ? std::string(text_val.as_string()) : std::string();
        const bool partial = text_of(item.get("transcription_type")) == "interim";
        const bool retract = text_val.is_string() && text.empty();
        events.push_back(Transcript{meta.input, std::move(text), partial, tid, std::move(meta.stream_id), retract, false});
      } else if (ev == "output.transcript.stop") {
        const auto tid = text_of(item.get("transcript_id"));
        TranscriptStream meta;
        if (const auto found = transcripts_.find(tid); found != transcripts_.end()) {
          meta = found->second;
          transcripts_.erase(found);
        }
        events.push_back(Transcript{meta.input, {}, false, tid, std::move(meta.stream_id), false, true});
      } else if (ev == "media.standby") {
        events.push_back(MediaState{true, text_of(item.get("reason"))});
      } else if (ev == "media.active") {
        events.push_back(MediaState{false, text_of(item.get("reason"))});
      } else if (ev == "function_call") {
        std::string cid = text_of(item.get("call_id"));
        if (cid.empty()) cid = text_of(item.get("id"));
        const auto args = item.get("arguments");
        auto doc = args.valid() ? document(args.is_string() ? args.as_string() : args.dump(), limits_) : document("{}", limits_);
        events.push_back(ToolCallEvent{std::move(cid), text_of(item.get("name")), std::move(doc)});
      } else if (ev == "step.delta") {
        const auto d = item.get("delta");
        if (d.is_object()) {
          const auto dtype = text_of(d.get("type"));
          if (dtype == "text" && d.get("text").is_string()) {
            events.push_back(TextDelta{std::string(d.get("text").as_string())});
          } else if (dtype == "video") {
            std::string bytes;
            const auto data_val = d.get("data");
            if (data_val.valid() && !data_val.is_null()) {
              if (!data_val.is_string() || !base64_decode(data_val.as_string(), bytes))
                return reject(ErrorKind::ProtocolCorrupt, reason::realtime::video_not_base64);
            }
            std::string uri = text_of(d.get("uri"));
            if (!bytes.empty() || !uri.empty()) {
              events.push_back(VideoDelta{std::move(bytes), text_of(d.get("mime_type")), std::move(uri),
                                          text_of(d.get("resolution")), optional_u64(item.get("index")),
                                          text_of(item.get("event_id"))});
            }
          } else if (dtype == "audio") {
            std::string pcm;
            const auto data_val = d.get("data");
            if (data_val.valid() && !data_val.is_null()) {
              if (!data_val.is_string() || !base64_decode(data_val.as_string(), pcm))
                return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
            }
            if (!pcm.empty()) {
              AudioDelta delta{std::move(pcm), text_of(d.get("mime_type"))};
              if (const auto sr = optional_u64(d.get("sample_rate"));
                  sr && *sr >= 1 && *sr <= std::numeric_limits<std::uint32_t>::max())
                delta.sample_rate = static_cast<std::uint32_t>(*sr);
              if (const auto ch = optional_u64(d.get("channels"));
                  ch && *ch >= 1 && *ch <= std::numeric_limits<std::uint32_t>::max())
                delta.channels = static_cast<std::uint32_t>(*ch);
              events.push_back(std::move(delta));
            }
          }
        }
        if (const auto meta = item.get("metadata"); meta.is_object()) {
          if (const auto u = meta.get("total_usage"); u.is_object()) {
            StatusUpdate update;
            update.interaction_id = text_of(item.get("interaction_id"));
            if (update.interaction_id.empty()) update.interaction_id = interaction_id_;
            update.status = "in_progress";
            update.event_id = text_of(item.get("event_id"));
            update.usage = interactions_usage(u, false);
            events.push_back(std::move(update));
          }
        }
      } else if (ev == "step.start") {
        // Recognised step lifecycle framing; content arrives in transcripts, audio, or step.delta.
      } else if (ev == "step.stop") {
        if (const auto u = item.get("usage"); u.is_object()) {
          StatusUpdate update;
          update.interaction_id = text_of(item.get("interaction_id"));
          if (update.interaction_id.empty()) update.interaction_id = interaction_id_;
          update.status = "in_progress";
          update.event_id = text_of(item.get("event_id"));
          update.usage = interactions_usage(u, false);
          events.push_back(std::move(update));
        }
      } else {
        events.push_back(Unmodelled{batched ? document(item.dump(), limits_) : wire});
      }
    }
    return events;
  }
 private:
  static std::optional<Error> append_tools(std::string& out, const std::vector<Tool>& tools, std::size_t limit) {
    out += ",\"tools\":[";
    for (std::size_t i = 0; i < tools.size(); ++i) {
      const auto& tool = tools[i];
      std::string qn, qd;
      if (tool.name.empty() || tool.name.size() > 128 || tool.description.size() > limit ||
          !quote_into(tool.name, qn) || !quote_into(tool.description, qd) ||
          (tool.parameters && !tool.parameters->root().is_object()))
        return bad(reason::realtime_request::tool_invalid);
      out.append(i ? "," : "").append("{\"type\":\"function\",\"name\":").append(qn).append(",\"description\":").append(qd);
      if (tool.parameters) out.append(",\"parameters\":").append(tool.parameters->root().dump());
      out += "}";
    }
    out += "]";
    return std::nullopt;
  }
  struct TranscriptStream {
    bool input = false;
    std::string stream_id;
  };
  std::string interaction_id_;
  std::map<std::string, std::string> stream_mimes_;
  std::map<std::string, TranscriptStream> transcripts_;
};

// OpenAI GPT-Live (`/v1/live/sessions`, `/attach`, `/fork`): turnless full-duplex protocol (D8-rev3).
// Transport-free codec reusable over WebSocket or host-supplied WebRTC DataChannels.
struct ParsedSeconds {
  double raw = 0.0;
  std::uint64_t ceiled = 0;
};
std::optional<ParsedSeconds> parse_nonnegative_seconds(json::Value value, Usage& out, std::string_view name) {
  if (!value.valid() || value.is_null()) return std::nullopt;
  constexpr double exact_limit = static_cast<double>(std::uint64_t{1} << std::numeric_limits<double>::digits);
  if (value.is_uint()) {
    const auto u = value.as_uint();
    return ParsedSeconds{static_cast<double>(u), u};
  }
  if (value.is_number()) {
    const double number = value.as_double();
    if (std::isfinite(number) && number >= 0.0 && number < exact_limit) {
      return ParsedSeconds{number, static_cast<std::uint64_t>(std::ceil(number))};
    }
  }
  out.quality = UsageQuality::Inconsistent;
  out.conflicts.push_back({std::string(name), "usage seconds must be a non-negative finite number"});
  return std::nullopt;
}
Usage openai_live_usage(json::Value usage, bool final) {
  Usage value;
  const auto total_s = parse_nonnegative_seconds(usage.get("seconds"), value, "seconds");
  const auto active_s = parse_nonnegative_seconds(usage.get("active_seconds"), value, "active_seconds");
  const auto paused_s = parse_nonnegative_seconds(usage.get("paused_seconds"), value, "paused_seconds");
  // Map strictly onto `total_audio_seconds` / `total_standby_seconds` (never `seconds`) so `pricing.cpp`
  // never double-counts duration alongside `item:second[mode=...]`.
  if (active_s && paused_s) {
    if (total_s && (std::abs((active_s->raw + paused_s->raw) - total_s->raw) > 1e-6 ||
                    active_s->ceiled > std::numeric_limits<std::uint64_t>::max() - paused_s->ceiled)) {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"seconds", "active_seconds plus paused_seconds differs from seconds"});
    }
    value.extra["total_audio_seconds"] = Count{active_s->ceiled, Evidence::Reported};
    value.extra["total_standby_seconds"] = Count{paused_s->ceiled, Evidence::Reported};
  } else if (active_s || paused_s) {
    if (total_s) {
      value.quality = UsageQuality::Inconsistent;
      value.conflicts.push_back({"seconds", "partial active_seconds/paused_seconds breakdown cannot be reconciled with seconds"});
      value.extra["total_audio_seconds"] = Count{total_s->ceiled, Evidence::Reported};
    } else if (active_s) {
      value.extra["total_audio_seconds"] = Count{active_s->ceiled, Evidence::Reported};
    } else {
      value.extra["total_standby_seconds"] = Count{paused_s->ceiled, Evidence::Reported};
    }
  } else if (total_s) {
    value.extra["total_audio_seconds"] = Count{total_s->ceiled, Evidence::Reported};
  }
  value.stage = final ? UsageStage::Final : UsageStage::Partial;
  return value;
}
bool valid_dtmf(std::string_view key) noexcept {
  if (key.size() != 1) return false;
  const char c = key[0];
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'D') || c == '*' || c == '#';
}
std::optional<Error> validate_openai_live_setup(const descriptor::ValidatedDescriptor& descriptor,
                                                const descriptor::EndpointFact& fact,
                                                const Setup& setup) {
  if (setup.output.empty()) return bad(reason::realtime_request::transcription_setup_invalid);
  if (has_translation_setup_fields(setup)) return unsupported(reason::realtime_request::translation_setup_invalid);
  if (has_google_live_transcription_options(setup)) return unsupported(reason::realtime_request::transcription_config_invalid);
  if (setup.resume) return unsupported(reason::realtime_request::resume_unsupported);
  if (!setup.turn_detection) return unsupported(reason::realtime_request::turn_detection_unsupported);
  if (!setup.tools.empty() || !setup.transcription_model.empty())
    return bad(reason::realtime_request::live_setup_invalid);
  if (!setup.input_audio.empty() && !setup.output_audio.empty() && setup.input_audio != setup.output_audio)
    return bad(reason::realtime_request::audio_format_invalid);
  const std::string_view chosen_mime = !setup.input_audio.empty() ? std::string_view(setup.input_audio) : std::string_view(setup.output_audio);
  if (!format_of(fact.audio_input, chosen_mime) || !format_of(fact.audio_output, chosen_mime))
    return bad(reason::realtime_request::audio_format_invalid);
  if (setup.start_event_id && !live_sessions::detail::valid_event_id(*setup.start_event_id))
    return bad(reason::realtime_request::event_id_invalid);

  const std::size_t req_limit = descriptor.policy()->resources().request_bytes;
  if (setup.live_role == LiveRole::Sideband) {
    if (!setup.session_id || !live_sessions::detail::valid_session_id(*setup.session_id))
      return bad(reason::realtime_request::session_id_invalid);
    if (!setup.model.empty() || !setup.instructions.empty() || !setup.voice.empty() || setup.voice_id ||
        setup.speech_eagerness || setup.safety_identifier || setup.delegation || setup.triggers ||
        setup.initial_input || setup.client_config || setup.store || setup.start_event_id || setup.extensions)
      return bad(reason::realtime_request::live_setup_invalid);
    return std::nullopt;
  }
  if (setup.live_role == LiveRole::Fork) {
    if (!setup.session_id || !live_sessions::detail::valid_session_id(*setup.session_id))
      return bad(reason::realtime_request::session_id_invalid);
    if (!setup.model.empty() || setup.graceful_close || !setup.instructions.empty() || !setup.voice.empty() ||
        setup.voice_id || setup.speech_eagerness || setup.safety_identifier || setup.triggers || setup.initial_input)
      return bad(reason::realtime_request::live_setup_invalid);
    if (setup.delegation && !live_sessions::detail::valid_delegation_doc(*setup.delegation, true))
      return bad(reason::realtime_request::delegation_invalid);
    if (setup.client_config && !setup.client_config->root().is_object())
      return bad(reason::realtime_request::client_config_invalid);
    return std::nullopt;
  }
  // Primary
  if (setup.session_id || setup.graceful_close) return bad(reason::realtime_request::live_setup_invalid);
  if (!token(setup.model)) return bad(reason::realtime_request::model_invalid);
  if (setup.instructions.size() > req_limit) return bad(reason::realtime_request::setup_bounds);
  if (!setup.voice.empty() && setup.voice_id) return bad(reason::realtime_request::voice_invalid);
  if (setup.voice.size() > 128) return bad(reason::realtime_request::voice_invalid);
  if (setup.voice_id && (setup.voice_id->empty() || setup.voice_id->size() > 128))
    return bad(reason::realtime_request::voice_invalid);
  if (setup.speech_eagerness && !live_sessions::detail::valid_speech_eagerness(*setup.speech_eagerness))
    return bad(reason::realtime_request::speech_eagerness_invalid);
  if (setup.safety_identifier && (setup.safety_identifier->empty() || setup.safety_identifier->size() > 256))
    return bad(reason::realtime_request::setup_bounds);
  if (setup.delegation && !live_sessions::detail::valid_delegation_doc(*setup.delegation, false))
    return bad(reason::realtime_request::delegation_invalid);
  if (setup.triggers && !setup.triggers->root().is_array())
    return bad(reason::realtime_request::triggers_invalid);
  if (setup.initial_input && (!setup.initial_input->root().is_array() || setup.initial_input->root().size() > 128))
    return bad(reason::realtime_request::initial_input_invalid);
  if (setup.client_config && !setup.client_config->root().is_object())
    return bad(reason::realtime_request::client_config_invalid);
  return std::nullopt;
}
class OpenAILiveCodec final : public FormatCodec {
 public:
  OpenAILiveCodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact,
                  LiveRole role, SemanticLimits limits)
      : FormatCodec(descriptor, fact, limits), fact_(&fact), role_(role) {}
  std::variant<std::vector<Frame>, Error> open(const Setup& setup) override {
    if (auto err = validate_openai_live_setup(descriptor_, fact_ref(setup), setup)) return *err;
    if (setup.extensions) {
      if (!fact_options()) return unsupported(reason::realtime_request::options_not_admitted);
      if (!setup.extensions->root().is_object() || descriptor::check_value(*fact_options(), setup.extensions->root()))
        return bad(reason::realtime_request::options_invalid);
    }
    const std::string_view chosen = !setup.input_audio.empty() ? std::string_view(setup.input_audio) : std::string_view(setup.output_audio);
    const auto* fmt = format_of(inputs_, chosen);
    if (!fmt) return bad(reason::realtime_request::audio_format_invalid);
    requested_ = setup.model;
    input_ = *fmt;
    output_ = *fmt;
    if (role_ == LiveRole::Sideband) return std::vector<Frame>{};

    const auto& resources = descriptor_.policy()->resources();
    std::string out;
    json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
    w.raw("{\"type\":\"session.start\"");
    if (setup.start_event_id) w.raw(",\"event_id\":").quoted(*setup.start_event_id);
    w.raw(",\"session\":{");
    bool first = true;
    const auto sep = [&]() {
      if (!first) w.raw(",");
      first = false;
    };
    if (role_ == LiveRole::Fork) {
      if (!chosen.empty()) {
        sep();
        w.raw("\"audio\":{\"format\":").raw(live_wire_format(input_)).raw("}");
      }
      if (setup.client_config) { sep(); w.raw("\"client\":").value(setup.client_config->root(), 2); }
      if (setup.delegation) { sep(); w.raw("\"delegation\":").value(setup.delegation->root(), 2); }
      if (setup.store) { sep(); w.raw("\"store\":").raw(*setup.store ? "true" : "false"); }
    } else {
      sep();
      w.raw("\"model\":").quoted(setup.model);
      sep();
      w.raw("\"audio\":{\"format\":").raw(live_wire_format(input_));
      if (!setup.voice.empty()) w.raw(",\"output\":{\"voice\":").quoted(setup.voice).raw("}");
      else if (setup.voice_id) w.raw(",\"output\":{\"voice\":{\"id\":").quoted(*setup.voice_id).raw("}}");
      w.raw("}");
      if (!setup.instructions.empty()) { sep(); w.raw("\"instructions\":").quoted(setup.instructions); }
      if (setup.store) { sep(); w.raw("\"store\":").raw(*setup.store ? "true" : "false"); }
      if (setup.speech_eagerness) { sep(); w.raw("\"speech_eagerness\":").quoted(*setup.speech_eagerness); }
      if (setup.safety_identifier) { sep(); w.raw("\"safety_identifier\":").quoted(*setup.safety_identifier); }
      if (setup.delegation) { sep(); w.raw("\"delegation\":").value(setup.delegation->root(), 2); }
      if (setup.triggers) { sep(); w.raw("\"triggers\":").value(setup.triggers->root(), 2); }
      if (setup.initial_input) { sep(); w.raw("\"input\":").value(setup.initial_input->root(), 2); }
      if (setup.client_config) { sep(); w.raw("\"client\":").value(setup.client_config->root(), 2); }
    }
    if (setup.extensions) {
      for (auto member : setup.extensions->root().members()) {
        sep();
        w.quoted(member.key).raw(":").value(member.value, 2);
      }
    }
    w.raw("}}");
    if (!w.ok()) return bad(reason::realtime_request::setup_bounds);
    return std::vector<Frame>{{false, std::move(out)}};
  }
  std::variant<std::vector<Frame>, Error> encode(const Command& command) override {
    const auto opt_event_id = [&](const std::optional<std::string>& id) -> std::optional<Error> {
      if (id && !live_sessions::detail::valid_event_id(*id)) return bad(reason::realtime_request::event_id_invalid);
      return std::nullopt;
    };
    const auto append_event_id = [](std::string& out, const std::optional<std::string>& id) {
      if (id) out += ",\"event_id\":" + json::quote(*id);
    };
    if (const auto* audio = std::get_if<Audio>(&command)) {
      if (role_ == LiveRole::Sideband) return unsupported(reason::realtime_request::role_command_unsupported);
      return std::vector<Frame>{{false, "{\"type\":\"session.input_audio.append\",\"audio\":\"" + base64_encode(audio->pcm) + "\"}"}};
    }
    if (const auto* mute = std::get_if<InputAudioMute>(&command)) {
      if (auto err = opt_event_id(mute->event_id)) return *err;
      std::string out = std::string("{\"type\":\"") + (mute->muted ? "session.input_audio.mute\"" : "session.input_audio.unmute\"");
      append_event_id(out, mute->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* fixture = std::get_if<PlayAudioFixture>(&command)) {
      if (auto err = opt_event_id(fixture->event_id)) return *err;
      // Mono 24 kHz PCM16LE, max 30 seconds = 24000 * 2 * 30 = 1,440,000 bytes.
      constexpr std::size_t max_fixture_bytes = 24000u * 2u * 30u;
      if (fixture->pcm.empty() || (fixture->pcm.size() & 1u) != 0 || fixture->pcm.size() > max_fixture_bytes)
        return bad(reason::realtime_request::fixture_audio_invalid);
      std::string out = "{\"type\":\"session.output_audio.fixture.play\",\"audio\":\"" + base64_encode(fixture->pcm) + "\"";
      append_event_id(out, fixture->event_id);
      out.push_back('}');
      if (out.size() > descriptor_.policy()->resources().request_bytes)
        return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* ctx = std::get_if<AppendContext>(&command)) {
      if (auto err = opt_event_id(ctx->event_id)) return *err;
      if (ctx->content.empty())
        return bad(reason::realtime_request::context_content_invalid);
      if (ctx->delegation_id && !live_sessions::detail::valid_event_id(*ctx->delegation_id))
        return bad(reason::realtime_request::event_id_invalid);
      std::string_view type = "session.commentary.append";
      if (ctx->kind == ContextKind::Thinking) type = "session.thinking.append";
      else if (ctx->kind == ContextKind::Instructions) type = "session.instructions.append";
      const auto& resources = descriptor_.policy()->resources();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":").quoted(type).raw(",\"content\":").quoted(ctx->content).raw(",\"delegation_id\":");
      if (ctx->delegation_id) w.quoted(*ctx->delegation_id);
      else w.raw("null");
      if (ctx->event_id) w.raw(",\"event_id\":").quoted(*ctx->event_id);
      w.raw("}");
      if (!w.ok()) return bad(reason::realtime_request::context_content_invalid);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* update = std::get_if<UpdateConfig>(&command)) {
      if (has_translation_update_fields(*update)) return unsupported(reason::realtime_request::command_unsupported);
      if (auto err = opt_event_id(update->event_id)) return *err;
      if (update->instructions || update->tools || (!update->delegation && !update->triggers))
        return bad(reason::realtime_request::live_setup_invalid);
      if (update->delegation) {
        const auto d = update->delegation->root();
        if (!d.is_object() || !d.get("type").is_string())
          return bad(reason::realtime_request::delegation_invalid);
        const auto dtype = d.get("type").as_string();
        if (dtype != "client" && dtype != "responses" && dtype != "decisions")
          return bad(reason::realtime_request::delegation_invalid);
        if (role_ == LiveRole::Fork && dtype != "responses")
          return bad(reason::realtime_request::delegation_invalid);
        if (dtype == "responses") {
          const auto r = d.get("responses");
          if (r.valid() && !r.is_null() && !r.is_object())
            return bad(reason::realtime_request::delegation_invalid);
        }
        if (dtype == "decisions") {
          const auto dec = d.get("decisions");
          if (dec.valid() && !dec.is_null() && !dec.is_object())
            return bad(reason::realtime_request::delegation_invalid);
        }
      }
      if (update->triggers && !update->triggers->root().is_array())
        return bad(reason::realtime_request::triggers_invalid);
      const auto& resources = descriptor_.policy()->resources();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":\"session.update\"");
      if (update->event_id) w.raw(",\"event_id\":").quoted(*update->event_id);
      w.raw(",\"session\":{");
      bool first = true;
      if (update->delegation) { w.raw("\"delegation\":").value(update->delegation->root(), 2); first = false; }
      if (update->triggers) { if (!first) w.raw(","); w.raw("\"triggers\":").value(update->triggers->root(), 2); }
      w.raw("}}");
      if (!w.ok()) return bad(reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* dec = std::get_if<CreateDecision>(&command)) {
      if (!live_sessions::detail::valid_event_id(dec->event_id)) return bad(reason::realtime_request::event_id_invalid);
      if (decision_event_ids_.contains(dec->event_id)) return bad(reason::realtime_request::decision_event_id_duplicate);
      constexpr std::size_t kMaxDecisionEventIds = 4096;
      if (decision_event_ids_.size() >= kMaxDecisionEventIds)
        return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      decision_event_ids_.insert(dec->event_id);
      return std::vector<Frame>{{false, "{\"type\":\"decision.create\",\"event_id\":" + json::quote(dec->event_id) + "}"}};
    }
    if (const auto* item = std::get_if<CreateDecisionItem>(&command)) {
      if (auto err = opt_event_id(item->event_id)) return *err;
      if (!item->item || !item->item->root().is_object()) return bad(reason::realtime_request::item_invalid);
      const auto& resources = descriptor_.policy()->resources();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":\"decision.item.create\",\"item\":").value(item->item->root(), 1);
      if (item->event_id) w.raw(",\"event_id\":").quoted(*item->event_id);
      w.raw("}");
      if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* del = std::get_if<DeleteDecisionItem>(&command)) {
      if (auto err = opt_event_id(del->event_id)) return *err;
      if (!live_sessions::detail::valid_event_id(del->item_id)) return bad(reason::realtime_request::item_id_invalid);
      std::string out = "{\"type\":\"decision.item.delete\",\"item_id\":" + json::quote(del->item_id);
      append_event_id(out, del->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* item = std::get_if<CreateResponseItem>(&command)) {
      if (auto err = opt_event_id(item->event_id)) return *err;
      if (!item->item || !item->item->root().is_object()) return bad(reason::realtime_request::item_invalid);
      const auto& resources = descriptor_.policy()->resources();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":\"response.item.create\",\"item\":").value(item->item->root(), 1);
      if (item->event_id) w.raw(",\"event_id\":").quoted(*item->event_id);
      w.raw("}");
      if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* result = std::get_if<ToolResult>(&command)) {
      if (!token(result->call_id)) return bad(reason::realtime_request::tool_result_invalid);
      if (result->output && !result->output->root().valid()) return bad(reason::realtime_request::tool_result_invalid);
      const auto& resources = descriptor_.policy()->resources();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":\"response.item.create\",\"item\":{\"type\":\"function_call_output\",\"call_id\":")
          .quoted(result->call_id).raw(",\"output\":");
      if (result->output) w.quoted_json(result->output->root());
      else w.raw("\"{}\"");
      w.raw("}}");
      if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (const auto* respond = std::get_if<Respond>(&command)) {
      if (auto err = opt_event_id(respond->event_id)) return *err;
      std::string out = "{\"type\":\"response.create\"";
      append_event_id(out, respond->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* complete = std::get_if<Complete>(&command)) {
      if (auto err = opt_event_id(complete->event_id)) return *err;
      std::string out = "{\"type\":\"session.close\"";
      append_event_id(out, complete->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* dtmf = std::get_if<SendDtmf>(&command)) {
      if (role_ != LiveRole::Sideband) return unsupported(reason::realtime_request::role_command_unsupported);
      if (auto err = opt_event_id(dtmf->event_id)) return *err;
      if (!valid_dtmf(dtmf->key)) return bad(reason::realtime_request::dtmf_invalid);
      std::string out = "{\"type\":\"transport.dtmf.send\",\"event\":" + json::quote(dtmf->key);
      append_event_id(out, dtmf->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (std::holds_alternative<VideoFrame>(command)) return unsupported(reason::realtime_request::video_unsupported);
    return unsupported(reason::realtime_request::command_unsupported);
  }
  std::variant<std::vector<Event>, Error> decode(bool, std::string_view data) override {
    auto wire = document(data, limits_);
    if (!wire || !wire->root().is_object() || !wire->root().get("type").is_string())
      return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
    const auto root = wire->root();
    const auto type = root.get("type").as_string();
    std::vector<Event> events;
    if (type == "session.started") {
      const auto session = root.get("session");
      if (session.is_object()) {
        if (const auto model = session.get("model"); model.is_string()) reported_ = std::string(model.as_string());
        events.push_back(Ready{text_of(session.get("id")), optional_u64(session.get("expires_at")),
                               document(session.dump(), limits_)});
      } else {
        events.push_back(Ready{});
      }
    } else if (type == "session.updated") {
      const auto session = root.get("session");
      StatusUpdate update;
      update.interaction_id = session.is_object() ? text_of(session.get("id")) : std::string();
      update.status = session.is_object() ? text_of(session.get("status")) : std::string();
      update.event_id = text_of(root.get("event_id"));
      update.raw = wire;
      events.push_back(std::move(update));
    } else if (type == "session.paused") {
      events.push_back(MediaState{true, "paused"});
    } else if (type == "session.resumed") {
      events.push_back(MediaState{false, "resumed"});
    } else if (type == "session.usage.updated") {
      StatusUpdate update;
      update.event_id = text_of(root.get("event_id"));
      update.status = "active";
      if (const auto usage = root.get("usage"); usage.is_object()) update.usage = openai_live_usage(usage, false);
      if (const auto cw = root.get("context_window").get("usage_ratio");
          cw.is_number() && std::isfinite(cw.as_double()) && cw.as_double() >= 0.0)
        update.context_window_usage_ratio = cw.as_double();
      update.raw = wire;
      events.push_back(std::move(update));
    } else if (type == "session.closed") {
      const auto session = root.get("session");
      StatusUpdate update;
      update.interaction_id = session.is_object() ? text_of(session.get("id")) : std::string();
      update.status = text_of(root.get("reason"));
      update.event_id = text_of(root.get("event_id"));
      if (const auto usage = root.get("usage"); usage.is_object()) update.usage = openai_live_usage(usage, true);
      update.terminal = true;
      update.raw = wire;
      events.push_back(std::move(update));
    } else if (type == "session.output_audio.delta") {
      std::string pcm;
      if (!base64_decode(text_of(root.get("delta")), pcm))
        return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
      events.push_back(AudioDelta{std::move(pcm), output_.mime, {}, false,
                                  optional_u64(root.get("start_ms")), optional_u64(root.get("end_ms"))});
    } else if (type == "session.input_audio.append") {
      std::string pcm;
      if (!base64_decode(text_of(root.get("audio")), pcm))
        return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
      // Reflected sideband input audio is always mono PCM16LE at 24 kHz.
      events.push_back(AudioDelta{std::move(pcm), "audio/pcm;rate=24000", {}, true, std::nullopt, std::nullopt});
    } else if (type == "session.input_transcript.delta" || type == "session.output_transcript.delta") {
      const bool input = type == "session.input_transcript.delta";
      events.push_back(Transcript{input, text_of(root.get("delta")), true, {}, {}, false, false,
                                  optional_u64(root.get("start_ms")), optional_u64(root.get("end_ms")),
                                  text_of(root.get("event_id"))});
    } else if (type == "session.delegation.created") {
      const auto d = root.get("delegation");
      DelegationCreated ev;
      ev.id = d.is_object() ? text_of(d.get("id")) : std::string();
      ev.target = d.is_object() ? text_of(d.get("target")) : std::string();
      ev.response_id = d.is_object() ? text_of(d.get("response_id")) : std::string();
      ev.event_id = text_of(root.get("event_id"));
      ev.client_event_id = text_of(root.get("client_event_id"));
      ev.offset_ms = optional_u64(root.get("offset_ms")).value_or(0);
      events.push_back(std::move(ev));
    } else if (type == "response.event") {
      const auto inner = root.get("event");
      DelegatedResponseEvent ev;
      ev.delegation_id = text_of(root.get("delegation_id"));
      ev.event_id = text_of(root.get("event_id"));
      ev.client_event_id = text_of(root.get("client_event_id"));
      if (inner.is_object()) {
        ev.event_type = text_of(inner.get("type"));
        ev.event = document(inner.dump(), limits_);
      }
      events.push_back(std::move(ev));
    } else if (type == "decision.event") {
      const auto inner = root.get("event");
      DelegatedDecisionEvent ev;
      ev.delegation_id = text_of(root.get("delegation_id"));
      ev.trigger_id = text_of(root.get("trigger_id"));
      ev.source_event_id = text_of(root.get("source_event_id"));
      ev.source_event_type = text_of(root.get("source_event_type"));
      ev.event_id = text_of(root.get("event_id"));
      if (inner.is_object()) ev.event = document(inner.dump(), limits_);
      events.push_back(std::move(ev));
    } else if (type == "error") {
      const auto err = root.get("error");
      Error value = reject(ErrorKind::RemoteFailure, reason::realtime::session_provider_error);
      value.vendor_code = err.is_object() ? text_of(err.get("code")) : std::string();
      ProviderError out;
      out.error = std::move(value);
      out.event_id = text_of(root.get("event_id"));
      out.client_event_id = err.is_object() ? text_of(err.get("client_event_id")) : std::string();
      if (out.client_event_id.empty()) out.client_event_id = text_of(root.get("client_event_id"));
      out.param = err.is_object() ? text_of(err.get("param")) : std::string();
      out.error_type = err.is_object() ? text_of(err.get("type")) : std::string();
      events.push_back(std::move(out));
    } else if (type == "session.input_audio.muted" || type == "session.input_audio.unmuted" ||
               type == "session.output_audio.fixture.playing" || type == "session.output_audio.fixture.played" ||
               type == "session.instructions.appended" || type == "session.thinking.appended" ||
               type == "session.commentary.appended" || type == "decision.item.created" ||
               type == "decision.item.deleted" || type == "info") {
      LiveNotice notice;
      notice.type = std::string(type);
      notice.event_id = text_of(root.get("event_id"));
      notice.client_event_id = text_of(root.get("client_event_id"));
      notice.code = text_of(root.get("code"));
      notice.message = text_of(root.get("message"));
      notice.item_id = text_of(root.get("item_id"));
      if (notice.item_id.empty()) notice.item_id = text_of(root.get("item").get("id"));
      notice.start_ms = optional_u64(root.get("start_ms"));
      notice.end_ms = optional_u64(root.get("end_ms"));
      notice.raw = wire;
      events.push_back(std::move(notice));
    } else if (type == "transport.dtmf.received" || type == "transport.dtmf.sent" || type == "transport.dtmf.send" ||
               type == "transport.ringing" || type == "transport.answered" || type == "transport.failed") {
      TransportEvent ev;
      ev.type = std::string(type);
      ev.event_id = text_of(root.get("event_id"));
      ev.client_event_id = text_of(root.get("client_event_id"));
      ev.session_id = text_of(root.get("session_id"));
      ev.dtmf_key = text_of(root.get("event"));
      const auto err = root.get("error");
      if (err.is_object()) {
        ev.error_code = text_of(err.get("code"));
        ev.error_message = text_of(err.get("message"));
        ev.error_param = text_of(err.get("param"));
      }
      ev.raw = wire;
      events.push_back(std::move(ev));
    } else {
      events.push_back(Unmodelled{wire});
    }
    return events;
  }
 private:
  static std::string live_wire_format(const descriptor::AudioFormatFact& format) {
    const auto semicolon = format.mime.find(';');
    // GPT-Live requires `rate` on G.711 (`audio/pcmu`/`audio/pcma`) as well as `audio/pcm`.
    return "{\"type\":" + json::quote(format.mime.substr(0, semicolon)) + ",\"rate\":" + std::to_string(format.rate) + "}";
  }
  const descriptor::EndpointFact& fact_ref(const Setup&) const { return *fact_; }
  const descriptor::ValueSchema* fact_options() const {
    return fact_->options ? &*fact_->options : nullptr;
  }
  const descriptor::EndpointFact* fact_;
  LiveRole role_;
  std::set<std::string> decision_event_ids_;
};

std::optional<Error> validate_openai_translations_setup(const descriptor::ValidatedDescriptor& descriptor,
                                                        const descriptor::EndpointFact& fact,
                                                        const Setup& setup) {
  if (!token(setup.model)) return bad(reason::realtime_request::model_invalid);
  if (setup.output.size() != 1 || setup.output.front() != Modality::Audio)
    return bad(reason::realtime_request::translation_setup_invalid);
  if (setup.resume) return unsupported(reason::realtime_request::resume_unsupported);
  if (!setup.turn_detection) return unsupported(reason::realtime_request::turn_detection_unsupported);
  if (!setup.instructions.empty() || !setup.tools.empty() || setup.output_transcription ||
      setup.interaction_id || setup.connect_background || setup.store || setup.input_mode ||
      setup.previous_interaction_id || setup.api_revision || setup.standby_idle_timeout_seconds ||
      setup.thinking_level || setup.thinking_summaries || setup.max_output_tokens ||
      setup.session_id || setup.graceful_close || setup.voice_id || setup.speech_eagerness ||
      setup.safety_identifier || setup.delegation || setup.triggers || setup.initial_input ||
      setup.client_config || setup.start_event_id)
    return bad(reason::realtime_request::translation_setup_invalid);
  if (setup.echo_target_language) return unsupported(reason::realtime_request::translation_setup_invalid);
  if (has_google_live_transcription_options(setup)) return unsupported(reason::realtime_request::transcription_config_invalid);
  if (!format_of(fact.audio_input, setup.input_audio) || !format_of(fact.audio_output, setup.output_audio))
    return bad(reason::realtime_request::audio_format_invalid);
  if (setup.target_language && !valid_target_language(*setup.target_language))
    return bad(reason::realtime_request::target_language_invalid);
  if (!setup.voice.empty() && !valid_voice_text(setup.voice))
    return bad(reason::realtime_request::voice_invalid);
  if (setup.noise_reduction && !valid_noise_reduction(*setup.noise_reduction))
    return bad(reason::realtime_request::noise_reduction_invalid);
  if (setup.output_speed && !valid_output_speed(*setup.output_speed))
    return bad(reason::realtime_request::output_speed_invalid);
  if (setup.input_transcription) {
    if (!token(setup.transcription_model)) return bad(reason::realtime_request::transcription_model_required);
  } else if (!setup.transcription_model.empty()) {
    return bad(reason::realtime_request::translation_setup_invalid);
  }
  if (setup.extensions) {
    if (!fact.options) return unsupported(reason::realtime_request::options_not_admitted);
    if (!setup.extensions->root().is_object() || descriptor::check_value(*fact.options, setup.extensions->root()))
      return bad(reason::realtime_request::options_invalid);
  }
  (void)descriptor;
  return std::nullopt;
}

void write_redacted_ws(json::BoundedWriter& out, json::Value value, std::size_t depth) {
  if (!out.ok()) return;
  if (value.is_object()) {
    out.raw("{");
    bool first = true;
    for (auto member : value.members()) {
      if (member.key == "client_secret" || member.key == "value" || member.key == "token" ||
          member.key == "secret" || member.key == "api_key")
        continue;
      if (!first) out.raw(",");
      first = false;
      out.quoted(member.key).raw(":");
      write_redacted_ws(out, member.value, depth + 1);
    }
    out.raw("}");
  } else if (value.is_array()) {
    out.raw("[");
    bool first = true;
    for (auto item : value.elements()) {
      if (!first) out.raw(",");
      first = false;
      write_redacted_ws(out, item, depth + 1);
    }
    out.raw("]");
  } else {
    out.value(value, depth);
  }
}
std::shared_ptr<const json::Document> redact_ws_document(json::Value value, SemanticLimits limits) {
  if (!value.valid()) return nullptr;
  std::string out;
  json::BoundedWriter w({limits.max_content_bytes, limits.max_json_depth}, &out);
  write_redacted_ws(w, value, 0);
  if (!w.ok()) return nullptr;
  return document(out, limits);
}
void check_token_field(json::Value usage, std::string_view key, Usage& out) {
  const auto node = usage.get(key);
  if (node.valid() && !node.is_null() && !node.is_uint()) {
    out.quality = UsageQuality::Inconsistent;
    out.conflicts.push_back({std::string(key), "usage counter must be a non-negative integer"});
  }
}
Usage openai_translation_usage(json::Value usage, bool final) {
  const bool has_tokens = usage.get("input_tokens").valid() || usage.get("output_tokens").valid() ||
                          usage.get("total_tokens").valid() || usage.get("input_token_details").valid() ||
                          usage.get("output_token_details").valid();
  const bool has_seconds = usage.get("seconds").valid() || usage.get("active_seconds").valid() ||
                           usage.get("paused_seconds").valid();
  Usage value;
  if (has_tokens) {
    value = openai_usage(usage);
    check_token_field(usage, "input_tokens", value);
    check_token_field(usage, "output_tokens", value);
    check_token_field(usage, "total_tokens", value);
    if (const auto details = usage.get("input_token_details"); details.is_object()) {
      check_token_field(details, "cached_tokens", value);
      check_token_field(details, "text_tokens", value);
      check_token_field(details, "audio_tokens", value);
      check_token_field(details, "image_tokens", value);
    }
    if (const auto details = usage.get("output_token_details"); details.is_object()) {
      check_token_field(details, "reasoning_tokens", value);
    }
    if (has_seconds) {
      // Map duration strictly onto total_audio_seconds / total_standby_seconds so pricing.cpp
      // never double-counts duration alongside `seconds`.
      value.extra.erase("seconds");
      value.extra.erase("active_seconds");
      value.extra.erase("paused_seconds");
      const auto dur = openai_live_usage(usage, final);
      if (dur.quality == UsageQuality::Inconsistent) {
        value.quality = UsageQuality::Inconsistent;
        value.conflicts.insert(value.conflicts.end(), dur.conflicts.begin(), dur.conflicts.end());
      }
      for (const auto& [k, v] : dur.extra) value.extra.emplace(k, v);
    }
  } else {
    value = openai_live_usage(usage, final);
  }
  value.stage = final ? UsageStage::Final : UsageStage::Partial;
  return value;
}

class OpenAITranslationsCodec final : public FormatCodec {
 public:
  OpenAITranslationsCodec(const descriptor::ValidatedDescriptor& descriptor, const descriptor::EndpointFact& fact,
                          SemanticLimits limits)
      : FormatCodec(descriptor, fact, limits), fact_(&fact) {}
  std::variant<std::vector<Frame>, Error> open(const Setup& setup) override {
    if (auto err = validate_openai_translations_setup(descriptor_, *fact_, setup)) return *err;
    if (auto err = choose(setup)) return *err;
    const auto& resources = descriptor_.policy()->resources();
    std::string out;
    json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
    w.raw("{\"type\":\"session.update\",\"session\":{\"audio\":{\"input\":{\"format\":")
        .raw(wire_format(input_));
    if (setup.noise_reduction) {
      w.raw(",\"noise_reduction\":");
      if (*setup.noise_reduction == "off") w.raw("null");
      else w.raw("{\"type\":").quoted(*setup.noise_reduction).raw("}");
    }
    if (setup.input_transcription)
      w.raw(",\"transcription\":{\"model\":").quoted(setup.transcription_model).raw("}");
    w.raw("},\"output\":{\"format\":").raw(wire_format(output_));
    if (setup.target_language) w.raw(",\"language\":").quoted(*setup.target_language);
    if (!setup.voice.empty()) w.raw(",\"voice\":").quoted(setup.voice);
    if (setup.output_speed) w.raw(",\"speed\":").raw(format_speed(*setup.output_speed));
    w.raw("}}");
    if (setup.extensions)
      for (auto member : setup.extensions->root().members())
        w.raw(",").quoted(member.key).raw(":").value(member.value, 2);
    w.raw("}}");
    if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
    return std::vector<Frame>{{false, std::move(out)}};
  }
  std::variant<std::vector<Frame>, Error> encode(const Command& command) override {
    const auto& resources = descriptor_.policy()->resources();
    if (const auto* audio = std::get_if<Audio>(&command)) {
      constexpr std::string_view prefix = R"({"type":"session.input_audio_buffer.append","audio":")";
      constexpr std::string_view suffix = R"("})";
      const std::size_t overhead = prefix.size() + suffix.size();
      if (audio->pcm.size() > resources.request_bytes ||
          overhead > resources.request_bytes ||
          audio->pcm.size() > ((resources.request_bytes - overhead) / 4) * 3)
        return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      std::string out;
      const std::size_t encoded_len = ((audio->pcm.size() + 2) / 3) * 4;
      out.reserve(overhead + encoded_len);
      out.append(prefix).append(base64_encode(audio->pcm)).append(suffix);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (std::holds_alternative<EndAudio>(command))
      return std::vector<Frame>{{false, R"({"type":"session.input_audio_buffer.commit"})"}};
    if (const auto* complete = std::get_if<Complete>(&command)) {
      if (complete->event_id && !live_sessions::detail::valid_event_id(*complete->event_id))
        return bad(reason::realtime_request::event_id_invalid);
      std::string out = R"({"type":"session.close")";
      if (complete->event_id) out += ",\"event_id\":" + json::quote(*complete->event_id);
      return std::vector<Frame>{{false, out + "}"}};
    }
    if (const auto* update = std::get_if<UpdateConfig>(&command)) {
      if (update->instructions || update->tools || update->delegation || update->triggers)
        return unsupported(reason::realtime_request::command_unsupported);
      if (!has_translation_update_fields(*update))
        return bad(reason::realtime_request::update_config_empty);
      if (update->event_id && !live_sessions::detail::valid_event_id(*update->event_id))
        return bad(reason::realtime_request::event_id_invalid);
      if (update->target_language && !valid_target_language(*update->target_language))
        return bad(reason::realtime_request::target_language_invalid);
      if (update->voice && !valid_voice_text(*update->voice))
        return bad(reason::realtime_request::voice_invalid);
      if (update->noise_reduction && !valid_noise_reduction(*update->noise_reduction))
        return bad(reason::realtime_request::noise_reduction_invalid);
      if (update->output_speed && !valid_output_speed(*update->output_speed))
        return bad(reason::realtime_request::output_speed_invalid);
      if (update->input_transcription) {
        if (*update->input_transcription) {
          if (!update->transcription_model || !token(*update->transcription_model))
            return bad(reason::realtime_request::transcription_model_required);
        } else if (update->transcription_model && !update->transcription_model->empty()) {
          return bad(reason::realtime_request::translation_setup_invalid);
        }
      } else if (update->transcription_model) {
        return bad(reason::realtime_request::translation_setup_invalid);
      }
      const bool has_input = update->noise_reduction.has_value() || update->input_transcription.has_value();
      const bool has_output = update->target_language.has_value() || update->voice.has_value() || update->output_speed.has_value();
      std::string out;
      json::BoundedWriter w({resources.request_bytes, resources.json_depth}, &out);
      w.raw("{\"type\":\"session.update\"");
      if (update->event_id) w.raw(",\"event_id\":").quoted(*update->event_id);
      w.raw(",\"session\":{\"audio\":{");
      if (has_input) {
        w.raw("\"input\":{");
        bool first = true;
        if (update->noise_reduction) {
          w.raw("\"noise_reduction\":");
          if (*update->noise_reduction == "off") w.raw("null");
          else w.raw("{\"type\":").quoted(*update->noise_reduction).raw("}");
          first = false;
        }
        if (update->input_transcription) {
          if (!first) w.raw(",");
          w.raw("\"transcription\":");
          if (*update->input_transcription) w.raw("{\"model\":").quoted(*update->transcription_model).raw("}");
          else w.raw("null");
        }
        w.raw("}");
      }
      if (has_output) {
        if (has_input) w.raw(",");
        w.raw("\"output\":{");
        bool first = true;
        if (update->target_language) {
          w.raw("\"language\":").quoted(*update->target_language);
          first = false;
        }
        if (update->voice) {
          if (!first) w.raw(",");
          w.raw("\"voice\":").quoted(*update->voice);
          first = false;
        }
        if (update->output_speed) {
          if (!first) w.raw(",");
          w.raw("\"speed\":").raw(format_speed(*update->output_speed));
        }
        w.raw("}");
      }
      w.raw("}}}");
      if (!w.ok()) return refusal(ErrorKind::ResourceLimit, reason::realtime_request::setup_bounds);
      return std::vector<Frame>{{false, std::move(out)}};
    }
    if (std::holds_alternative<VideoFrame>(command)) return unsupported(reason::realtime_request::video_unsupported);
    return unsupported(reason::realtime_request::command_unsupported);
  }
  std::variant<std::vector<Event>, Error> decode(bool, std::string_view data) override {
    auto wire = document(data, limits_);
    if (!wire || !wire->root().is_object() || !wire->root().get("type").is_string())
      return reject(ErrorKind::ProtocolCorrupt, reason::realtime::message_invalid);
    const auto root = wire->root();
    const auto type = root.get("type").as_string();
    std::vector<Event> events;
    if (type == "session.created") {
      const auto session = root.get("session");
      if (session.is_object()) {
        if (const auto model = session.get("model"); model.is_string()) reported_ = std::string(model.as_string());
        events.push_back(Ready{text_of(session.get("id")), optional_u64(session.get("expires_at")),
                               redact_ws_document(session, limits_)});
      } else {
        events.push_back(Ready{});
      }
    } else if (type == "session.updated") {
      const auto session = root.get("session");
      StatusUpdate update;
      update.interaction_id = session.is_object() ? text_of(session.get("id")) : std::string();
      update.status = session.is_object() ? text_of(session.get("status")) : std::string();
      if (update.status.empty()) update.status = "updated";
      update.event_id = text_of(root.get("event_id"));
      update.raw = redact_ws_document(root, limits_);
      events.push_back(std::move(update));
    } else if (type == "session.output_audio.delta") {
      std::string pcm;
      if (!base64_decode(text_of(root.get("delta")), pcm))
        return reject(ErrorKind::ProtocolCorrupt, reason::realtime::audio_not_base64);
      events.push_back(AudioDelta{std::move(pcm), output_.mime, {}, false,
                                  optional_u64(root.get("start_ms")), optional_u64(root.get("end_ms"))});
    } else if (type == "session.output_transcript.delta" || type == "session.input_transcript.delta") {
      const bool input = type == "session.input_transcript.delta";
      events.push_back(Transcript{input, text_of(root.get("delta")), true, text_of(root.get("item_id")), {}, false, false,
                                  optional_u64(root.get("start_ms")), optional_u64(root.get("end_ms")),
                                  text_of(root.get("event_id"))});
    } else if (type == "session.output_transcript.done" || type == "session.input_transcript.done") {
      const bool input = type == "session.input_transcript.done";
      std::string text = text_of(root.get("transcript"));
      if (text.empty()) text = text_of(root.get("text"));
      events.push_back(Transcript{input, std::move(text), false, text_of(root.get("item_id")), {}, false, true,
                                  optional_u64(root.get("start_ms")), optional_u64(root.get("end_ms")),
                                  text_of(root.get("event_id"))});
    } else if (type == "session.input_audio_buffer.speech_started") {
      events.push_back(SpeechStarted{});
    } else if (type == "session.input_audio_buffer.speech_stopped") {
      events.push_back(SpeechStopped{});
    } else if (type == "session.closed") {
      const auto session = root.get("session");
      StatusUpdate update;
      update.interaction_id = session.is_object() ? text_of(session.get("id")) : std::string();
      update.status = text_of(root.get("reason"));
      update.event_id = text_of(root.get("event_id"));
      if (const auto usage = root.get("usage"); usage.is_object()) update.usage = openai_translation_usage(usage, true);
      update.terminal = true;
      update.raw = redact_ws_document(root, limits_);
      events.push_back(std::move(update));
    } else if (type == "error") {
      const auto err = root.get("error");
      Error value = reject(ErrorKind::RemoteFailure, reason::realtime::session_provider_error);
      value.vendor_code = err.is_object() ? text_of(err.get("code")) : std::string();
      ProviderError out;
      out.error = std::move(value);
      out.event_id = text_of(root.get("event_id"));
      out.client_event_id = err.is_object() ? text_of(err.get("client_event_id")) : std::string();
      if (out.client_event_id.empty()) out.client_event_id = text_of(root.get("client_event_id"));
      out.param = err.is_object() ? text_of(err.get("param")) : std::string();
      out.error_type = err.is_object() ? text_of(err.get("type")) : std::string();
      events.push_back(std::move(out));
    } else if (type == "session.input_audio_buffer.committed" ||
               type == "session.input_audio_buffer.cleared" ||
               type == "rate_limits.updated") {
      // Recognised translation session bookkeeping events.
    } else {
      events.push_back(Unmodelled{wire});
    }
    return events;
  }
 private:
  const descriptor::EndpointFact* fact_;
};
}  // namespace

std::variant<std::vector<Frame>, Error> Codec::encode_batch(const std::vector<Command>& commands) {
  std::vector<Frame> out;
  for (const auto& command : commands) {
    auto frames = encode(command);
    if (auto* error = std::get_if<Error>(&frames)) return *error;
    for (auto& frame : std::get<std::vector<Frame>>(frames)) out.push_back(std::move(frame));
  }
  return out;
}

std::variant<Connection, Error> connect(const descriptor::ValidatedDescriptor& descriptor, const Setup& setup, std::string_view api_key) {
  const auto* fact = fact_of(descriptor, setup.endpoint);
  if (!fact) return unsupported(reason::realtime_request::endpoint_not_admitted);
  const bool openai_live = fact->endpoint == "live_sessions";
  const bool openai_translations = fact->endpoint == "realtime_translations";
  const bool live_interactions = fact->endpoint == "live_interactions";
  std::string_view op = "connect";
  if (openai_live) {
    if (setup.live_role == LiveRole::Sideband) op = "attach";
    else if (setup.live_role == LiveRole::Fork) op = "fork_ws";
  }
  const auto path_view = descriptor::endpoint_path(*fact, op);
  if (!path_view) return unsupported(reason::realtime_request::path_missing);
  std::string path(*path_view);
  if (openai_translations) {
    if (auto err = validate_openai_translations_setup(descriptor, *fact, setup)) return *err;
    auto credential = endpoints::credential(fact->auth, api_key);
    if (auto* refused = std::get_if<Error>(&credential)) return std::move(*refused);
    std::string origin(descriptor.base_url());
    if (origin.starts_with("https://")) origin.replace(0, 5, "wss");
    else if (origin.starts_with("http://")) origin.replace(0, 4, "ws");
    Connection connection{origin + path + "?model=" + setup.model};
    if (auto& header = std::get<0>(credential)) connection.headers.push_back(std::move(*header));
    for (const auto& header : fact->headers) connection.headers.push_back(header);
    return connection;
  }
  const bool google_bidi = fact->shape == "google" && !live_interactions;
  if (google_bidi) {
    if (auto err = validate_google_bidi_extras(descriptor, setup)) return *err;
  } else if (!openai_live) {
    if (has_translation_setup_fields(setup)) return unsupported(reason::realtime_request::translation_setup_invalid);
    if (has_google_live_transcription_options(setup)) return unsupported(reason::realtime_request::transcription_config_invalid);
  }
  if (openai_live) {
    if (auto err = validate_openai_live_setup(descriptor, *fact, setup)) return *err;
    if (setup.live_role == LiveRole::Sideband || setup.live_role == LiveRole::Fork) {
      const auto at = path.find("{id}");
      if (at == std::string::npos) return unsupported(reason::realtime_request::path_missing);
      path.replace(at, 4, *setup.session_id);
    }
    if (setup.extensions) {
      if (!fact->options) return unsupported(reason::realtime_request::options_not_admitted);
      if (!setup.extensions->root().is_object() || descriptor::check_value(*fact->options, setup.extensions->root()))
        return bad(reason::realtime_request::options_invalid);
    }
    auto credential = endpoints::credential(fact->auth, api_key);
    if (auto* refused = std::get_if<Error>(&credential)) return std::move(*refused);
    std::string origin(descriptor.base_url());
    if (origin.starts_with("https://")) origin.replace(0, 5, "wss");
    else if (origin.starts_with("http://")) origin.replace(0, 4, "ws");
    Connection connection{origin + path};
    if (setup.live_role == LiveRole::Sideband && setup.graceful_close)
      connection.url += *setup.graceful_close ? "?graceful_close=true" : "?graceful_close=false";
    if (auto& header = std::get<0>(credential)) connection.headers.push_back(std::move(*header));
    for (const auto& header : fact->headers) connection.headers.push_back(header);
    return connection;
  }
  if (live_interactions) {
    if (setup.output.empty()) return bad(reason::realtime_request::transcription_setup_invalid);
    if (setup.resume) return unsupported(reason::realtime_request::resume_unsupported);
    if (setup.interaction_id) {
      if (!interaction_id_valid(*setup.interaction_id)) return bad(reason::realtime_request::interaction_id_invalid);
      if (!setup.model.empty() && !token(setup.model)) return bad(reason::realtime_request::model_invalid);
    } else if (!token(setup.model)) {
      return bad(reason::realtime_request::model_invalid);
    }
    if (setup.input_mode && *setup.input_mode != "immediate" && *setup.input_mode != "silent")
      return bad(reason::realtime_request::input_mode_invalid);
    if (setup.previous_interaction_id && !interaction_id_valid(*setup.previous_interaction_id))
      return bad(reason::realtime_request::interaction_id_invalid);
    if (setup.api_revision && !header_token_valid(*setup.api_revision))
      return bad(reason::realtime_request::api_revision_invalid);
  } else {
    // The model is a path segment at Google (`models/<model>`) and a query parameter at OpenAI.
    if (!token(setup.model)) return bad(reason::realtime_request::model_invalid);
    if (setup.output.empty() && (!setup.voice.empty() || !setup.instructions.empty() || !setup.tools.empty() || setup.output_transcription ||
                                 !setup.transcription_model.empty() || setup.resume || !setup.output_audio.empty()))
      return bad(reason::realtime_request::transcription_setup_invalid);
    // Google Live turns its automatic activity detection off through the `realtimeInputConfig` option.
    if (!setup.turn_detection && fact->shape == "google") return unsupported(reason::realtime_request::turn_detection_unsupported);
  }
  if (!format_of(fact->audio_input, setup.input_audio) || !format_of(fact->audio_output, setup.output_audio))
    return bad(reason::realtime_request::audio_format_invalid);
  if (setup.voice.size() > 128 || setup.instructions.size() > descriptor.policy()->resources().request_bytes)
    return bad(reason::realtime_request::setup_bounds);
  for (const auto& tool : setup.tools)
    if (tool.name.empty() || tool.name.size() > 128 || (tool.parameters && !tool.parameters->root().is_object())) return bad(reason::realtime_request::tool_invalid);
  if (setup.extensions) {
    if (!fact->options) return unsupported(reason::realtime_request::options_not_admitted);
    if (!setup.extensions->root().is_object() || descriptor::check_value(*fact->options, setup.extensions->root()))
      return bad(reason::realtime_request::options_invalid);
  }
  // The endpoint fact's scheme: a descriptor's connection.auth is for its chat calls.
  auto credential = endpoints::credential(fact->auth, api_key);
  if (auto* refused = std::get_if<Error>(&credential)) return std::move(*refused);
  std::string origin(descriptor.base_url());
  if (origin.starts_with("https://")) origin.replace(0, 5, "wss");
  else if (origin.starts_with("http://")) origin.replace(0, 4, "ws");
  Connection connection{origin + path};
  // An OpenAI transcription session names its model in the session update.
  if (fact->shape == "openai") connection.url += setup.output.empty() ? std::string("?intent=transcription") : "?model=" + setup.model;
  if (auto& header = std::get<0>(credential)) connection.headers.push_back(std::move(*header));
  if (live_interactions && setup.api_revision) connection.headers.emplace_back("api-revision", *setup.api_revision);
  for (const auto& header : fact->headers) connection.headers.push_back(header);
  return connection;
}

std::unique_ptr<Codec> make_codec(const descriptor::ValidatedDescriptor& descriptor, SemanticLimits limits) {
  return make_codec(descriptor, Endpoint::Auto, LiveRole::Primary, limits);
}

std::unique_ptr<Codec> make_codec(const descriptor::ValidatedDescriptor& descriptor, Endpoint endpoint, LiveRole role,
                                  SemanticLimits limits) {
  const auto* fact = fact_of(descriptor, endpoint);
  if (!fact) return nullptr;
  if (fact->endpoint == "live_sessions") return std::make_unique<OpenAILiveCodec>(descriptor, *fact, role, limits);
  if (fact->endpoint == "realtime_translations") return std::make_unique<OpenAITranslationsCodec>(descriptor, *fact, limits);
  if (fact->endpoint == "live_interactions") return std::make_unique<GoogleLiveInteractionsCodec>(descriptor, *fact, limits);
  if (fact->shape == "google") return std::make_unique<GoogleCodec>(descriptor, *fact, limits);
  if (fact->shape == "openai") return std::make_unique<OpenAICodec>(descriptor, *fact, limits);
  return nullptr;
}

EndpointFacts transcription_facts(const descriptor::ValidatedDescriptor& descriptor, const Setup& setup) {
  constexpr std::string_view operation = "connect";
  auto facts = endpoints::call_facts(descriptor, "realtime", operation, setup.model);
  facts.dimensions = endpoints::dimensions(operation, {}, setup.extensions);
  auto seconds = endpoints::requested("item:second", std::nullopt);
  seconds.source = EndpointQuantity::Source::StatedSeconds;
  facts.quantities.push_back(std::move(seconds));
  facts.quantities.push_back(endpoints::input_limited("input"));
  facts.quantities.push_back(endpoints::output_limited());
  return facts;
}

pricing::EndpointBound response_bound(const descriptor::ValidatedDescriptor& descriptor, const Setup& setup, const ResponseInput& input,
                                      const descriptor::ModelCatalogue& catalogue) {
  pricing::EndpointBound out;
  const auto block = [&](pricing::UnboundedBy by, std::string subject, std::string detail) {
    out.unbounded.push_back({by, std::move(subject), std::move(detail)});
    return out;
  };
  const auto* fact = fact_of(descriptor, setup.endpoint);
  if (!fact) return block(pricing::UnboundedBy::Unmodeled, "realtime", "the origin has no realtime fact");
  if (setup.extensions && (!fact->options || !setup.extensions->root().is_object() || descriptor::check_value(*fact->options, setup.extensions->root())))
    return block(pricing::UnboundedBy::Unmodeled, "extensions", "the origin's realtime fact does not admit the setup's extensions");
  if (descriptor::openrouter_gateway(descriptor))
    return block(pricing::UnboundedBy::RouteCeiling, setup.model, "a realtime session at a routing gateway has no route ceiling to pin");
  if (fact->endpoint == "live_interactions")
    return block(pricing::UnboundedBy::Unmodeled, "live_interactions",
                 "Live Interactions sessions are turnless and billed cumulatively by duration and tokens");
  if (fact->endpoint == "live_sessions")
    return block(pricing::UnboundedBy::Unmodeled, "live_sessions",
                 "OpenAI Live sessions are turnless and billed cumulatively by duration");
  if (fact->endpoint == "realtime_translations")
    return block(pricing::UnboundedBy::Unmodeled, "realtime_translations",
                 "OpenAI realtime translation sessions are continuous streams billed cumulatively");
  if (setup.output.empty()) {
    const auto facts = transcription_facts(descriptor, setup);
    pricing::EndpointWorstCaseInput call;
    call.facts = &facts;
    call.stated_seconds = input.audio_seconds;
    if (const auto& tokens = input.input_tokens) {
      std::uint64_t sum = tokens->text;
      if (tokens->audio > std::numeric_limits<std::uint64_t>::max() - sum) return block(pricing::UnboundedBy::Overflow, setup.model, "the input tokens do not fit 64 bits");
      sum += tokens->audio;
      if (tokens->image > std::numeric_limits<std::uint64_t>::max() - sum) return block(pricing::UnboundedBy::Overflow, setup.model, "the input tokens do not fit 64 bits");
      call.measured_input_tokens = sum + tokens->image;
    }
    return pricing::endpoint_worst_case(call, catalogue);
  }
  const auto billing = descriptor.policy()->endpoint_billing("realtime", descriptor.base_url(), "connect");
  if (billing == descriptor::EndpointBilling::None) {
    out.total = UsdAmount{0, Evidence::Derived, CostRounding::CeilingCatalogueProduct};
    out.model = setup.model;
    out.attempts = 1;
    return out;
  }
  if (billing != descriptor::EndpointBilling::Model)
    return block(pricing::UnboundedBy::Billing, "realtime/connect", "the policy does not state whether the provider bills the operation");
  pricing::RealtimeResponseInput response;
  response.family = descriptor.family();
  response.origin = descriptor.base_url();
  response.model = setup.model;
  response.audio_output = std::find(setup.output.begin(), setup.output.end(), Modality::Audio) != setup.output.end();
  // The cap the fact names, sent as an extension of the setup: an unsigned integer above zero is a cap, any other value
  // none.
  if (!fact->output_cap.empty() && setup.extensions)
    if (const auto cap = setup.extensions->root().get(fact->output_cap); cap.is_uint() && cap.as_uint()) response.output_tokens = cap.as_uint();
  // The Google codec keeps Live's thoughts beside the output total (google_usage): the cap does not count them. With
  // tools, Live may count a tool-use prompt beside the input.
  const bool google = fact->shape == "google";
  response.thinking_beside_output = google;
  response.tool_prompt_beside_input = google && !setup.tools.empty();
  response.input_tokens = input.input_tokens;
  response.audio_seconds = input.audio_seconds;
  out = pricing::realtime_response_bound(response, catalogue);
  const auto refuse = [&](std::string subject, std::string detail) {
    out.total.reset();
    out.lines.clear();
    out.entry.clear();
    out.model.clear();
    out.attempts = 0;
    out.unbounded.push_back({pricing::UnboundedBy::Unmodeled, std::move(subject), std::move(detail)});
  };
  // One command may start several responses while the provider detects turns by itself (a pause, the user speaking
  // over the model), and each reads again the output of the one before, which no bound the host stated covers.
  if (google) {
    constexpr std::string_view off[]{"realtimeInputConfig", "automaticActivityDetection", "disabled"};
    auto member = setup.extensions ? setup.extensions->root() : json::Value{};
    for (const auto key : off) member = member.get(key);
    if (!member.is_bool() || !member.as_bool())
      refuse("realtimeInputConfig.automaticActivityDetection.disabled", "Live detects the user's turns and answers by itself, so one input may start several responses");
  } else if (setup.turn_detection) {
    refuse("turn_detection", "the provider detects the user's turns and answers by itself, so one input may start several responses");
  }
  // A transcript of the user's audio bills a transcription beside the response (OpenAI's `transcription_model`), and
  // the session commits no turn for it, so no usage of it reaches the host.
  if (setup.input_transcription) refuse("input_transcription", "the session bills a transcription of the user's audio that no usage reports");
  return out;
}
}  // namespace sp::realtime
