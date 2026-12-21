// Realtime session codecs (D8), against the official SDKs. tests/conformance/realtime records one scripted
// scenario through google-genai Live and the OpenAI realtime client; the SDK's codecs must send the same frames for
// the same setup and commands, once canonicalized, and decode the recorded server frames into the expected events
// and per-turn completions.
// Usage: sp_realtime_tests <fixture directory>
#include "codecs/realtime.h"
#include "codecs/realtime_translations.h"
#include "core/media.h"
#include "core/pricing.h"
#include "descriptor/catalogue.h"
#include "descriptor/policy.h"
#include "descriptor/presets.h"
#include "json/json.h"
#include "sp/config_defaults.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>

namespace {
using namespace sp;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); } while (false)
std::filesystem::path fixtures;
std::vector<std::string> lines(const std::string& name) {
  std::ifstream in(fixtures / name, std::ios::binary);
  CHECK(in.good());
  std::vector<std::string> out;
  for (std::string line; std::getline(in, line);) if (!line.empty()) out.push_back(line);
  return out;
}
std::shared_ptr<const json::Document> document(std::string_view text) {
  auto parsed = json::parse(text);
  CHECK(std::holds_alternative<json::Document>(parsed));
  return std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
}
// The built-in policy with its `endpoints` replaced.
std::variant<descriptor::PolicySnapshot, descriptor::ConfigError> policy_with(std::string_view endpoints) {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  CHECK(std::holds_alternative<json::Document>(parsed));
  std::string text = "{";
  for (auto member : std::get<json::Document>(parsed).root().members()) {
    if (text.size() > 1) text += ',';
    text += json::quote(member.key) + ":" + (member.key == "endpoints" ? std::string(endpoints) : member.value.dump());
  }
  return descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
}
// The canonical form two frames are compared in: keys sorted; for Google, keys in camelCase (the official SDK sends
// some in snake_case, which the service takes as the same); base64 payloads as their bytes, whatever the alphabet.
std::string camel(std::string_view key) {
  std::string out;
  bool upper = false;
  for (const char c : key) {
    if (c == '_') { upper = true; continue; }
    out += upper ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
    upper = false;
  }
  return out;
}
std::string canonical(json::Value value, bool google, std::string_view key = {}) {
  if (value.is_object()) {
    std::map<std::string, std::string> members;
    for (auto member : value.members()) {
      const auto name = google ? camel(member.key) : std::string(member.key);
      members[name] = canonical(member.value, google, name);
    }
    std::string out = "{";
    for (const auto& [name, text] : members) out += (out.size() > 1 ? "," : "") + json::quote(name) + ":" + text;
    return out + "}";
  }
  if (value.is_array()) {
    std::string out = "[";
    for (auto item : value.elements()) out += (out.size() > 1 ? "," : "") + canonical(item, google);
    return out + "]";
  }
  if (value.is_string() && (key == "data" || key == "audio" || key == "delta")) {
    std::string text(value.as_string()), bytes;
    std::replace(text.begin(), text.end(), '-', '+');
    std::replace(text.begin(), text.end(), '_', '/');
    while (text.size() % 4) text += '=';
    if (base64_decode(text, bytes)) return "bytes:" + std::to_string(bytes.size()) + ":" + base64_encode(bytes);
  }
  return value.dump();
}
std::string canonical(std::string_view text, bool google) { return canonical(document(text)->root(), google); }
std::vector<std::string> frames_of(std::variant<std::vector<realtime::Frame>, Error> result) {
  if (const auto* error = std::get_if<Error>(&result)) throw std::runtime_error("encode refused: " + error->safe_message);
  std::vector<std::string> out;
  for (const auto& frame : std::get<std::vector<realtime::Frame>>(result)) out.push_back(frame.data);
  return out;
}
std::string pcm_ramp(std::size_t repeats) {
  std::string out;
  for (std::size_t r = 0; r < repeats; ++r) for (int i = 0; i < 256; ++i) out += static_cast<char>(i);
  return out;
}
realtime::Tool weather(std::string_view parameters) { return {"get_weather", "The weather in a city.", document(parameters)}; }

// The client side: the frames each codec sends equal the official SDK's for the scenario.
void outbound(const descriptor::ValidatedDescriptor& d, bool google, const realtime::Setup& setup, const std::vector<realtime::Command>& commands,
              const std::string& golden) {
  auto codec = realtime::make_codec(d);
  CHECK(codec);
  auto sent = frames_of(codec->open(setup));
  for (const auto& command : commands) for (auto& frame : frames_of(codec->encode(command))) sent.push_back(std::move(frame));
  const auto expected = lines(golden);
  CHECK(sent.size() == expected.size());
  for (std::size_t i = 0; i < sent.size(); ++i)
    if (canonical(sent[i], google) != canonical(expected[i], google))
      throw std::runtime_error(golden + " frame " + std::to_string(i) + " differs:\n  sdk:      " + canonical(sent[i], google) + "\n  official: " + canonical(expected[i], google));
}
// The server side: the recorded frames, decoded in order by `codec`, or by a fresh codec of the descriptor.
std::vector<realtime::Event> inbound(const descriptor::ValidatedDescriptor& d, const std::string& recording,
                                     realtime::Codec* opened = nullptr) {
  auto fresh = opened ? nullptr : realtime::make_codec(d);
  auto* codec = opened ? opened : fresh.get();
  std::vector<realtime::Event> events;
  for (const auto& line : lines(recording)) {
    auto decoded = codec->decode(false, line);
    if (auto* error = std::get_if<Error>(&decoded)) throw std::runtime_error("decode failed: " + error->safe_message + " on " + line.substr(0, 80));
    for (auto& event : std::get<std::vector<realtime::Event>>(decoded)) events.push_back(std::move(event));
  }
  return events;
}
template <class T> std::vector<const T*> all(const std::vector<realtime::Event>& events) {
  std::vector<const T*> out;
  for (const auto& event : events) if (const auto* value = std::get_if<T>(&event)) out.push_back(value);
  return out;
}

void google_live() {
  const auto d = descriptor::presets::google_generate();
  realtime::Setup setup;
  setup.model = "gemini-3.8-live";
  setup.instructions = "Answer briefly.";
  setup.voice = "Puck";
  setup.input_transcription = setup.output_transcription = true;
  setup.resume = "";
  setup.tools = {weather(R"({"type":"OBJECT","properties":{"city":{"type":"STRING"}},"required":["city"]})")};
  outbound(d, true, setup,
           {realtime::Audio{pcm_ramp(25)}, realtime::EndAudio{}, realtime::Text{"And in Seoul?"},
            realtime::ToolResult{"call-1", "get_weather", document(R"({"temperature":21})")}},
           "google-client.jsonl");
  const auto events = inbound(d, "google-server.jsonl");
  CHECK(std::holds_alternative<realtime::Ready>(events.front()));
  const auto transcripts = all<realtime::Transcript>(events);
  CHECK(transcripts.size() == 2 && transcripts[0]->input && transcripts[0]->text == "What is the weather?" && !transcripts[1]->input);
  CHECK(all<realtime::TurnAborted>(events).size() == 1);
  const auto calls = all<realtime::ToolCallEvent>(events);
  CHECK(calls.size() == 1 && calls[0]->id == "call-1" && calls[0]->name == "get_weather" && calls[0]->arguments->root().get("city").as_string() == "Seoul");
  const auto turns = all<realtime::TurnCommitted>(events);
  CHECK(turns.size() == 2);
  // The tool call ends the first turn; the spoken answer is the second.
  CHECK(turns[0]->turn.stop.kind == StopKind::ToolUse);
  const auto& answer = turns[1]->turn;
  CHECK(answer.stop.kind == StopKind::EndTurn && answer.usage.input_total->value == 120 && answer.usage.output_total->value == 40);
  // The tokens of each modality stay with the totals, so a lease can tell audio from text.
  CHECK(answer.usage.extra.at("promptTokensDetails.TEXT").value == 100 && answer.usage.extra.at("promptTokensDetails.AUDIO").value == 20 &&
        answer.usage.extra.at("responseTokensDetails.AUDIO").value == 40);
  const auto* audio = std::get_if<Media>(&answer.messages.at(0).parts.at(0));
  CHECK(audio && audio->kind == MediaKind::Audio && audio->mime == "audio/pcm;rate=24000" && audio->transcript == "It is 21 degrees in Seoul." &&
        base64_decoded_size(*audio->data) == 1024);
  CHECK(all<realtime::AudioDelta>(events).size() == 1 && all<realtime::AudioDelta>(events)[0]->pcm.size() == 1024);
  const auto resume = all<realtime::ResumptionUpdate>(events);
  CHECK(resume.size() == 1 && resume[0]->handle == "resume-1" && resume[0]->resumable);
  const auto drain = all<realtime::DrainNotice>(events);
  CHECK(drain.size() == 1 && drain[0]->time_left == std::chrono::milliseconds(10000));
  // Voice activity, and the empty messages an idle session sends.
  auto codec = realtime::make_codec(d);
  CHECK(std::get<std::vector<realtime::Event>>(codec->decode(true, "{}")).empty());
  const auto activity = std::get<std::vector<realtime::Event>>(codec->decode(true, R"({"voiceActivity":{"type":"ACTIVITY_END","audioOffset":"3.760s"}})"));
  CHECK(activity.size() == 1 && std::holds_alternative<realtime::SpeechStopped>(activity[0]));
  // Refusals before any I/O.
  CHECK(std::get<Error>(codec->encode(realtime::Cancel{})).kind == ErrorKind::Unsupported);
  auto spaced = setup; spaced.model = "models/gemini";
  CHECK(std::holds_alternative<Error>(realtime::connect(d, spaced, "key")));
  auto foreign = setup; foreign.extensions = document(R"({"generationConfig":{}})");
  CHECK(std::get<Error>(realtime::connect(d, foreign, "key")).reason == "request.realtime.options_invalid");
  auto admitted = setup; admitted.extensions = document(R"({"realtimeInputConfig":{"automaticActivityDetection":{"disabled":true}}})");
  const auto connection = std::get<realtime::Connection>(realtime::connect(d, admitted, "key"));
  CHECK(connection.url == "wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent" &&
        connection.headers.at(0) == (std::pair<std::string, std::string>{"x-goog-api-key", "key"}));
  CHECK(document(frames_of(realtime::make_codec(d)->open(admitted))[0])->root().get("setup").get("realtimeInputConfig").get("automaticActivityDetection").get("disabled").as_bool());
}

void openai_realtime() {
  const auto d = descriptor::presets::openai_chat();
  realtime::Setup setup;
  setup.model = "gpt-realtime-2.1-mini";
  setup.instructions = "Answer briefly.";
  setup.voice = "alloy";
  setup.input_transcription = true;
  setup.transcription_model = "gpt-live-transcribe";
  setup.tools = {weather(R"({"type":"object","properties":{"city":{"type":"string"}},"required":["city"]})")};
  outbound(d, false, setup,
           {realtime::Audio{pcm_ramp(25)}, realtime::EndAudio{}, realtime::Text{"And in Seoul?"},
            realtime::ToolResult{"call-1", "get_weather", document(R"({"temperature":21})")}, realtime::Respond{}, realtime::Cancel{}},
           "openai-client.jsonl");
  const auto events = inbound(d, "openai-server.jsonl");
  const auto* ready = std::get_if<realtime::Ready>(&events.front());
  CHECK(ready && ready->session_id == "sess-1");
  const auto turns = all<realtime::TurnCommitted>(events);
  CHECK(turns.size() == 1);
  const auto& answer = turns[0]->turn;
  CHECK(answer.stop.kind == StopKind::EndTurn && answer.usage.input_total->value == 120 && answer.usage.output_total->value == 40 && answer.usage.total->value == 160);
  CHECK(answer.usage.extra.at("input_token_details.text_tokens").value == 100 && answer.usage.extra.at("input_token_details.audio_tokens").value == 20 &&
        answer.usage.extra.at("output_token_details.audio_tokens").value == 40 && answer.usage.cache_read && answer.usage.cache_read->value == 0 &&
        !answer.usage.extra.contains("input_token_details.cached_tokens"));
  const auto* audio = std::get_if<Media>(&answer.messages.at(0).parts.at(0));
  CHECK(audio && audio->transcript == "It is 21 degrees." && base64_decoded_size(*audio->data) == 1024 && answer.messages[0].id == "resp-1");
  CHECK(all<realtime::Transcript>(events).size() == 1 && all<realtime::TurnAborted>(events).size() == 1);
  // The model is a query parameter; the key a bearer header.
  const auto connection = std::get<realtime::Connection>(realtime::connect(d, setup, "key"));
  CHECK(connection.url == "wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1-mini" && connection.headers.at(0).second == "Bearer key");
  auto untranscribed = setup; untranscribed.transcription_model.clear();
  CHECK(std::holds_alternative<Error>(realtime::make_codec(d)->open(untranscribed)));
  CHECK(std::holds_alternative<Error>(realtime::connect(descriptor::presets::anthropic_messages(), setup, "key")));
  // An error event and a message that is not JSON.
  auto codec = realtime::make_codec(d);
  const auto error = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"type":"error","error":{"type":"invalid_request_error","code":"invalid_value","message":"x"}})"));
  CHECK(std::get<realtime::ProviderError>(error.at(0)).error.vendor_code == "invalid_value");
  CHECK(std::get<Error>(codec->decode(false, "not json")).reason == "realtime.message.invalid");
}

// An OpenAI response.done ends the turn by its status: completed is EndTurn, and incomplete is read by the reason its
// status_details state (content_filter, max_output_tokens), MaxTokens when it states none. A status the codec does not
// know, or a reason it does not know, is Unknown with that value as the raw stop, never EndTurn. A failure-class status
// is the provider's error.
void response_statuses() {
  const auto d = descriptor::presets::openai_chat();
  // The events of a response.done with `status` and, when given, `status_details`, after a text delta when `content`.
  const auto done = [&](realtime::Codec& codec, std::string_view status, std::string_view details, bool content) {
    if (content) CHECK(std::get<std::vector<realtime::Event>>(codec.decode(false, R"({"type":"response.output_text.delta","delta":"hi"})")).size() == 1);
    return std::get<std::vector<realtime::Event>>(codec.decode(false, R"({"type":"response.done","response":{"id":"r","status":)" +
        json::quote(status) + (details.empty() ? std::string() : ",\"status_details\":" + std::string(details)) + "}}"));
  };
  const auto events_of = [&](std::string_view status, std::string_view details, bool content) {
    auto codec = realtime::make_codec(d);
    return done(*codec, status, details, content);
  };
  const auto turn_of = [&](std::string_view status, std::size_t errors = 0, std::string_view details = {}) {
    const auto events = events_of(status, details, true);
    const auto turns = all<realtime::TurnCommitted>(events);
    CHECK(turns.size() == 1 && turns[0]->turn.joined_text() == "hi" && all<realtime::ProviderError>(events).size() == errors);
    return turns[0]->turn.stop;
  };
  const auto completed = turn_of("completed"), incomplete = turn_of("incomplete");
  CHECK(completed.kind == StopKind::EndTurn && completed.raw == "completed");
  CHECK(incomplete.kind == StopKind::MaxTokens && incomplete.raw == "incomplete");
  for (const std::string_view status : {"unexpected", "Error"}) {
    const auto unexpected = turn_of(status);
    CHECK(unexpected.kind == StopKind::Unknown && unexpected.raw == status);
  }
  const auto failed = turn_of("failed", 1);
  CHECK(failed.kind == StopKind::Unknown && failed.raw == "failed");
  // An incomplete response by its reason: a blocked one does not read as a truncated one.
  const auto filtered = turn_of("incomplete", 0, R"({"type":"incomplete","reason":"content_filter"})");
  CHECK(filtered.kind == StopKind::ContentFilter && filtered.raw == "content_filter");
  const auto capped = turn_of("incomplete", 0, R"({"type":"incomplete","reason":"max_output_tokens"})");
  CHECK(capped.kind == StopKind::MaxTokens && capped.raw == "max_output_tokens");
  const auto other = turn_of("incomplete", 0, R"({"type":"incomplete","reason":"future_reason"})");
  CHECK(other.kind == StopKind::Unknown && other.raw == "future_reason");
  // Without content as well, a stop the codec cannot name ends a turn, so it is delivered. An empty cancelled or
  // failed response commits none, and neither does an empty incomplete one whose reason the codec names.
  const auto unnamed_events = events_of("unexpected", {}, false);
  const auto unnamed = all<realtime::TurnCommitted>(unnamed_events);
  CHECK(unnamed.size() == 1 && unnamed[0]->turn.stop.kind == StopKind::Unknown && unnamed[0]->turn.stop.raw == "unexpected");
  const auto reason_events = events_of("incomplete", R"({"type":"incomplete","reason":"future_reason"})", false);
  const auto unnamed_reason = all<realtime::TurnCommitted>(reason_events);
  CHECK(unnamed_reason.size() == 1 && unnamed_reason[0]->turn.stop.kind == StopKind::Unknown && unnamed_reason[0]->turn.stop.raw == "future_reason");
  CHECK(all<realtime::TurnCommitted>(events_of("cancelled", {}, false)).empty() && all<realtime::TurnAborted>(events_of("cancelled", {}, false)).size() == 1);
  CHECK(all<realtime::TurnCommitted>(events_of("failed", {}, false)).empty() && all<realtime::ProviderError>(events_of("failed", {}, false)).size() == 1);
  for (const std::string_view reason : {"content_filter", "max_output_tokens"})
    CHECK(all<realtime::TurnCommitted>(events_of("incomplete", R"({"type":"incomplete","reason":")" + std::string(reason) + "\"}", false)).empty());
  CHECK(all<realtime::TurnCommitted>(events_of("incomplete", {}, false)).empty());
  // A failure-class status other than the lifecycle's own is the provider's error, with or without content, and
  // commits no turn; what the response carried does not reach the next turn.
  for (const bool content : {false, true}) {
    auto codec = realtime::make_codec(d);
    const auto erred = done(*codec, "error", {}, content);
    CHECK(all<realtime::TurnCommitted>(erred).empty() && all<realtime::ProviderError>(erred).size() == 1);
    CHECK(std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"type":"response.output_text.delta","delta":"next"})")).size() == 1);
    const auto next_events = done(*codec, "completed", {}, false);
    const auto next = all<realtime::TurnCommitted>(next_events);
    CHECK(next.size() == 1 && next[0]->turn.joined_text() == "next" && next[0]->turn.stop.kind == StopKind::EndTurn);
  }
}
// A turn's usage keeps what the provider reports beside the totals.
void usage_details() {
  {
    auto codec = realtime::make_codec(descriptor::presets::google_generate());
    std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"serverContent":{"modelTurn":{"parts":[{"text":"hi"}]}}})"));
    const auto events = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"serverContent":{"turnComplete":true},"usageMetadata":{
        "promptTokenCount":50,"cachedContentTokenCount":10,"responseTokenCount":6,"totalTokenCount":56,"thoughtsTokenCount":4,"toolUsePromptTokenCount":3,
        "promptTokensDetails":[{"modality":"AUDIO","tokenCount":30},{"modality":"TEXT","tokenCount":20}],"cacheTokensDetails":[{"modality":"TEXT","tokenCount":10}],
        "responseTokensDetails":[{"modality":"TEXT","tokenCount":6}],"toolUsePromptTokensDetails":[{"modality":"TEXT","tokenCount":3},{"modality":7},{"tokenCount":1}]}})"));
    const auto& usage = all<realtime::TurnCommitted>(events).at(0)->turn.usage;
    CHECK(usage.input_total->value == 50 && usage.output_total->value == 6 && usage.total->value == 56 && usage.cache_read->value == 10);
    CHECK(usage.extra.at("thoughtsTokenCount").value == 4 && usage.extra.at("toolUsePromptTokenCount").value == 3 &&
          usage.extra.at("promptTokensDetails.AUDIO").value == 30 && usage.extra.at("promptTokensDetails.TEXT").value == 20 &&
          usage.extra.at("cacheTokensDetails.TEXT").value == 10 && usage.extra.at("responseTokensDetails.TEXT").value == 6 &&
          usage.extra.at("toolUsePromptTokensDetails.TEXT").value == 3);
    CHECK(usage.extra.size() == 7);
    // A turn without a usage message has none, and one turn's usage does not follow it into the next.
    std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"serverContent":{"modelTurn":{"parts":[{"text":"again"}]}}})"));
    const auto next = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"serverContent":{"turnComplete":true}})"));
    const auto& bare = all<realtime::TurnCommitted>(next).at(0)->turn.usage;
    CHECK(!bare.input_total && bare.extra.empty());
  }
  {
    auto codec = realtime::make_codec(descriptor::presets::openai_chat());
    const auto events = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"type":"response.done","response":{"id":"r","status":"completed","usage":{
        "total_tokens":30,"input_tokens":20,"output_tokens":10,"input_token_details":{"text_tokens":5,"audio_tokens":9,"image_tokens":6,"cached_tokens":4,
        "cached_tokens_details":{"text_tokens":1,"audio_tokens":3}},"output_token_details":{"text_tokens":2,"audio_tokens":8,"reasoning_tokens":1}}}})"));
    const auto& usage = all<realtime::TurnCommitted>(events).at(0)->turn.usage;
    CHECK(usage.input_total->value == 20 && usage.output_total->value == 10 && usage.total->value == 30 && usage.cache_read->value == 4 &&
          usage.reasoning->value == 1);
    CHECK(usage.extra.at("input_token_details.text_tokens").value == 5 && usage.extra.at("input_token_details.audio_tokens").value == 9 &&
          usage.extra.at("input_token_details.image_tokens").value == 6 && usage.extra.at("input_token_details.cached_tokens_details.audio_tokens").value == 3 &&
          usage.extra.at("input_token_details.cached_tokens_details.text_tokens").value == 1 && usage.extra.at("output_token_details.text_tokens").value == 2 &&
          usage.extra.at("output_token_details.audio_tokens").value == 8);
    CHECK(usage.extra.size() == 7);
    // The input by modality sums to the input total: 5 + 9 + 6 = 20.
    CHECK(usage.quality == UsageQuality::Consistent && usage.conflicts.empty());
  }
  {
    // A transcription that bills tokens reports them by modality too.
    realtime::Setup setup;
    setup.model = "gpt-live-transcribe";
    setup.output = {};
    auto codec = realtime::make_codec(descriptor::presets::openai_chat());
    frames_of(codec->open(setup));
    const auto events = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"type":"conversation.item.input_audio_transcription.completed","item_id":"i","transcript":"hi",
        "usage":{"type":"tokens","total_tokens":14,"input_tokens":12,"input_token_details":{"text_tokens":0,"audio_tokens":12},"output_tokens":2}})"));
    const auto& usage = all<realtime::TurnCommitted>(events).at(0)->turn.usage;
    CHECK(usage.input_total->value == 12 && usage.output_total->value == 2 && usage.extra.at("input_token_details.audio_tokens").value == 12);
  }
}

// A tool-call turn ends with a message of its own that carries its usage: Google Live sent `toolCall`, then
// `generationComplete`, then `turnComplete` with `usageMetadata` on 2026-10-20. The turn commits there, with the usage
// of the turn that made the calls, and the answer that follows has the usage of its own.
void tool_turn_usage() {
  const auto d = descriptor::presets::google_generate();
  const auto feed = [](realtime::Codec& codec, std::string_view message) { return std::get<std::vector<realtime::Event>>(codec.decode(false, message)); };
  const std::string call = R"({"toolCall":{"functionCalls":[{"name":"get_weather","args":{"city":"Seoul"},"id":"call-1"}]}})";
  const std::string audio = R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"data":"AAE=","mimeType":"audio/pcm;rate=24000"}}]}}})";
  {
    auto codec = realtime::make_codec(d);
    feed(*codec, R"({"setupComplete":{}})");
    const auto calls = feed(*codec, call);
    CHECK(all<realtime::ToolCallEvent>(calls).size() == 1 && all<realtime::TurnCommitted>(calls).empty());
    CHECK(feed(*codec, R"({"serverContent":{"generationComplete":true}})").empty());
    const auto ended = feed(*codec, R"({"serverContent":{"turnComplete":true},"usageMetadata":{"promptTokenCount":609,"responseTokenCount":12,"totalTokenCount":621,
        "promptTokensDetails":[{"modality":"TEXT","tokenCount":338},{"modality":"AUDIO","tokenCount":222}],"thoughtsTokenCount":56}})");
    const auto turns = all<realtime::TurnCommitted>(ended);
    CHECK(turns.size() == 1 && turns[0]->turn.stop.kind == StopKind::ToolUse && turns[0]->turn.usage.input_total->value == 609 &&
          turns[0]->turn.usage.output_total->value == 12 && turns[0]->turn.usage.extra.at("promptTokensDetails.AUDIO").value == 222);
    CHECK(std::holds_alternative<ToolCall>(turns[0]->turn.messages.at(0).parts.at(0)));
    feed(*codec, audio);
    const auto finished = feed(*codec, R"({"serverContent":{"turnComplete":true},"usageMetadata":{"promptTokenCount":700,"responseTokenCount":30,"totalTokenCount":730}})");
    const auto answer = all<realtime::TurnCommitted>(finished);
    CHECK(answer.size() == 1 && answer[0]->turn.stop.kind == StopKind::EndTurn && answer[0]->turn.usage.input_total->value == 700 && answer[0]->turn.usage.extra.empty());
    CHECK(std::get<std::vector<realtime::Event>>(codec->finish()).empty());
  }
  {
    // No ending message: the content of the next turn closes the held one, ahead of it, without usage.
    auto codec = realtime::make_codec(d);
    feed(*codec, call);
    const auto next = feed(*codec, audio);
    CHECK(next.size() == 2 && std::holds_alternative<realtime::TurnCommitted>(next[0]) && std::holds_alternative<realtime::AudioDelta>(next[1]));
    const auto& held = std::get<realtime::TurnCommitted>(next[0]).turn;
    CHECK(held.stop.kind == StopKind::ToolUse && !held.usage.input_total);
    // Another batch of calls is another turn.
    auto again = realtime::make_codec(d);
    feed(*again, call);
    const auto second = feed(*again, call);
    CHECK(second.size() == 2 && std::holds_alternative<realtime::TurnCommitted>(second[0]) && std::holds_alternative<realtime::ToolCallEvent>(second[1]));
    // The user speaking over the model closes it, ahead of the abort.
    auto spoken = realtime::make_codec(d);
    feed(*spoken, call);
    const auto cut = feed(*spoken, R"({"serverContent":{"interrupted":true}})");
    CHECK(cut.size() == 2 && std::holds_alternative<realtime::TurnCommitted>(cut[0]) && std::holds_alternative<realtime::TurnAborted>(cut[1]));
  }
  {
    // The end of the session settles a turn still waiting, once.
    auto codec = realtime::make_codec(d);
    feed(*codec, call);
    const auto tail = std::get<std::vector<realtime::Event>>(codec->finish());
    CHECK(tail.size() == 1 && std::get<realtime::TurnCommitted>(tail[0]).turn.stop.kind == StopKind::ToolUse);
    CHECK(std::get<std::vector<realtime::Event>>(codec->finish()).empty());
  }
}

// The audio formats come from the endpoint's fact.
void audio_formats() {
  const auto session = [](const descriptor::ValidatedDescriptor& d, std::string input, std::string output) {
    realtime::Setup setup;
    setup.model = "model-x";
    setup.input_audio = std::move(input);
    setup.output_audio = std::move(output);
    auto codec = realtime::make_codec(d);
    auto opened = frames_of(codec->open(setup));
    return std::make_pair(std::move(codec), std::move(opened));
  };
  {
    const auto d = descriptor::presets::openai_chat();
    auto [codec, opened] = session(d, {}, {});
    const auto first = document(opened.at(0));
    const auto update = first->root().get("session").get("audio");
    CHECK(update.get("input").get("format").dump() == R"({"type":"audio/pcm","rate":24000})" && update.get("output").get("format").dump() == R"({"type":"audio/pcm","rate":24000})");
    CHECK(codec->input_rate() == 24000 && codec->input_bytes_per_second() == 48000);
    const auto delta = std::get<std::vector<realtime::Event>>(codec->decode(false, R"({"type":"response.output_audio.delta","delta":"AAE="})"));
    CHECK(std::get<realtime::AudioDelta>(delta.at(0)).mime == "audio/pcm;rate=24000");
    // G.711 has no rate on the wire and a byte per sample.
    auto [g711, chosen] = session(d, "audio/pcmu", "audio/pcma");
    const auto second = document(chosen.at(0));
    const auto selected = second->root().get("session").get("audio");
    CHECK(selected.get("input").get("format").dump() == R"({"type":"audio/pcmu"})" && selected.get("output").get("format").dump() == R"({"type":"audio/pcma"})");
    CHECK(g711->input_rate() == 8000 && g711->input_bytes_per_second() == 8000);
    const auto law = std::get<std::vector<realtime::Event>>(g711->decode(false, R"({"type":"response.output_audio.delta","delta":"AAE="})"));
    CHECK(std::get<realtime::AudioDelta>(law.at(0)).mime == "audio/pcma");
    // A transcription session takes the input format.
    realtime::Setup transcription;
    transcription.model = "model-x";
    transcription.output = {};
    transcription.input_audio = "audio/pcmu";
    const auto opened_transcription = frames_of(realtime::make_codec(d)->open(transcription));
    CHECK(document(opened_transcription.at(0))->root().get("session").get("audio").get("input").get("format").dump() == R"({"type":"audio/pcmu"})");
    // A format the fact does not list is refused, in the setup check and by the codec.
    realtime::Setup foreign;
    foreign.model = "model-x";
    foreign.input_audio = "audio/pcm;rate=16000";
    CHECK(std::get<Error>(realtime::connect(d, foreign, "key")).reason == "request.realtime.audio_format_invalid");
    CHECK(std::holds_alternative<Error>(realtime::make_codec(d)->open(foreign)));
    foreign.input_audio.clear();
    foreign.output_audio = "audio/pcm;rate=16000";
    CHECK(std::get<Error>(realtime::connect(d, foreign, "key")).reason == "request.realtime.audio_format_invalid");
  }
  {
    // Google defaults to 16 kHz input (and also accepts 8 kHz PCM); the chunk names the chosen format.
    const auto d = descriptor::presets::google_generate();
    auto [codec, opened] = session(d, {}, {});
    CHECK(codec->input_rate() == 16000 && codec->input_bytes_per_second() == 32000);
    CHECK(document(frames_of(codec->encode(realtime::Audio{"ab"})).at(0))->root().get("realtimeInput").get("audio").get("mimeType").as_string() == "audio/pcm;rate=16000");
    realtime::Setup foreign;
    foreign.model = "model-x";
    foreign.input_audio = "audio/pcmu";
    CHECK(std::get<Error>(realtime::connect(d, foreign, "key")).reason == "request.realtime.audio_format_invalid");
  }
  {
    // The fact decides: another rate for Google is a change of the fact, not of the code.
    auto policy = policy_with(R"([{"endpoint":"realtime","shape":"google","origins":["https://generativelanguage.googleapis.com"],"paths":{"connect":"/ws/live"},"auth":"x-goog-api-key",
        "audio":{"input":[{"mime":"audio/pcm;rate=8000","rate":8000,"sample_bytes":2},{"mime":"audio/pcm;rate=48000","rate":48000,"sample_bytes":2}],
                 "output":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2}]}}])");
    CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
    descriptor::presets::PresetOptions options;
    options.policy = std::get<descriptor::PolicySnapshot>(policy);
    const auto d = descriptor::presets::google_generate(std::move(options));
    auto [codec, opened] = session(d, {}, {});
    CHECK(codec->input_rate() == 8000 && codec->input_bytes_per_second() == 16000);
    CHECK(document(frames_of(codec->encode(realtime::Audio{"ab"})).at(0))->root().get("realtimeInput").get("audio").get("mimeType").as_string() == "audio/pcm;rate=8000");
    auto [wide, wide_opened] = session(d, "audio/pcm;rate=48000", {});
    CHECK(wide->input_rate() == 48000 && wide->input_bytes_per_second() == 96000);
    CHECK(document(frames_of(wide->encode(realtime::Audio{"ab"})).at(0))->root().get("realtimeInput").get("audio").get("mimeType").as_string() == "audio/pcm;rate=48000");
  }
}

// The facts a realtime endpoint carries are checked when the policy loads.
void policy_facts() {
  const auto refused_at = [](std::string_view endpoints, std::string_view pointer) {
    const auto loaded = policy_with(endpoints);
    CHECK(std::holds_alternative<descriptor::ConfigError>(loaded) && std::get<descriptor::ConfigError>(loaded).pointer == pointer);
  };
  const auto fact = [](std::string_view audio, std::string_view more = {}) {
    return R"([{"endpoint":"realtime","shape":"openai","origins":["https://api.openai.com"],"paths":{"connect":"/v1/realtime"})" + std::string(audio) + std::string(more) + "}]";
  };
  const std::string good = R"(,"audio":{"input":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2}],"output":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}]})";
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy_with(fact(good))));
  const auto format = [](std::string_view mime, std::string_view rate = "24000", std::string_view width = "2") {
    return R"(,"audio":{"input":[{"mime":")" + std::string(mime) + R"(","rate":)" + std::string(rate) + R"(,"sample_bytes":)" + std::string(width) +
           R"(}],"output":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}]})";
  };
  refused_at(fact(""), "/endpoints/audio");
  refused_at(fact(R"(,"audio":{"input":[],"output":[]})"), "/endpoints/audio/input");
  refused_at(fact(R"(,"audio":{"input":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}]})"), "/endpoints/audio");
  refused_at(fact(format("audio/pcm;rate=16000")), "/endpoints/audio/input");   // the parameter is not the rate
  refused_at(fact(format("audio/pcm;codec=x")), "/endpoints/audio/input");
  refused_at(fact(format("text/plain")), "/endpoints/audio/input");
  refused_at(fact(format("Audio/PCM")), "/endpoints/audio/input");
  refused_at(fact(format("audio/pcm", "0")), "/endpoints/audio/input");
  refused_at(fact(format("audio/pcm", "24000", "0")), "/endpoints/audio/input");
  refused_at(fact(format("audio/pcm", "24000", "5")), "/endpoints/audio/input");
  refused_at(fact(R"(,"audio":{"input":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1},{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}],"output":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}]})"),
             "/endpoints/audio/input");
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy_with(fact(good, R"(,"close_codes":[{"code":3000,"status":401},{"code":1007,"reason":"x","status":401}])"))));
  refused_at(fact(good, R"(,"close_codes":[{"code":999,"status":401}])"), "/endpoints/close_codes");
  refused_at(fact(good, R"(,"close_codes":[{"code":3000,"status":99}])"), "/endpoints/close_codes");
  refused_at(fact(good, R"(,"close_codes":[{"code":3000,"status":401},{"code":3000,"status":403}])"), "/endpoints/close_codes");
  refused_at(fact(good, R"(,"close_codes":[{"code":3000}])"), "/endpoints/close_codes");
  // They belong to a realtime endpoint.
  refused_at(R"([{"endpoint":"images","shape":"openai","origins":["https://api.openai.com"],"paths":{"generate":"/v1/images"})" + good + "}]", "/endpoints");
  // The handshake sets its own headers, so a fact may not name them.
  for (const auto name : {"Upgrade", "Sec-WebSocket-Key", "Sec-WebSocket-Version", "Sec-WebSocket-Extensions", "Sec-WebSocket-Protocol", "sec-websocket-accept"})
    refused_at(fact(good, std::string(R"(,"headers":{")") + name + R"(":"x"})"), "/endpoints/headers");
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy_with(fact(good, R"(,"headers":{"OpenAI-Beta":"realtime=v1"})"))));
  // The shipped facts pin the formats.
  const auto* google = descriptor::builtin_policy()->endpoint("realtime", "https://generativelanguage.googleapis.com");
  CHECK(google && google->audio_input.size() == 2 && google->audio_input[0].mime == "audio/pcm;rate=16000" &&
        google->audio_input[1].mime == "audio/pcm;rate=8000" && google->audio_output.at(0).rate == 24000);
  const auto* openai = descriptor::builtin_policy()->endpoint("realtime", "https://api.openai.com");
  CHECK(openai && openai->audio_input.size() == 3 && openai->audio_input.at(0).mime == "audio/pcm;rate=24000" && openai->audio_input.at(1).mime == "audio/pcmu" &&
        openai->audio_input.at(1).sample_bytes == 1);
  CHECK(google->close_codes.size() == 1 && google->close_codes[0].code == 1007 && google->close_codes[0].status == 400 &&
        openai->close_codes.size() == 1 && openai->close_codes[0].code == 3000 && openai->close_codes[0].status == 401);
}
}  // namespace

// Transcription sessions (no output modalities). The server frames were recorded live on 2026-10-20, ids shortened.
void transcription() {
  realtime::Setup setup;
  setup.output = {};
  {
    const auto d = descriptor::presets::google_generate();
    setup.model = "gemini-3.5-transcribe-live";
    auto codec = realtime::make_codec(d);
    const auto opened = frames_of(codec->open(setup));
    CHECK(opened.size() == 1 && canonical(opened[0], true) ==
          canonical(R"({"setup":{"model":"models/gemini-3.5-transcribe-live","generationConfig":{"responseModalities":["TEXT"]},"inputAudioTranscription":{}}})", true));
    const auto events = inbound(d, "google-transcription-server.jsonl", codec.get());
    const auto transcripts = all<realtime::Transcript>(events);
    CHECK(transcripts.size() == 3 && transcripts[0]->partial && transcripts[0]->text == "What is the" && transcripts[1]->partial &&
          !transcripts[2]->partial && transcripts[2]->input && transcripts[2]->text == "What is the capital of France?");
    const auto turns = all<realtime::TurnCommitted>(events);
    CHECK(turns.size() == 1 && turns[0]->turn.messages.size() == 1 && turns[0]->turn.messages[0].role == Role::User &&
          std::get<Text>(turns[0]->turn.messages[0].parts.at(0)).value == "What is the capital of France?" && turns[0]->turn.stop.raw == "transcribed");
    CHECK(std::holds_alternative<realtime::Connection>(realtime::connect(d, setup, "key")));
  }
  {
    const auto d = descriptor::presets::openai_chat();
    setup.model = "gpt-live-transcribe";
    const auto connection = std::get<realtime::Connection>(realtime::connect(d, setup, "key"));
    CHECK(connection.url == "wss://api.openai.com/v1/realtime?intent=transcription");
    auto codec = realtime::make_codec(d);
    const auto opened = frames_of(codec->open(setup));
    CHECK(opened.size() == 1 && canonical(opened[0], false) ==
          canonical(R"({"type":"session.update","session":{"type":"transcription","audio":{"input":{"format":{"type":"audio/pcm","rate":24000},"transcription":{"model":"gpt-live-transcribe"},"turn_detection":null}}}})", false));
    // The host ends the utterance.
    CHECK(frames_of(codec->encode(realtime::EndAudio{})) == std::vector<std::string>{R"({"type":"input_audio_buffer.commit"})"});
    const auto events = inbound(d, "openai-transcription-server.jsonl", codec.get());
    const auto transcripts = all<realtime::Transcript>(events);
    CHECK(transcripts.size() == 4 && transcripts[0]->partial && transcripts[0]->text == " What" && transcripts[1]->text == " What is the" &&
          transcripts[2]->text == " What is the capital of France?" && !transcripts[3]->partial && transcripts[3]->text == "What is the capital of France?");
    const auto turns = all<realtime::TurnCommitted>(events);
    CHECK(turns.size() == 1 && turns[0]->turn.messages.at(0).role == Role::User && turns[0]->turn.usage.extra.at("seconds").value == 4 &&
          turns[0]->turn.usage.stage == UsageStage::Final);
  }
  // A transcription session answers nothing, so it takes none of what shapes an answer.
  for (const auto& change : std::vector<std::function<void(realtime::Setup&)>>{
           [](realtime::Setup& s) { s.voice = "alloy"; }, [](realtime::Setup& s) { s.instructions = "Be brief."; },
           [](realtime::Setup& s) { s.output_transcription = true; }, [](realtime::Setup& s) { s.tools.push_back(weather("{}")); },
           [](realtime::Setup& s) { s.transcription_model = "x"; }, [](realtime::Setup& s) { s.output_audio = "audio/pcm;rate=24000"; }}) {
    auto refused = setup;
    change(refused);
    const auto result = realtime::connect(descriptor::presets::openai_chat(), refused, "key");
    CHECK(std::holds_alternative<Error>(result) && std::get<Error>(result).reason == "request.realtime.transcription_setup_invalid");
  }
}

// A turn's usage prices at the audio rates: the estimate reads the audio counts under the names the codecs write
// (OpenAI `input_token_details.audio_tokens` and `output_token_details.audio_tokens`, Google `promptTokensDetails.AUDIO`
// and `responseTokensDetails.AUDIO`). The recordings' turns carry 100 text and 20 audio tokens in and 40 audio tokens
// out. At the rates below that is 100 x 4e-6 + 20 x 32e-6 + 40 x 64e-6 USD = 3'600'000 nano-USD; at the text rates it
// would be 1'120'000.
void turn_usage_is_priced() {
  auto loaded = descriptor::load_catalogue(R"({"version":1,"models":[
    {"id":"audio-model","pricing":{"input":"0.000004","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064"}},
    {"id":"text-only-model","pricing":{"input":"0.000004","output":"0.000016"}},
    {"id":"thinking-model","pricing":{"input":"0.000004","output":"0.000016","reasoning":"0.00004"}},
    {"id":"image-model","pricing":{"input":"0.000004","output":"0.000016","input_image":"0.00001"}}]})");
  CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(loaded));
  const auto catalogue = std::get<descriptor::CatalogueSnapshot>(loaded);
  const ServedModel audio{"audio-model", "audio-model", ServedRelation::Exact}, text_only{"text-only-model", "text-only-model", ServedRelation::Exact};
  const auto openai_events = inbound(descriptor::presets::openai_chat(), "openai-server.jsonl");
  const auto openai = all<realtime::TurnCommitted>(openai_events);
  CHECK(openai.size() == 1);
  auto estimate = pricing::estimate(*catalogue, "openai.chat", "", audio, openai[0]->turn.usage);
  CHECK(estimate.total && estimate.total->nano_usd == 3'600'000u && estimate.unpriced.empty());
  // Audio without an audio rate has no total, as in a Chat usage.
  estimate = pricing::estimate(*catalogue, "openai.chat", "", text_only, openai[0]->turn.usage);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"input_audio", "output_audio"}));
  const auto google_events = inbound(descriptor::presets::google_generate(), "google-server.jsonl");
  const auto google = all<realtime::TurnCommitted>(google_events);
  CHECK(google.size() == 2);
  estimate = pricing::estimate(*catalogue, "google.generate", "", audio, google[1]->turn.usage);
  CHECK(estimate.total && estimate.total->nano_usd == 3'600'000u && estimate.unpriced.empty());
  estimate = pricing::estimate(*catalogue, "google.generate", "", text_only, google[1]->turn.usage);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"input_audio", "output_audio"}));
  // Live's thoughts are counted beside the response tokens, not within them: 100 input, 40 response and 500 thought
  // tokens bill 400'000 + 640'000 nano-USD and the thoughts at the reasoning rate 4e-5, else at the output rate 1.6e-5.
  auto live = realtime::make_codec(descriptor::presets::google_generate());
  std::get<std::vector<realtime::Event>>(live->decode(false, R"({"serverContent":{"modelTurn":{"parts":[{"text":"hi"}]}}})"));
  const auto thinking_events = std::get<std::vector<realtime::Event>>(live->decode(false,
      R"({"serverContent":{"turnComplete":true},"usageMetadata":{"promptTokenCount":100,"responseTokenCount":40,"thoughtsTokenCount":500,"totalTokenCount":140}})"));
  const auto thinking = all<realtime::TurnCommitted>(thinking_events);
  CHECK(thinking.size() == 1 && thinking[0]->turn.usage.extra.at("thoughtsTokenCount").value == 500 && !thinking[0]->turn.usage.reasoning);
  const ServedModel thinks{"thinking-model", "thinking-model", ServedRelation::Exact};
  estimate = pricing::estimate(*catalogue, "google.generate", "", thinks, thinking[0]->turn.usage);
  CHECK(estimate.total && estimate.total->nano_usd == 400'000u + 640'000u + 20'000'000u && estimate.unpriced.empty());
  estimate = pricing::estimate(*catalogue, "google.generate", "", text_only, thinking[0]->turn.usage);
  CHECK(estimate.total && estimate.total->nano_usd == 400'000u + 640'000u + 8'000'000u);
  // OpenAI realtime counts image input tokens under `input_token_details.image_tokens`: 100 of 1000 input tokens at the
  // image input rate 1e-5, or no total where the entry has none.
  auto image_turn = openai[0]->turn.usage;
  image_turn.input_total = Count{1000, Evidence::Reported};
  image_turn.extra.clear();
  image_turn.extra["input_token_details.image_tokens"] = Count{100, Evidence::Reported};
  image_turn.output_total = Count{10, Evidence::Reported};
  estimate = pricing::estimate(*catalogue, "openai.chat", "", ServedModel{"image-model", "image-model", ServedRelation::Exact}, image_turn);
  CHECK(estimate.total && estimate.total->nano_usd == 900u * 4000u + 100u * 10'000u + 10u * 16'000u);
  estimate = pricing::estimate(*catalogue, "openai.chat", "", text_only, image_turn);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"input_image"}));
  // Google Live names image tokens only in its prompt breakdown, which a Generate usage shares; the codec copies them to
  // their own counter, so they bill at `input_image` too: 100 of 1000 input tokens, and 10 output tokens.
  auto images = realtime::make_codec(descriptor::presets::google_generate());
  std::get<std::vector<realtime::Event>>(images->decode(false, R"({"serverContent":{"modelTurn":{"parts":[{"text":"hi"}]}}})"));
  const auto image_events = std::get<std::vector<realtime::Event>>(images->decode(false,
      R"({"serverContent":{"turnComplete":true},"usageMetadata":{"promptTokenCount":1000,"responseTokenCount":10,"totalTokenCount":1010,
          "promptTokensDetails":[{"modality":"TEXT","tokenCount":900},{"modality":"IMAGE","tokenCount":100}]}})"));
  const auto& live_images = all<realtime::TurnCommitted>(image_events).at(0)->turn.usage;
  CHECK(live_images.extra.at(std::string(pricing::realtime_image_tokens)).value == 100 && live_images.extra.at("promptTokensDetails.IMAGE").value == 100);
  estimate = pricing::estimate(*catalogue, "google.generate", "", ServedModel{"image-model", "image-model", ServedRelation::Exact}, live_images);
  CHECK(estimate.total && estimate.total->nano_usd == 900u * 4000u + 100u * 10'000u + 10u * 16'000u);
  estimate = pricing::estimate(*catalogue, "google.generate", "", text_only, live_images);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"input_image"}));
  // A Generate usage with the same breakdown still bills its image tokens at the input rate.
  auto generated = live_images;
  generated.extra.erase(std::string(pricing::realtime_image_tokens));
  estimate = pricing::estimate(*catalogue, "google.generate", "", text_only, generated);
  CHECK(estimate.total && estimate.total->nano_usd == 1000u * 4000u + 10u * 16'000u);
}

// The reasons of a bound, as "<kind> [<subject>]; ...".
std::string reasons_of(const pricing::EndpointBound& bound) {
  std::string out;
  for (const auto& reason : bound.unbounded) out += std::string(pricing::to_string(reason.by)) + " [" + reason.subject + "]; ";
  return out;
}
// A rate in nano-USD per million tokens, from its decimal USD per token.
std::uint64_t rate(std::string_view usd) { return *pricing::per_million(usd); }
// Rates times tokens, rounded up once to whole nano-USD.
std::uint64_t nano(std::initializer_list<std::pair<std::uint64_t, std::string_view>> lines) {
  std::uint64_t sum = 0;
  for (const auto& [tokens, usd] : lines) sum += tokens * rate(usd);
  return (sum + 999'999) / 1'000'000;
}

// The bound of one model response of a session (#124): the host states the response's input by modality, the setup
// states the output cap, and the catalogue prices each modality at its own rate. For every turn within those, the
// estimate of its usage is at most the bound.
void response_bounds() {
  auto loaded = descriptor::load_catalogue(R"({"version":1,"models":[
    {"id":"audio-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064"}},
    {"id":"text-only-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016"}},
    {"id":"thinking-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","reasoning":"0.00004"}},
    {"id":"reasoning-audio-model","output_limit":4096,"pricing":{"input":"0.000004","cache_read":"0.000002","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064","reasoning":"0.0001"}},
    {"id":"dense-model","output_limit":4096,"pricing":{"input":"0.000004","input+1000":"0.000008","cache_read":"0.000001","output":"0.000016","input_audio":"0.000032","cache_read_audio":"0.00005",
                                                       "input_image":"0.00001","output_audio":"0.000064","reasoning":"0.00004","request":"0.0001"}},
    {"id":"dear-cache-model","output_limit":4096,"pricing":{"input":"0.000004","cache_read":"0.000006","output":"0.000016","input_audio":"0.000032","cache_read_audio":"0.000003",
                                                            "input_image":"0.000002","output_audio":"0.000064"}},
    {"id":"variable-audio-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","input_audio":"-1","output_audio":"0.000064"}},
    {"id":"seconds-audio-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064","item:second":"0.0001"}},
    {"id":"ceiling-model","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064","ceiling_input":"0.0001","ceiling_output":"0.0001"}},
    {"id":"gpt-live-transcribe","pricing":{"input":"0","output":"0","item:second":"0.0001"}},
    {"id":"gpt-realtime-2.1-mini","output_limit":4096,"pricing":{"input":"0.000004","output":"0.000016","input_audio":"0.000032","output_audio":"0.000064"}},
    {"id":"tokens-transcribe","input_limit":1000,"output_limit":100,"pricing":{"input":"0.000004","output":"0.000016"}}]})");
  CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(loaded));
  const auto& catalogue = *std::get<descriptor::CatalogueSnapshot>(loaded);
  const auto openai = descriptor::presets::openai_chat();
  const auto google = descriptor::presets::google_generate();
  const auto served = [](std::string model) { return ServedModel{model, model, ServedRelation::Exact}; };
  const auto capped = [](std::string model, std::string_view cap, std::vector<realtime::Modality> output = {realtime::Modality::Audio}) {
    realtime::Setup setup;
    setup.model = std::move(model);
    setup.output = std::move(output);
    // Only the host starts a response.
    setup.turn_detection = false;
    if (!cap.empty()) setup.extensions = document(R"({"max_output_tokens":)" + std::string(cap) + "}");
    return setup;
  };
  const auto stated = [](std::uint64_t text, std::uint64_t audio, std::uint64_t image = 0) {
    realtime::ResponseInput input;
    input.input_tokens = pricing::RealtimeInputTokens{text, audio, image};
    return input;
  };

  // The policy names the option that caps a response's output: OpenAI's, and none at Google. It names a property of
  // the fact's options that admits an integer, on a realtime fact.
  CHECK(descriptor::builtin_policy()->endpoint("realtime", "https://api.openai.com")->output_cap == "max_output_tokens");
  CHECK(descriptor::builtin_policy()->endpoint("realtime", "https://generativelanguage.googleapis.com")->output_cap.empty());
  {
    const auto fact = [](std::string_view more) {
      return R"([{"endpoint":"realtime","shape":"openai","origins":["https://api.openai.com"],"paths":{"connect":"/v1/realtime"},)"
             R"("audio":{"input":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}],"output":[{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}]},)"
             R"("options":{"type":"object","properties":{"cap":{"type":"integer","minimum":1},"word":{"type":"string","max_length":8}}})" + std::string(more) + "}]";
    };
    const auto refused_at = [](const std::string& endpoints, std::string_view pointer) {
      const auto result = policy_with(endpoints);
      CHECK(std::holds_alternative<descriptor::ConfigError>(result) && std::get<descriptor::ConfigError>(result).pointer == pointer);
    };
    const auto accepted = policy_with(fact(R"(,"output_cap":"cap")"));
    CHECK(std::holds_alternative<descriptor::PolicySnapshot>(accepted) &&
          std::get<descriptor::PolicySnapshot>(accepted)->endpoint("realtime", "https://api.openai.com")->output_cap == "cap");
    refused_at(fact(R"(,"output_cap":"word")"), "/endpoints/output_cap");
    refused_at(fact(R"(,"output_cap":"other")"), "/endpoints/output_cap");
    refused_at(fact(R"(,"output_cap":1)"), "/endpoints/output_cap");
    refused_at(R"([{"endpoint":"images","shape":"openai","origins":["https://api.openai.com"],"paths":{"generate":"/v1/images"},"output_cap":"cap"}])",
               "/endpoints/output_cap");
  }

  // The recorded OpenAI turn: 100 text and 20 audio tokens in, 40 audio tokens out. Stated as its input, with a cap of
  // 40, the bound is that turn's estimate exactly: 100 x 4e-6 + 20 x 32e-6 + 40 x 64e-6 USD. The entry's output limit
  // (4096) is not the cap.
  const auto openai_turn = all<realtime::TurnCommitted>(inbound(openai, "openai-server.jsonl")).at(0)->turn.usage;
  auto bound = realtime::response_bound(openai, capped("audio-model", "40"), stated(100, 20), catalogue);
  CHECK(bound.total && bound.total->nano_usd == 3'600'000u && bound.unbounded.empty() && bound.entry == "audio-model" && bound.attempts == 1);
  CHECK(bound.lines.size() == 3 && bound.lines[0].unit == "input" && bound.lines[1].unit == "input_audio" && bound.lines[1].quantity == 20 &&
        bound.lines[1].rate == rate("0.000032") && bound.lines[2].unit == "output" && bound.lines[2].row == "output_audio" && bound.lines[2].quantity == 40);
  auto estimate = pricing::estimate(catalogue, "openai.chat", "https://api.openai.com", served("audio-model"), openai_turn);
  CHECK(estimate.total && estimate.total->nano_usd <= bound.total->nano_usd);
  // A text-only session bills no audio output: the cap at the output rate.
  bound = realtime::response_bound(openai, capped("audio-model", "40", {realtime::Modality::Text}), stated(100, 20), catalogue);
  CHECK(bound.total && bound.total->nano_usd == nano({{100, "0.000004"}, {20, "0.000032"}, {40, "0.000016"}}));
  // The recorded Google turn, through the pure function with a cap the policy does not admit there: the same.
  const auto google_turn = all<realtime::TurnCommitted>(inbound(google, "google-server.jsonl")).at(1)->turn.usage;
  pricing::RealtimeResponseInput live;
  live.family = "google.generate";
  live.origin = "https://generativelanguage.googleapis.com";
  live.model = "audio-model";
  live.audio_output = true;
  live.output_tokens = 40;
  live.thinking_beside_output = true;
  live.thinking_tokens = 0;
  live.input_tokens = pricing::RealtimeInputTokens{100, 20, 0};
  bound = pricing::realtime_response_bound(live, catalogue);
  estimate = pricing::estimate(catalogue, "google.generate", live.origin, served("audio-model"), google_turn);
  CHECK(bound.total && bound.total->nano_usd == 3'600'000u && estimate.total && estimate.total->nano_usd <= bound.total->nano_usd);

  // Reasoning the output total counts bills at the reasoning rate, the dearest output rate here: 40 reasoning tokens
  // of an OpenAI turn at 1e-4 USD.
  auto reasoned = openai_turn;
  reasoned.extra.clear();
  reasoned.reasoning = Count{40, Evidence::Reported};
  bound = realtime::response_bound(openai, capped("reasoning-audio-model", "40"), stated(100, 20), catalogue);
  estimate = pricing::estimate(catalogue, "openai.chat", "https://api.openai.com", served("reasoning-audio-model"), reasoned);
  CHECK(bound.total && bound.total->nano_usd == nano({{100, "0.000004"}, {20, "0.000032"}, {40, "0.0001"}}));
  CHECK(estimate.total && estimate.total->nano_usd == nano({{120, "0.000004"}, {40, "0.0001"}}) && estimate.total->nano_usd <= bound.total->nano_usd);
  // Google Live's thoughts bill beside the output: 100 in, 40 out and 500 thoughts, against a thinking cap of 500.
  live.model = "thinking-model";
  live.audio_output = false;
  live.input_tokens = pricing::RealtimeInputTokens{100, 0, 0};
  live.thinking_tokens = 500;
  auto live_turn = std::get<std::vector<realtime::Event>>(realtime::make_codec(google)->decode(false,
      R"({"serverContent":{"modelTurn":{"parts":[{"text":"hi"}]},"turnComplete":true},"usageMetadata":{"promptTokenCount":100,"responseTokenCount":40,"thoughtsTokenCount":500,"totalTokenCount":140}})"));
  const auto thinking_turn = all<realtime::TurnCommitted>(live_turn).at(0)->turn.usage;
  bound = pricing::realtime_response_bound(live, catalogue);
  estimate = pricing::estimate(catalogue, "google.generate", live.origin, served("thinking-model"), thinking_turn);
  CHECK(bound.total && bound.total->nano_usd == nano({{100, "0.000004"}, {40, "0.00004"}, {500, "0.00004"}}));
  CHECK(estimate.total && estimate.total->nano_usd == 21'040'000u && estimate.total->nano_usd <= bound.total->nano_usd);
  live.thinking_tokens.reset();
  CHECK(reasons_of(pricing::realtime_response_bound(live, catalogue)) == "OutputCap [reasoning]; ");

  // No cap: none set, OpenAI's "inf", and Google, where the policy admits none and thinking has no cap either.
  CHECK(reasons_of(realtime::response_bound(openai, capped("audio-model", ""), stated(100, 20), catalogue)) == "OutputCap []; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("audio-model", R"("inf")"), stated(100, 20), catalogue)) == "OutputCap []; ");
  realtime::Setup google_setup;
  google_setup.model = "audio-model";
  bound = realtime::response_bound(google, google_setup, stated(100, 20), catalogue);
  CHECK(!bound.total && reasons_of(bound) == "OutputCap []; OutputCap [reasoning]; Unmodeled [realtimeInputConfig.automaticActivityDetection.disabled]; " &&
        bound.lines.empty() && bound.model.empty());
  google_setup.extensions = document(R"({"realtimeInputConfig":{"automaticActivityDetection":{"disabled":true}}})");
  CHECK(reasons_of(realtime::response_bound(google, google_setup, stated(100, 20), catalogue)) == "OutputCap []; OutputCap [reasoning]; ");
  // With tools, Live may bill a tool-use prompt beside the input, which no price covers.
  google_setup.tools.push_back(weather("{}"));
  CHECK(reasons_of(realtime::response_bound(google, google_setup, stated(100, 20), catalogue)) ==
        "OutputCap []; OutputCap [reasoning]; Unmodeled [toolUsePromptTokenCount]; ");
  // Google's own switch is the option; the typed member is refused there.
  auto typed_off = google_setup;
  typed_off.turn_detection = false;
  CHECK(std::get<Error>(realtime::connect(google, typed_off, "key")).reason == "request.realtime.turn_detection_unsupported");
  CHECK(std::get<Error>(realtime::make_codec(google)->open(typed_off)).reason == "request.realtime.turn_detection_unsupported");
  // OpenAI with its turn detection on: one input may start several responses.
  auto detected = capped("audio-model", "40");
  detected.turn_detection = true;
  bound = realtime::response_bound(openai, detected, stated(100, 20), catalogue);
  CHECK(!bound.total && reasons_of(bound) == "Unmodeled [turn_detection]; " && bound.lines.empty() && bound.model.empty() && bound.attempts == 0);
  // Off, the session update says so.
  {
    auto off = realtime::make_codec(openai);
    const auto frames = frames_of(off->open(capped("audio-model", "40")));
    CHECK(document(frames.at(0))->root().get("session").get("audio").get("input").get("turn_detection").is_null());
    auto on = realtime::make_codec(openai);
    CHECK(!document(frames_of(on->open(detected)).at(0))->root().get("session").get("audio").get("input").get("turn_detection").valid());
  }
  // A cap of zero is no cap.
  {
    auto zero = live;
    zero.output_tokens = 0;
    zero.thinking_tokens = 0;
    CHECK(reasons_of(pricing::realtime_response_bound(zero, catalogue)) == "OutputCap []; ");
  }
  // A modality with tokens and no rate of its own is not priced at the text rates.
  CHECK(reasons_of(realtime::response_bound(openai, capped("text-only-model", "40", {realtime::Modality::Text}), stated(100, 20), catalogue)) == "ModelPrice [input_audio]; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("text-only-model", "40"), stated(100, 0), catalogue)) == "ModelPrice [output_audio]; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("audio-model", "40"), stated(100, 0, 10), catalogue)) == "ModelPrice [input_image]; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("variable-audio-model", "40"), stated(100, 20), catalogue)) == "ModelPrice [input_audio]; ");
  CHECK(realtime::response_bound(openai, capped("variable-audio-model", "40"), stated(100, 0), catalogue).total);
  // Audio stated in seconds: no fact converts seconds to tokens.
  auto seconds = stated(100, 0);
  seconds.audio_seconds = 3;
  CHECK(reasons_of(realtime::response_bound(openai, capped("audio-model", "40"), seconds, catalogue)) == "Quantity [input_audio]; ");
  seconds.audio_seconds = 0;
  CHECK(realtime::response_bound(openai, capped("audio-model", "40"), seconds, catalogue).total);
  // No stated input, no entry, an item unit no token counts, a route ceiling, extensions the fact does not admit.
  CHECK(reasons_of(realtime::response_bound(openai, capped("audio-model", "40"), {}, catalogue)) == "InputBound []; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("unknown-model", "40"), stated(1, 0), catalogue)) == "ModelPrice [unknown-model]; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("seconds-audio-model", "40"), stated(1, 0), catalogue)) == "Unmodeled [item:second]; ");
  CHECK(reasons_of(realtime::response_bound(openai, capped("ceiling-model", "40"), stated(1, 0), catalogue)) == "RouteCeiling [ceiling-model]; ");
  auto foreign = capped("audio-model", "40");
  foreign.extensions = document(R"({"max_output_tokens":40,"temperature":1})");
  CHECK(reasons_of(realtime::response_bound(openai, foreign, stated(1, 0), catalogue)) == "Unmodeled [extensions]; ");
  // A transcript of the user's audio bills a transcription no turn reports.
  auto transcribed = capped("audio-model", "40");
  transcribed.input_transcription = true;
  transcribed.transcription_model = "gpt-live-transcribe";
  bound = realtime::response_bound(openai, transcribed, stated(100, 20), catalogue);
  CHECK(!bound.total && bound.lines.empty() && reasons_of(bound) == "Unmodeled [input_transcription]; " && bound.model.empty() && bound.attempts == 0);

  // A committed turn names the setup's model and the one the provider reports, so the estimate finds its entry.
  {
    auto opened = realtime::make_codec(openai);
    frames_of(opened->open(capped("gpt-realtime-2.1-mini", "40")));
    const auto events = inbound(openai, "openai-server.jsonl", opened.get());
    const auto& turn = all<realtime::TurnCommitted>(events).at(0)->turn;
    CHECK(turn.model.requested == "gpt-realtime-2.1-mini" && turn.model.served == "gpt-realtime-2.1-mini" && turn.model.relation == ServedRelation::Exact);
    const auto priced = pricing::estimate(catalogue, "openai.chat", "https://api.openai.com", turn.model, turn.usage);
    CHECK(priced.total && priced.total->nano_usd == 3'600'000u && priced.entry == "gpt-realtime-2.1-mini");
    auto live_codec = realtime::make_codec(google);
    realtime::Setup live_setup;
    live_setup.model = "gpt-realtime-2.1-mini";
    frames_of(live_codec->open(live_setup));
    const auto live_events = inbound(google, "google-server.jsonl", live_codec.get());
    const auto& live_model = all<realtime::TurnCommitted>(live_events).at(1)->turn.model;
    CHECK(live_model.requested == "gpt-realtime-2.1-mini" && live_model.served.empty() && live_model.relation == ServedRelation::NotReported);
  }

  // Transcription sessions bill by the second where the entry prices it: the recorded OpenAI utterance of 4 seconds.
  realtime::Setup transcribe;
  transcribe.output = {};
  transcribe.model = "gpt-live-transcribe";
  realtime::ResponseInput utterance;
  utterance.audio_seconds = 4;
  bound = realtime::response_bound(openai, transcribe, utterance, catalogue);
  CHECK(bound.total && bound.total->nano_usd == nano({{4, "0.0001"}}));
  auto transcriber = realtime::make_codec(openai);
  frames_of(transcriber->open(transcribe));
  const auto heard = all<realtime::TurnCommitted>(inbound(openai, "openai-transcription-server.jsonl", transcriber.get())).at(0)->turn.usage;
  pricing::EndpointCounted counted;
  counted.usage = &heard;
  counted.items = {{"item:second", heard.extra.at("seconds").value}};
  counted.model = served("gpt-live-transcribe");
  const auto facts = realtime::transcription_facts(openai, transcribe);
  CHECK(facts.endpoint == "realtime" && facts.operation == "connect" && facts.billing == descriptor::EndpointBilling::Model);
  const auto heard_cost = pricing::endpoint_estimate(facts, counted, catalogue);
  CHECK(heard_cost.total && heard_cost.total->nano_usd == bound.total->nano_usd && pricing::beyond_bound(bound, heard_cost).empty());
  // The chat estimate prices the turn's seconds the same way: at `item:second`, the tokens at their declared zeros.
  auto heard_estimate = pricing::estimate(catalogue, "openai.chat", "https://api.openai.com", served("gpt-live-transcribe"), heard);
  CHECK(heard_estimate.total && heard_estimate.total->nano_usd == bound.total->nano_usd && heard_estimate.unpriced.empty());
  // No `item:second` row, token rates that are not declared zeros, or a second at a variable price: no total, never zero.
  heard_estimate = pricing::estimate(catalogue, "openai.chat", "https://api.openai.com", served("tokens-transcribe"), heard);
  CHECK(!heard_estimate.total && heard_estimate.unpriced == std::vector<std::string>({"input", "output", "item:second"}));
  {
    auto more = descriptor::load_catalogue(R"({"version":1,"models":[{"id":"seconds-only","pricing":{"item:second":"0.0001"}},
        {"id":"variable-second","pricing":{"input":"0","output":"0","item:second":"-1"}},{"id":"qualified-second","pricing":{"input":"0","output":"0","item:second[operation=transcribe]":"0.0001"}}]})");
    CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(more));
    const auto& other = *std::get<descriptor::CatalogueSnapshot>(more);
    // An entry with no token price at all prices no chat usage, as before.
    CHECK(pricing::estimate(other, "openai.chat", "", served("seconds-only"), heard).unpriced == std::vector<std::string>({"model"}));
    CHECK(pricing::estimate(other, "openai.chat", "", served("variable-second"), heard).unpriced == std::vector<std::string>({"item:second"}));
    CHECK(pricing::estimate(other, "openai.chat", "", served("qualified-second"), heard).unpriced == std::vector<std::string>({"item:second"}));
    // Zero seconds bill nothing.
    auto silent = heard;
    silent.extra.at("seconds").value = 0;
    const auto none = pricing::estimate(other, "openai.chat", "", served("variable-second"), silent);
    CHECK(none.total && none.total->nano_usd == 0);
  }
  // Without the length, and for an entry that prices no second, no bound.
  CHECK(reasons_of(realtime::response_bound(openai, transcribe, {}, catalogue)) == "Quantity [item:second]; ");
  transcribe.model = "tokens-transcribe";
  bound = realtime::response_bound(openai, transcribe, utterance, catalogue);
  CHECK(!bound.total && bound.unbounded.size() == 1 && bound.unbounded[0].by == pricing::UnboundedBy::ModelPrice);

  // Generated turns within their stated input and caps: the estimate is at most the bound.
  std::uint64_t seed = 124;
  const auto draw = [&](std::uint64_t below) {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    return below ? (seed >> 33) % below : 0;
  };
  std::size_t checked = 0;
  for (int i = 0; i < 400; ++i) {
    const std::string model = i % 3 == 0 ? "dense-model" : i % 3 == 1 ? "dear-cache-model" : "reasoning-audio-model";
    const bool images = model != "reasoning-audio-model", google_shaped = i % 2 == 1, speaks = i % 4 != 3, tools = i % 5 == 0;
    const std::uint64_t text = draw(3000), audio = draw(800), image = images ? draw(300) : 0, cap = 1 + draw(600);
    // The turn: at most the stated input of each modality, cache reads among its text and its audio, drawn apart (#219:
    // cached audio may exceed the text), at most the cap; no audio out when the setup answers in text.
    const std::uint64_t t = draw(text + 1), a = draw(audio + 1), im = draw(image + 1), cached_text = draw(t + 1), cached_audio = draw(a + 1);
    const std::uint64_t cached = cached_text + cached_audio;
    const std::uint64_t out = draw(cap + 1), reasoning = google_shaped ? 0 : draw(out + 1), out_audio = speaks ? draw(out - reasoning + 1) : 0;
    const std::uint64_t thoughts = google_shaped ? draw(200) : 0;
    Usage usage;
    usage.input_total = Count{t + a + im, Evidence::Reported};
    usage.cache_read = Count{cached, Evidence::Reported};
    usage.output_total = Count{out, Evidence::Reported};
    usage.stage = UsageStage::Final;
    if (google_shaped) {
      usage.extra["promptTokensDetails.TEXT"] = Count{t, Evidence::Reported};
      usage.extra["promptTokensDetails.AUDIO"] = Count{a, Evidence::Reported};
      usage.extra["cacheTokensDetails.AUDIO"] = Count{cached_audio, Evidence::Reported};
      usage.extra["cacheTokensDetails.TEXT"] = Count{cached - cached_audio, Evidence::Reported};
      if (im) {
        usage.extra["promptTokensDetails.IMAGE"] = Count{im, Evidence::Reported};
        usage.extra[std::string(pricing::realtime_image_tokens)] = Count{im, Evidence::Reported};
      }
      usage.extra["responseTokensDetails.AUDIO"] = Count{out_audio, Evidence::Reported};
      usage.extra["responseTokensDetails.TEXT"] = Count{out - out_audio, Evidence::Reported};
      if (thoughts) usage.extra["thoughtsTokenCount"] = Count{thoughts, Evidence::Reported};
    } else {
      usage.reasoning = Count{reasoning, Evidence::Reported};
      usage.extra["input_token_details.text_tokens"] = Count{t, Evidence::Reported};
      usage.extra["input_token_details.audio_tokens"] = Count{a, Evidence::Reported};
      usage.extra["input_token_details.image_tokens"] = Count{im, Evidence::Reported};
      usage.extra["input_token_details.cached_tokens_details.audio_tokens"] = Count{cached_audio, Evidence::Reported};
      usage.extra["input_token_details.cached_tokens_details.text_tokens"] = Count{cached - cached_audio, Evidence::Reported};
      usage.extra["output_token_details.audio_tokens"] = Count{out_audio, Evidence::Reported};
    }
    pricing::RealtimeResponseInput response;
    response.family = google_shaped ? "google.generate" : "openai.chat";
    response.origin = google_shaped ? "https://generativelanguage.googleapis.com" : "https://api.openai.com";
    response.model = model;
    response.audio_output = speaks;
    response.output_tokens = cap;
    response.thinking_beside_output = google_shaped;
    response.thinking_tokens = 200;
    response.input_tokens = pricing::RealtimeInputTokens{text, audio, image};
    // With tools Live may count a tool-use prompt beside the input: no bound, and no estimate either.
    if (google_shaped && tools) {
      response.tool_prompt_beside_input = true;
      usage.extra["toolUsePromptTokenCount"] = Count{1 + draw(100), Evidence::Reported};
      CHECK(reasons_of(pricing::realtime_response_bound(response, catalogue)) == "Unmodeled [toolUsePromptTokenCount]; ");
      CHECK(!pricing::estimate(catalogue, response.family, response.origin, served(model), usage).total);
      ++checked;
      continue;
    }
    const auto turn_bound = pricing::realtime_response_bound(response, catalogue);
    const auto turn_cost = pricing::estimate(catalogue, response.family, response.origin, served(model), usage);
    // An entry without a cached audio rate prices no turn with cached audio, not even at the cached text rate.
    if (model == "reasoning-audio-model" && cached_audio) {
      if (turn_cost.total || turn_cost.unpriced != std::vector<std::string>({"cache_read_audio"}))
        throw std::runtime_error("generated turn " + std::to_string(i) + " priced its cached audio without a rate for it");
      ++checked;
      continue;
    }
    if (!turn_cost.total) throw std::runtime_error("generated turn " + std::to_string(i) + " has no estimate: " + (turn_cost.unpriced.empty() ? "" : turn_cost.unpriced[0]));
    if (!turn_bound.total || turn_cost.total->nano_usd > turn_bound.total->nano_usd)
      throw std::runtime_error("generated turn " + std::to_string(i) + " of " + model + ": estimate " + std::to_string(turn_cost.total->nano_usd) + " above bound " +
                               (turn_bound.total ? std::to_string(turn_bound.total->nano_usd) : reasons_of(turn_bound)));
    // Through the session's setup, an OpenAI-shaped turn gets the same bound.
    if (!google_shaped) {
      // A tool call ends an OpenAI response within its cap, so tools change nothing.
      auto setup = capped(model, std::to_string(cap), speaks ? std::vector<realtime::Modality>{realtime::Modality::Audio} : std::vector<realtime::Modality>{realtime::Modality::Text});
      if (tools) setup.tools.push_back(weather(R"({"type":"object"})"));
      const auto through = realtime::response_bound(openai, setup, stated(text, audio, image), catalogue);
      CHECK(through.total && through.total->nano_usd == turn_bound.total->nano_usd);
    }
    ++checked;
  }
  CHECK(checked == 400);
}

// Three turns of one OpenAI realtime session (gpt-realtime-2.1-mini, 2026-11-20), their usage as reported: 70 s of
// speech is cached after the first turn, so the later turns' cached audio (704) exceeds their text tokens, the shape of
// #219. Each turn's text, audio and image tokens sum to its input total, and the cache reads are its cached audio and
// text. Priced here at fixture rates.
void live_cached_audio_turns() {
  auto loaded = descriptor::load_catalogue(R"({"version":1,"models":[{"id":"cached-audio-fixture","pricing":{"input":"0.0000006",
      "cache_read":"0.00000006","input_audio":"0.00001","cache_read_audio":"0.0000003","output":"0.0000024"}}]})");
  CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(loaded));
  const auto& catalogue = *std::get<descriptor::CatalogueSnapshot>(loaded);
  const auto turn = [](std::string_view usage) {
    auto codec = realtime::make_codec(descriptor::presets::openai_chat());
    const auto events = std::get<std::vector<realtime::Event>>(
        codec->decode(false, std::string(R"({"type":"response.done","response":{"id":"r","status":"completed","usage":)") + std::string(usage) + "}}"));
    return all<realtime::TurnCommitted>(events).at(0)->turn.usage;
  };
  const std::string_view reported[]{
      R"({"total_tokens":796,"input_tokens":726,"output_tokens":70,"input_token_details":{"text_tokens":21,"audio_tokens":705,"image_tokens":0,"cached_tokens":0,
          "cached_tokens_details":{"text_tokens":0,"audio_tokens":0,"image_tokens":0}},"output_token_details":{"text_tokens":70,"audio_tokens":0}})",
      R"({"total_tokens":797,"input_tokens":768,"output_tokens":29,"input_token_details":{"text_tokens":63,"audio_tokens":705,"image_tokens":0,"cached_tokens":704,
          "cached_tokens_details":{"text_tokens":0,"audio_tokens":704,"image_tokens":0}},"output_token_details":{"text_tokens":29,"audio_tokens":0}})",
      R"({"total_tokens":809,"input_tokens":790,"output_tokens":19,"input_token_details":{"text_tokens":85,"audio_tokens":705,"image_tokens":0,"cached_tokens":768,
          "cached_tokens_details":{"text_tokens":64,"audio_tokens":704,"image_tokens":0}},"output_token_details":{"text_tokens":19,"audio_tokens":0}})"};
  // Turn 0: 21 text at 6e-7, 705 audio at 1e-5, 70 out at 2.4e-6. Turn 1: 63 text, 1 audio, 704 cached audio at 3e-7,
  // 29 out. Turn 2: 21 text, 1 audio, 64 cached text at 6e-8, 704 cached audio, 19 out.
  const std::uint64_t expected[]{7'230'600u, 328'600u, 283'240u};
  const ServedModel model{"cached-audio-fixture", "cached-audio-fixture", ServedRelation::Exact};
  for (std::size_t i = 0; i < std::size(reported); ++i) {
    const auto usage = turn(reported[i]);
    CHECK(usage.quality == UsageQuality::Consistent && usage.conflicts.empty());
    const auto estimate = pricing::estimate(catalogue, "openai.chat", "", model, usage);
    if (!estimate.total || estimate.total->nano_usd != expected[i] || !estimate.unpriced.empty())
      throw std::runtime_error("live turn " + std::to_string(i) + " estimate " + (estimate.total ? std::to_string(estimate.total->nano_usd) : std::string("none")) +
                               (estimate.unpriced.empty() ? "" : " unpriced " + estimate.unpriced[0]));
  }
  // Modality counters that do not sum to the input total contradict it: the usage says so, and the input has no price.
  const auto off = turn(R"({"total_tokens":797,"input_tokens":768,"output_tokens":29,"input_token_details":{"text_tokens":62,"audio_tokens":705,"image_tokens":0,
      "cached_tokens":704,"cached_tokens_details":{"text_tokens":0,"audio_tokens":704,"image_tokens":0}},"output_token_details":{"text_tokens":29,"audio_tokens":0}})");
  CHECK(off.quality == UsageQuality::Inconsistent && off.conflicts.size() == 1 && off.conflicts[0].counter == "input_tokens");
  const auto contradicted = pricing::estimate(catalogue, "openai.chat", "", model, off);
  CHECK(!contradicted.total && contradicted.unpriced == std::vector<std::string>({"input"}) && contradicted.lower_bound);
}

void live_duplex_interactions() {
  const auto d = descriptor::presets::google_interactions();
  const auto policy = descriptor::builtin_policy();
  const auto* fact = policy->endpoint("live_interactions", "https://generativelanguage.googleapis.com");
  CHECK(fact && fact->paths.size() == 3 && fact->auth == "x-goog-api-key");

  // 1-step connection with API key & optional api-revision.
  realtime::Setup s;
  s.model = "gemini-live-duplex-1";
  s.instructions = "Be concise.";
  s.voice = "Puck";
  s.turn_detection = false;
  s.input_mode = "immediate";
  s.api_revision = "v1alpha";
  s.standby_idle_timeout_seconds = 30;
  s.thinking_level = "low";
  s.thinking_summaries = true;
  s.max_output_tokens = 256;
  s.tools = {realtime::Tool{"lookup", "Find item", document(R"({"type":"object"})")}};

  const auto conn = realtime::connect(d, s, "AIza-test-key");
  CHECK(std::holds_alternative<realtime::Connection>(conn));
  const auto& c = std::get<realtime::Connection>(conn);
  CHECK(c.url == "wss://generativelanguage.googleapis.com/v1beta/interactions/live");
  bool has_key = false, has_rev = false, has_auth = false;
  for (const auto& [k, v] : c.headers) {
    if (k == "x-goog-api-key" && v == "AIza-test-key") has_key = true;
    if (k == "api-revision" && v == "v1alpha") has_rev = true;
    if (k == "Authorization" || k == "authorization") has_auth = true;
  }
  CHECK(has_key && has_rev && !has_auth);

  // 2-step connection with ephemeral auth_tokens/... in x-goog-api-key and empty model.
  realtime::Setup s2;
  s2.interaction_id = "int_duplex_123=";
  s2.connect_background = true;
  const auto conn2 = realtime::connect(d, s2, "auth_tokens/ephemeral_hex_42");
  CHECK(std::holds_alternative<realtime::Connection>(conn2));
  const auto& c2 = std::get<realtime::Connection>(conn2);
  bool has_ephem = false;
  for (const auto& [k, v] : c2.headers) {
    if (k == "x-goog-api-key" && v == "auth_tokens/ephemeral_hex_42") has_ephem = true;
    if (k == "Authorization" || k == "authorization") CHECK(false);
  }
  CHECK(has_ephem);

  // Refusals: empty output (no transcription mode on live_interactions), bad interaction_id, bad input_mode, resume.
  {
    auto bad_out = s; bad_out.output.clear();
    CHECK(std::get<Error>(realtime::connect(d, bad_out, "k")).reason == "request.realtime.transcription_setup_invalid");
    auto bad_id = s2; bad_id.interaction_id = "../escape";
    CHECK(std::get<Error>(realtime::connect(d, bad_id, "k")).reason == "request.realtime.interaction_id_invalid");
    auto bad_mode = s; bad_mode.input_mode = "queued";
    CHECK(std::get<Error>(realtime::connect(d, bad_mode, "k")).reason == "request.realtime.input_mode_invalid");
    auto bad_rev = s; bad_rev.api_revision = "bad rev with space";
    CHECK(std::get<Error>(realtime::connect(d, bad_rev, "k")).reason == "request.realtime.api_revision_invalid");
    auto bad_res = s; bad_res.resume = "handle";
    CHECK(std::get<Error>(realtime::connect(d, bad_res, "k")).reason == "request.realtime.resume_unsupported");
  }

  // response_bound refuses turnless live_interactions.
  const auto bound = realtime::response_bound(d, s, {}, *descriptor::builtin_catalogue());
  CHECK(!bound.total && bound.unbounded.size() == 1 && bound.unbounded[0].by == pricing::UnboundedBy::Unmodeled &&
        bound.unbounded[0].subject == "live_interactions");

  // Open frames: 1-step interaction.create (`speech_config` is a list of objects, `vad_mode` is "manual").
  auto codec = realtime::make_codec(d);
  CHECK(codec);
  const auto open1 = frames_of(codec->open(s));
  CHECK(open1.size() == 1);
  const auto j1_doc = document(open1[0]);
  const auto j1 = j1_doc->root();
  CHECK(j1.get("event_type").as_string() == "interaction.create");
  CHECK(j1.get("model").as_string() == "gemini-live-duplex-1");
  CHECK(!j1.get("store").as_bool());
  CHECK(j1.get("input_mode").as_string() == "immediate");
  const auto gc = j1.get("generation_config");
  CHECK(gc.get("speech_config").is_array() && gc.get("speech_config").at(0).get("voice").as_string() == "Puck");
  CHECK(gc.get("audio_config").get("vad_mode").as_string() == "manual");
  CHECK(gc.get("audio_config").get("standby_config").get("idle_timeout_seconds").as_uint() == 30u);
  CHECK(gc.get("thinking_level").as_string() == "low");
  CHECK(gc.get("thinking_summaries").as_string() == "auto");
  CHECK(gc.get("max_output_tokens").as_uint() == 256u);

  // Open frames: 2-step interaction.connect.
  auto codec2 = realtime::make_codec(d);
  const auto open2 = frames_of(codec2->open(s2));
  CHECK(open2.size() == 1);
  const auto j2_doc = document(open2[0]);
  const auto j2 = j2_doc->root();
  CHECK(j2.get("event_type").as_string() == "interaction.connect" && j2.get("id").as_string() == "int_duplex_123=" &&
        j2.get("background").as_bool());

  // Outbound encoding across all Live Interactions client events & encode_batch.
  const std::string audio_frame = frames_of(codec->encode(realtime::Audio{std::string(4, '\x01')})).at(0);
  const auto aj_doc = document(audio_frame);
  const auto aj = aj_doc->root();
  CHECK(aj.get("event_type").as_string() == "input.audio.append" && aj.get("data").is_string() && !aj.get("mime_type").valid());
  CHECK(document(frames_of(codec->encode(realtime::EndAudio{})).at(0))->root().get("event_type").as_string() == "input.audio.stop");
  CHECK(document(frames_of(codec->encode(realtime::ActivityStart{})).at(0))->root().get("event_type").as_string() == "input.audio.activity_start");
  CHECK(document(frames_of(codec->encode(realtime::ActivityEnd{})).at(0))->root().get("event_type").as_string() == "input.audio.activity_end");

  const std::string tiny_jpeg_b64 = base64_encode(std::string("\xff\xd8\xff\xd9", 4));
  const auto vj_doc = document(frames_of(codec->encode(realtime::video(tiny_jpeg_b64, "screen", "image/jpeg"))).at(0));
  const auto vj = vj_doc->root();
  CHECK(vj.get("event_type").as_string() == "input.video.append" && vj.get("stream_id").as_string() == "screen" &&
        vj.get("mime_type").as_string() == "image/jpeg" && vj.get("data").as_string() == tiny_jpeg_b64);
  CHECK(std::get<Error>(codec->encode(realtime::VideoFrame{"not-base64!", "image/jpeg", "camera"})).reason ==
        "request.realtime.video_frame_invalid");
  CHECK(std::get<Error>(codec->encode(realtime::VideoFrame{tiny_jpeg_b64, "video/mp4", "camera"})).reason ==
        "request.realtime.video_frame_invalid");

  CHECK(document(frames_of(codec->encode(realtime::Text{"hi"})).at(0))->root().get("event_type").as_string() == "input");
  const auto fr_doc = document(frames_of(codec->encode(realtime::ToolResult{"call_1", "lookup", document(R"({"ok":true})"), true})).at(0));
  const auto fr = fr_doc->root();
  CHECK(fr.get("event_type").as_string() == "function_result" && fr.get("is_error").as_bool());
  CHECK(document(frames_of(codec->encode(realtime::UpdateConfig{"New inst", {}})).at(0))->root().get("event_type").as_string() ==
        "interaction.update");
  CHECK(std::get<Error>(codec->encode(realtime::UpdateConfig{})).reason == "request.realtime.update_config_empty");
  CHECK(document(frames_of(codec->encode(realtime::Complete{})).at(0))->root().get("event_type").as_string() == "interaction.complete");
  CHECK(document(frames_of(codec->encode(realtime::Cancel{})).at(0))->root().get("event_type").as_string() == "interaction.cancel");
  CHECK(document(frames_of(codec->encode(realtime::Disconnect{})).at(0))->root().get("event_type").as_string() == "interaction.disconnect");
  CHECK(frames_of(codec->encode(realtime::Respond{})).empty());

  const auto batched = frames_of(codec->encode_batch({realtime::ActivityStart{}, realtime::Text{"hello"}, realtime::ActivityEnd{}}));
  CHECK(batched.size() == 1 && document(batched[0])->root().get("events").is_array() && document(batched[0])->root().get("events").size() == 3);

  // Legacy codecs refuse VideoFrame & live_interactions-only commands.
  auto legacy_g = realtime::make_codec(descriptor::presets::google_generate());
  auto legacy_o = realtime::make_codec(descriptor::presets::openai_chat());
  CHECK(std::get<Error>(legacy_g->encode(realtime::video(tiny_jpeg_b64))).reason == "request.realtime.video_unsupported");
  CHECK(std::get<Error>(legacy_o->encode(realtime::video(tiny_jpeg_b64))).reason == "request.realtime.video_unsupported");
  CHECK(std::get<Error>(legacy_g->encode(realtime::Disconnect{})).reason == "request.realtime.command_unsupported");
  CHECK(std::get<Error>(legacy_o->encode(realtime::Disconnect{})).reason == "request.realtime.command_unsupported");

  // Decode single + batched server frames covering all 20 server event types.
  const std::string srv_audio_b64 = base64_encode(std::string(32, '\x05'));
  const std::string batch_payload =
      std::string(R"({"events":[)") +
      R"({"event_type":"interaction.created","interaction_id":"int_live_9"},)" +
      R"({"event_type":"interaction.connected","interaction_id":"int_live_9"},)" +
      R"({"event_type":"media.active","reason":"speech_detected"},)" +
      R"({"event_type":"output.transcript.start","transcript_id":"t_user","source":"user","stream_id":"mic"},)" +
      R"({"event_type":"output.transcript.delta","transcript_id":"t_user","text":"hel","transcription_type":"interim"},)" +
      R"({"event_type":"output.transcript.delta","transcript_id":"t_user","text":"","transcription_type":"interim"},)" +
      R"({"event_type":"output.transcript.stop","transcript_id":"t_user"},)" +
      R"({"event_type":"output.audio.start","stream_id":"spk","mime_type":"audio/pcm;rate=24000"},)" +
      R"({"event_type":"output.audio.append","stream_id":"spk","data":")" + srv_audio_b64 + R"("},)" +
      R"({"event_type":"output.audio.stop","stream_id":"spk"},)" +
      R"({"event_type":"output.interrupted"},)" +
      R"({"event_type":"function_call","call_id":"fc_1","name":"lookup","arguments":{"q":"a"}},)" +
      R"({"event_type":"media.standby","reason":"idle_timeout"},)" +
      R"({"event_type":"step.start","index":0,"step":{"type":"model_output"}},)" +
      R"({"event_type":"step.delta","index":0,"delta":{"type":"text","text":"step-txt"}},)" +
      R"({"event_type":"step.stop","index":0},)" +
      R"({"event_type":"error","error":{"code":"RESOURCE_EXHAUSTED","message":"quota"}},)" +
      R"({"event_type":"interaction.requires_reconnection","interaction_id":"int_live_9","continuation_token":"cont_1","time_left":"12s"},)" +
      R"({"event_type":"interaction.status_update","interaction_id":"int_live_9","status":"in_progress","continuation_token":"cont_2","event_id":"ev_1","usage":{"total_input_tokens":10,"total_output_tokens":5,"total_audio_seconds":3,"total_audio_video_seconds":1,"total_standby_seconds":2}},)" +
      R"({"event_type":"interaction.future_vendor_event","foo":1}]})";
  const auto evs = std::get<std::vector<realtime::Event>>(codec->decode(false, batch_payload));
  CHECK(all<realtime::Ready>(evs).size() == 2 && all<realtime::Ready>(evs)[0]->session_id == "int_live_9");
  CHECK(all<realtime::MediaState>(evs).size() == 2 && !all<realtime::MediaState>(evs)[0]->standby && all<realtime::MediaState>(evs)[1]->standby);
  const auto trs = all<realtime::Transcript>(evs);
  CHECK(trs.size() == 3 && trs[0]->input && trs[0]->partial && trs[0]->text == "hel" && trs[0]->stream_id == "mic");
  CHECK(trs[1]->retract && trs[1]->text.empty() && trs[2]->done);
  const auto aud = all<realtime::AudioDelta>(evs);
  CHECK(aud.size() == 1 && aud[0]->pcm.size() == 32 && aud[0]->stream_id == "spk" && aud[0]->mime == "audio/pcm;rate=24000");
  CHECK(all<realtime::TurnAborted>(evs).size() == 1);
  CHECK(all<realtime::ToolCallEvent>(evs).size() == 1 && all<realtime::ToolCallEvent>(evs)[0]->id == "fc_1");
  CHECK(all<realtime::TextDelta>(evs).size() == 1 && all<realtime::TextDelta>(evs)[0]->text == "step-txt");
  CHECK(all<realtime::ProviderError>(evs).size() == 1 && all<realtime::ProviderError>(evs)[0]->error.vendor_code == "RESOURCE_EXHAUSTED");
  const auto drn = all<realtime::DrainNotice>(evs);
  CHECK(drn.size() == 1 && drn[0]->reconnect_required && drn[0]->continuation_token == "cont_1" &&
        drn[0]->time_left == std::chrono::milliseconds{12000});
  const auto st = all<realtime::StatusUpdate>(evs);
  CHECK(st.size() == 1 && !st[0]->terminal && st[0]->usage && st[0]->usage->extra.at("total_audio_seconds").value == 3 &&
        st[0]->usage->extra.at("total_audio_video_seconds").value == 1 && st[0]->usage->extra.at("total_standby_seconds").value == 2);
  CHECK(all<realtime::Unmodelled>(evs).size() == 1);

  // Terminal events: interaction.completed + both interaction.canceled and interaction.cancelled spellings.
  for (const char* term : {R"({"event_type":"interaction.completed","status":"completed","usage":{"total_audio_seconds":8}})",
                           R"({"event_type":"interaction.cancelled","usage":{"total_audio_seconds":4}})",
                           R"({"event_type":"interaction.canceled","usage":{"total_audio_seconds":2}})"}) {
    const auto tevs = std::get<std::vector<realtime::Event>>(codec->decode(false, term));
    const auto tst = all<realtime::StatusUpdate>(tevs);
    CHECK(tst.size() == 1 && tst[0]->terminal && tst[0]->usage.has_value());
  }

  // Invalid UTF-8 & uninitialized Document checks reject cleanly instead of emitting broken JSON.
  realtime::Setup bad_utf8;
  bad_utf8.model = "gemini-live-duplex-1";
  bad_utf8.instructions = "bad\xffutf8";
  CHECK(std::get<Error>(codec->open(bad_utf8)).reason == "request.realtime.setup_bounds");
  CHECK(std::get<Error>(codec->encode(realtime::Text{"bad\xffutf8"})).reason == "request.realtime.setup_bounds");
  CHECK(std::get<Error>(codec->encode(realtime::UpdateConfig{"bad\xffutf8", {}})).reason == "request.realtime.setup_bounds");
  CHECK(std::get<Error>(codec->encode(realtime::ToolResult{"call_1", "fn", std::make_shared<const json::Document>()})).reason ==
        "request.realtime.tool_result_invalid");

  // interactions_usage flags fractional duration counters, cache_read > input_total, duplicate modalities, and thought-only output_total.
  const auto inc_evs = std::get<std::vector<realtime::Event>>(codec->decode(
      false, R"({"event_type":"interaction.status_update","status":"in_progress","usage":{"total_input_tokens":5,"total_cached_tokens":9,"total_audio_seconds":12.5}})"));
  const auto inc_st = all<realtime::StatusUpdate>(inc_evs);
  CHECK(inc_st.size() == 1 && inc_st[0]->usage && inc_st[0]->usage->quality == UsageQuality::Inconsistent &&
        inc_st[0]->usage->conflicts.size() >= 2);
  const auto tho_evs = std::get<std::vector<realtime::Event>>(codec->decode(
      false, R"({"event_type":"interaction.status_update","status":"in_progress","usage":{"total_input_tokens":4,"total_cached_tokens":1,"total_thought_tokens":7,"input_tokens_by_modality":[{"modality":"text","tokens":4},{"modality":"text","tokens":2}]}})"));
  const auto tho_st = all<realtime::StatusUpdate>(tho_evs);
  CHECK(tho_st.size() == 1 && tho_st[0]->usage && tho_st[0]->usage->output_total &&
        tho_st[0]->usage->output_total->value == 7 && tho_st[0]->usage->input_uncached &&
        tho_st[0]->usage->input_uncached->value == 3 && tho_st[0]->usage->quality == UsageQuality::Inconsistent);
}

void openai_live_codec() {
  const auto d = descriptor::presets::openai_chat();
  const auto policy = d.policy();
  const auto* fact = policy->endpoint("live_sessions", "https://api.openai.com");
  CHECK(fact && fact->shape == "openai" && fact->audio_input.size() == 4 && fact->audio_output.size() == 4);

  // 1. Primary WS connect (no query parameters!) and session.start with audio/pcmu requiring rate: 8000.
  realtime::Setup primary;
  primary.endpoint = realtime::Endpoint::OpenAILive;
  primary.live_role = realtime::LiveRole::Primary;
  primary.model = "gpt-live-1.2";
  primary.input_audio = "audio/pcmu";
  primary.instructions = "Be natural.";
  primary.voice_id = "custom_v1";
  primary.speech_eagerness = "low";
  primary.safety_identifier = "u-1";
  primary.store = true;
  primary.start_event_id = "ev_start";
  primary.delegation = document(R"({"type":"client","acknowledgement_delay_ms":100})");
  primary.triggers = document(R"([{"type":"decisions","event_type":"session.input_transcript.delta","decisions":{"questions":[]}}])");
  primary.initial_input = document(R"([{"role":"user","content":[{"type":"input_text","text":"prev"}]}])");
  primary.client_config = document(R"({"data_channel":{"allowed_client_events":"all"}})");
  const auto conn = std::get<realtime::Connection>(realtime::connect(d, primary, "sk-test"));
  CHECK(conn.url == "wss://api.openai.com/v1/live/sessions" && conn.headers.size() == 1 &&
        conn.headers[0].first == "Authorization" && conn.headers[0].second == "Bearer sk-test");

  auto pcodec = realtime::make_codec(d, realtime::Endpoint::OpenAILive, realtime::LiveRole::Primary);
  CHECK(pcodec);
  const auto popen = frames_of(pcodec->open(primary));
  CHECK(popen.size() == 1 && pcodec->input_rate() == 8000u && pcodec->input_bytes_per_second() == 8000u);
  {
    const auto doc = document(popen[0]);
    const auto root = doc->root();
    const auto sess = root.get("session");
    CHECK(root.get("type").as_string() == "session.start" && root.get("event_id").as_string() == "ev_start");
    CHECK(sess.get("model").as_string() == "gpt-live-1.2" && sess.get("store").as_bool() &&
          sess.get("speech_eagerness").as_string() == "low" &&
          sess.get("audio").get("format").get("type").as_string() == "audio/pcmu" &&
          sess.get("audio").get("format").get("rate").as_uint() == 8000u &&
          sess.get("audio").get("output").get("voice").get("id").as_string() == "custom_v1" &&
          sess.get("delegation").get("type").as_string() == "client");
  }

  // Response bound refuses turnless OpenAI Live sessions.
  const auto cat = std::get<descriptor::CatalogueSnapshot>(descriptor::load_catalogue(R"({"version":1,"models":[]})"));
  const auto bound = realtime::response_bound(d, primary, {}, *cat);
  CHECK(!bound.total && bound.unbounded.size() == 1 && bound.unbounded[0].by == pricing::UnboundedBy::Unmodeled &&
        bound.unbounded[0].subject == "live_sessions");

  // 2. Sideband WS connect (?graceful_close=true) sends NO session.start frame.
  realtime::Setup sideband;
  sideband.endpoint = realtime::Endpoint::OpenAILive;
  sideband.live_role = realtime::LiveRole::Sideband;
  sideband.session_id = "ls_123";
  sideband.graceful_close = true;
  const auto sconn = std::get<realtime::Connection>(realtime::connect(d, sideband, "sk-test"));
  CHECK(sconn.url == "wss://api.openai.com/v1/live/sessions/ls_123/attach?graceful_close=true");
  auto scodec = realtime::make_codec(d, realtime::Endpoint::OpenAILive, realtime::LiveRole::Sideband);
  CHECK(frames_of(scodec->open(sideband)).empty());

  // 3. Fork WS connect (no model, no query params) emits ForkSessionConfig.
  realtime::Setup fork;
  fork.endpoint = realtime::Endpoint::OpenAILive;
  fork.live_role = realtime::LiveRole::Fork;
  fork.session_id = "ls_123";
  fork.store = false;
  fork.delegation = document(R"({"type":"responses"})");
  fork.input_audio = "audio/pcm;rate=16000";
  const auto fconn = std::get<realtime::Connection>(realtime::connect(d, fork, "sk-test"));
  CHECK(fconn.url == "wss://api.openai.com/v1/live/sessions/ls_123/fork");
  auto fcodec = realtime::make_codec(d, realtime::Endpoint::OpenAILive, realtime::LiveRole::Fork);
  const auto fopen = frames_of(fcodec->open(fork));
  CHECK(fopen.size() == 1 && fcodec->input_rate() == 16000u);
  CHECK(!document(fopen[0])->root().get("session").get("model").valid() &&
        document(fopen[0])->root().get("session").get("audio").get("format").get("rate").as_uint() == 16000u);

  // Refusals: empty output, resume, turn_detection=false, tools, mismatched audio, bad voice, bad Fork delegation, bad role.
  auto bad = primary; bad.output.clear();
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.transcription_setup_invalid");
  bad = primary; bad.resume = "h";
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.resume_unsupported");
  bad = primary; bad.turn_detection = false;
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.turn_detection_unsupported");
  bad = primary; bad.tools = {realtime::Tool{"t", "d", document(R"({"type":"object"})")}};
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.live_setup_invalid");
  bad = primary; bad.output_audio = "audio/pcm;rate=24000";
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.audio_format_invalid");
  bad = primary; bad.voice = "marin";
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.voice_invalid");
  bad = fork; bad.delegation = document(R"({"type":"client"})");
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.delegation_invalid");
  bad = sideband; bad.model = "gpt-live-1.2";
  CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.live_setup_invalid");

  // 4. Encode all 16 client commands + role restrictions + validation.
  CHECK(document(frames_of(pcodec->encode(realtime::Audio{std::string(4, '\x02')})).at(0))->root().get("type").as_string() ==
        "session.input_audio.append");
  CHECK(std::get<Error>(scodec->encode(realtime::Audio{std::string(4, '\x02')})).reason ==
        "request.realtime.role_command_unsupported");
  CHECK(document(frames_of(pcodec->encode(realtime::InputAudioMute{true, "m1"})).at(0))->root().get("type").as_string() ==
        "session.input_audio.mute");
  CHECK(document(frames_of(pcodec->encode(realtime::InputAudioMute{false, "m2"})).at(0))->root().get("type").as_string() ==
        "session.input_audio.unmute");
  CHECK(document(frames_of(pcodec->encode(realtime::PlayAudioFixture{std::string(4, '\x00'), "fx1"})).at(0))->root().get("type").as_string() ==
        "session.output_audio.fixture.play");
  CHECK(std::get<Error>(pcodec->encode(realtime::PlayAudioFixture{std::string(3, '\x00')})).reason ==
        "request.realtime.fixture_audio_invalid");
  CHECK(std::get<Error>(pcodec->encode(realtime::PlayAudioFixture{std::string(1440002, '\x00')})).reason ==
        "request.realtime.fixture_audio_invalid");

  // delegation_id is explicitly emitted as null when unset.
  for (const auto& [kind, expected] : {std::pair{realtime::ContextKind::Commentary, "session.commentary.append"},
                                       std::pair{realtime::ContextKind::Thinking, "session.thinking.append"},
                                       std::pair{realtime::ContextKind::Instructions, "session.instructions.append"}}) {
    const auto f = frames_of(pcodec->encode(realtime::AppendContext{kind, "ctx", std::nullopt, "c1"})).at(0);
    const auto doc = document(f);
    CHECK(doc->root().get("type").as_string() == expected && doc->root().get("delegation_id").is_null() &&
          doc->root().get("content").as_string() == "ctx");
  }
  const auto up = frames_of(pcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"client"})"), document(R"([])"), "u1"})).at(0);
  CHECK(document(up)->root().get("type").as_string() == "session.update" &&
        document(up)->root().get("session").get("delegation").get("type").as_string() == "client");
  CHECK(document(frames_of(pcodec->encode(realtime::CreateDecision{"d_once"})).at(0))->root().get("type").as_string() == "decision.create");
  CHECK(std::get<Error>(pcodec->encode(realtime::CreateDecision{"d_once"})).reason == "request.realtime.decision_event_id_duplicate");
  CHECK(document(frames_of(pcodec->encode(realtime::CreateDecisionItem{document(R"({"role":"user"})"), "di1"})).at(0))->root().get("type").as_string() ==
        "decision.item.create");
  CHECK(document(frames_of(pcodec->encode(realtime::DeleteDecisionItem{"item_1", "dd1"})).at(0))->root().get("type").as_string() ==
        "decision.item.delete");
  CHECK(document(frames_of(pcodec->encode(realtime::CreateResponseItem{document(R"({"type":"message"})"), "ri1"})).at(0))->root().get("type").as_string() ==
        "response.item.create");
  const auto tr_sug = frames_of(pcodec->encode(realtime::ToolResult{"call_1", "fn", document(R"({"ok":true})")})).at(0);
  CHECK(document(tr_sug)->root().get("type").as_string() == "response.item.create" &&
        document(tr_sug)->root().get("item").get("type").as_string() == "function_call_output" &&
        document(tr_sug)->root().get("item").get("call_id").as_string() == "call_1");
  CHECK(document(frames_of(pcodec->encode(realtime::Respond{"r1"})).at(0))->root().get("type").as_string() == "response.create");
  CHECK(document(frames_of(pcodec->encode(realtime::Complete{"cl1"})).at(0))->root().get("type").as_string() == "session.close");
  CHECK(document(frames_of(scodec->encode(realtime::SendDtmf{"#", "dt1"})).at(0))->root().get("type").as_string() == "transport.dtmf.send");
  CHECK(std::get<Error>(pcodec->encode(realtime::SendDtmf{"5"})).reason == "request.realtime.role_command_unsupported");
  CHECK(std::get<Error>(scodec->encode(realtime::SendDtmf{"Z"})).reason == "request.realtime.dtmf_invalid");
  CHECK(std::get<Error>(pcodec->encode(realtime::VideoFrame{base64_encode(std::string("\xff\xd8\xff\xd9", 4))})).reason ==
        "request.realtime.video_unsupported");
  CHECK(std::get<Error>(pcodec->encode(realtime::EndAudio{})).reason == "request.realtime.command_unsupported");

  // Legacy codecs refuse new GPT-Live commands, and GoogleLiveInteractionsCodec refuses delegation/triggers updates.
  auto legacy_g = realtime::make_codec(descriptor::presets::google_generate());
  auto legacy_o = realtime::make_codec(descriptor::presets::openai_chat());
  auto gli = realtime::make_codec(descriptor::presets::google_interactions());
  CHECK(std::get<Error>(legacy_g->encode(realtime::InputAudioMute{})).reason == "request.realtime.command_unsupported");
  CHECK(std::get<Error>(legacy_o->encode(realtime::SendDtmf{"1"})).reason == "request.realtime.command_unsupported");
  CHECK(std::get<Error>(gli->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"client"})")})).reason ==
        "request.realtime.command_unsupported");

  // 5. Decode all 30 server events across Primary & Sideband.
  const std::string pcm_b64 = base64_encode(std::string(16, '\x03'));
  const std::string server_events[]{
      R"({"type":"session.started","event_id":"e1","session":{"id":"ls_9","model":"gpt-live-1.2","expires_at":1800000000,"status":"active"}})",
      R"({"type":"session.updated","event_id":"e2","session":{"id":"ls_9","status":"active"}})",
      R"({"type":"session.paused","event_id":"e3"})",
      R"({"type":"session.resumed","event_id":"e4"})",
      R"({"type":"session.input_audio.muted","event_id":"e5"})",
      R"({"type":"session.input_audio.unmuted","event_id":"e6"})",
      R"({"type":"session.output_audio.fixture.playing","event_id":"e7"})",
      R"({"type":"session.output_audio.fixture.played","event_id":"e8"})",
      R"({"type":"session.instructions.appended","event_id":"e9","start_ms":1,"end_ms":1})",
      R"({"type":"session.thinking.appended","event_id":"e10","start_ms":2,"end_ms":2})",
      R"({"type":"session.commentary.appended","event_id":"e11","start_ms":3,"end_ms":3})",
      std::string(R"({"type":"session.input_audio.append","audio":")") + pcm_b64 + "\"}",
      std::string(R"({"type":"session.output_audio.delta","delta":")") + pcm_b64 + R"(","start_ms":10,"end_ms":30})",
      R"({"type":"session.input_transcript.delta","event_id":"e12","delta":"hi","start_ms":0,"end_ms":20})",
      R"({"type":"session.output_transcript.delta","event_id":"e13","delta":"hey","start_ms":20,"end_ms":40})",
      R"({"type":"session.delegation.created","event_id":"e14","offset_ms":50,"delegation":{"id":"del_1","type":"delegation","target":"responses","response_id":"resp_1"}})",
      R"({"type":"response.event","event_id":"e15","delegation_id":"del_1","event":{"type":"response.completed"}})",
      R"({"type":"decision.event","event_id":"e16","delegation_id":null,"trigger_id":"trg_1","source_event_id":"e12","source_event_type":"session.input_transcript.delta","event":{"type":"decision.completed"}})",
      R"({"type":"decision.item.created","event_id":"e17","item":{"id":"di_1"}})",
      R"({"type":"decision.item.deleted","event_id":"e18","item_id":"di_1"})",
      R"({"type":"session.usage.updated","event_id":"e19","usage":{"seconds":10,"active_seconds":7,"paused_seconds":3},"context_window":{"usage_ratio":0.25}})",
      R"({"type":"session.closed","event_id":"e20","reason":"close_requested","session":{"id":"ls_9","status":"active"},"usage":{"seconds":12}})",
      R"({"type":"error","event_id":"e21","error":{"code":"bad_param","message":"oops","type":"invalid_request_error","client_event_id":"c1","param":"session.voice"}})",
      R"({"type":"info","event_id":"e22","code":"data_channel_permissions","message":"ok"})",
      R"({"type":"transport.dtmf.received","event_id":"e23","event":"1"})",
      R"({"type":"transport.dtmf.sent","event_id":"e24","client_event_id":"dt1","event":"#"})",
      R"({"type":"transport.dtmf.send","event_id":"e25","event":"*"})",
      R"({"type":"transport.ringing","event_id":"e26","session_id":"ls_9"})",
      R"({"type":"transport.answered","event_id":"e27","session_id":"ls_9"})",
      R"({"type":"transport.failed","event_id":"e28","session_id":"ls_9","error":{"code":"busy","message":"busy","type":"call_error","param":""}})",
  };
  std::size_t ready_n = 0, paused_n = 0, resumed_n = 0, in_aud = 0, out_aud = 0, in_tr = 0, out_tr = 0;
  std::size_t del_n = 0, resp_n = 0, dec_n = 0, notice_n = 0, tev_n = 0, err_n = 0, st_n = 0;
  for (const auto& payload : server_events) {
    const auto evs = std::get<std::vector<realtime::Event>>(pcodec->decode(false, payload));
    CHECK(evs.size() == 1);
    const auto& ev = evs[0];
    if (const auto* r = std::get_if<realtime::Ready>(&ev)) {
      CHECK(r->session_id == "ls_9" && r->expires_at == 1800000000u && r->session);
      ++ready_n;
    } else if (const auto* m = std::get_if<realtime::MediaState>(&ev)) {
      if (m->standby) ++paused_n; else ++resumed_n;
    } else if (const auto* a = std::get_if<realtime::AudioDelta>(&ev)) {
      if (a->input) { CHECK(a->mime == "audio/pcm;rate=24000"); ++in_aud; }
      else { CHECK(a->start_ms == 10u && a->end_ms == 30u); ++out_aud; }
    } else if (const auto* t = std::get_if<realtime::Transcript>(&ev)) {
      if (t->input) ++in_tr; else ++out_tr;
    } else if (const auto* dl = std::get_if<realtime::DelegationCreated>(&ev)) {
      CHECK(dl->id == "del_1" && dl->target == "responses" && dl->response_id == "resp_1" && dl->offset_ms == 50u);
      ++del_n;
    } else if (const auto* re = std::get_if<realtime::DelegatedResponseEvent>(&ev)) {
      CHECK(re->delegation_id == "del_1" && re->event_type == "response.completed");
      ++resp_n;
    } else if (const auto* de = std::get_if<realtime::DelegatedDecisionEvent>(&ev)) {
      CHECK(de->trigger_id == "trg_1" && de->source_event_id == "e12");
      ++dec_n;
    } else if (std::holds_alternative<realtime::LiveNotice>(ev)) {
      ++notice_n;
    } else if (std::holds_alternative<realtime::TransportEvent>(ev)) {
      ++tev_n;
    } else if (const auto* pe = std::get_if<realtime::ProviderError>(&ev)) {
      CHECK(pe->error.vendor_code == "bad_param" && pe->client_event_id == "c1" && pe->param == "session.voice");
      ++err_n;
    } else if (const auto* su = std::get_if<realtime::StatusUpdate>(&ev)) {
      if (su->terminal) {
        CHECK(su->status == "close_requested" && su->usage && su->usage->stage == UsageStage::Final &&
              su->usage->extra.at("total_audio_seconds").value == 12u && !su->usage->extra.contains("seconds"));
      } else if (su->usage) {
        CHECK(su->usage->stage == UsageStage::Partial && su->context_window_usage_ratio == 0.25 &&
              su->usage->extra.at("total_audio_seconds").value == 7u &&
              su->usage->extra.at("total_standby_seconds").value == 3u && !su->usage->extra.contains("seconds"));
      }
      ++st_n;
    }
  }
  CHECK(ready_n == 1 && paused_n == 1 && resumed_n == 1 && in_aud == 1 && out_aud == 1 && in_tr == 1 && out_tr == 1 &&
        del_n == 1 && resp_n == 1 && dec_n == 1 && notice_n == 10 && tev_n == 6 && err_n == 1 && st_n == 3);

  // Inconsistent SessionUsage (active + paused != seconds, negative seconds) sets UsageQuality::Inconsistent.
  const auto inc = std::get<std::vector<realtime::Event>>(pcodec->decode(
      false, R"({"type":"session.usage.updated","event_id":"e_bad","usage":{"seconds":10,"active_seconds":4,"paused_seconds":3}})"));
  CHECK(std::get<realtime::StatusUpdate>(inc[0]).usage->quality == UsageQuality::Inconsistent);
  const auto neg = std::get<std::vector<realtime::Event>>(pcodec->decode(
      false, R"({"type":"session.usage.updated","event_id":"e_neg","usage":{"seconds":-2}})"));
  CHECK(std::get<realtime::StatusUpdate>(neg[0]).usage->quality == UsageQuality::Inconsistent);

  // Fractional split reconciles before ceiling; partial/invalid split preserves full total_s without dropping seconds.
  const auto frac = std::get<std::vector<realtime::Event>>(pcodec->decode(
      false, R"({"type":"session.usage.updated","event_id":"e_frac","usage":{"seconds":0.8,"active_seconds":0.4,"paused_seconds":0.4}})"));
  {
    const auto& u = *std::get<realtime::StatusUpdate>(frac[0]).usage;
    CHECK(u.quality != UsageQuality::Inconsistent && u.extra.at("total_audio_seconds").value == 1u &&
          u.extra.at("total_standby_seconds").value == 1u);
  }
  const auto partial = std::get<std::vector<realtime::Event>>(pcodec->decode(
      false, R"({"type":"session.usage.updated","event_id":"e_part","usage":{"seconds":100,"paused_seconds":2}})"));
  {
    const auto& u = *std::get<realtime::StatusUpdate>(partial[0]).usage;
    CHECK(u.quality == UsageQuality::Inconsistent && u.extra.at("total_audio_seconds").value == 100u &&
          !u.extra.contains("total_standby_seconds"));
  }
  const auto bad_part = std::get<std::vector<realtime::Event>>(pcodec->decode(
      false, R"({"type":"session.usage.updated","event_id":"e_bpart","usage":{"seconds":10,"active_seconds":-2,"paused_seconds":3}})"));
  {
    const auto& u = *std::get<realtime::StatusUpdate>(bad_part[0]).usage;
    CHECK(u.quality == UsageQuality::Inconsistent && u.extra.at("total_audio_seconds").value == 10u &&
          !u.extra.contains("total_standby_seconds"));
  }

  // Invalid UTF-8 and 6x-escaped wire size overflow in AppendContext.
  CHECK(std::get<Error>(pcodec->encode(realtime::AppendContext{realtime::ContextKind::Commentary, "\xff\xfe"})).reason ==
        "request.realtime.context_content_invalid");
  {
    const std::string escaped_overflow(d.policy()->resources().request_bytes / 6u + 32u, '\x01');
    CHECK(std::get<Error>(pcodec->encode(realtime::AppendContext{realtime::ContextKind::Commentary, escaped_overflow})).reason ==
          "request.realtime.context_content_invalid");
  }
  // Invalid default-constructed ToolResult::output Document rejected.
  CHECK(std::get<Error>(pcodec->encode(realtime::ToolResult{"call_bad", "fn", std::make_shared<json::Document>()})).reason ==
        "request.realtime.tool_result_invalid");
  // UpdateConfig sparse delegation validation and Fork role enforcement.
  CHECK(std::get<Error>(pcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"responses","responses":"bad"})")})).reason ==
        "request.realtime.delegation_invalid");
  CHECK(std::get<Error>(pcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"decisions","decisions":123})")})).reason ==
        "request.realtime.delegation_invalid");
  CHECK(std::holds_alternative<std::vector<realtime::Frame>>(
      pcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"responses","acknowledgement_delay_ms":200})")})));
  CHECK(std::get<Error>(fcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"client"})")})).reason ==
        "request.realtime.delegation_invalid");
  CHECK(std::holds_alternative<std::vector<realtime::Frame>>(
      fcodec->encode(realtime::UpdateConfig{{}, {}, document(R"({"type":"responses"})")})));
}

void openai_translations() {
  const auto d = descriptor::presets::openai_chat();
  realtime::Setup setup;
  setup.endpoint = realtime::Endpoint::OpenAITranslations;
  setup.model = "gpt-realtime-translate";
  setup.target_language = "es";
  setup.voice = "marin";
  setup.noise_reduction = "near_field";
  setup.output_speed = 1.1;
  setup.input_transcription = true;
  setup.transcription_model = "gpt-live-transcribe";

  // connect() builds wss://api.openai.com/v1/realtime/translations?model=... with auth header.
  const auto conn = std::get<realtime::Connection>(realtime::connect(d, setup, "sk-test"));
  CHECK(conn.url == "wss://api.openai.com/v1/realtime/translations?model=gpt-realtime-translate");
  CHECK(conn.headers.size() == 1 && conn.headers[0].first == "Authorization" && conn.headers[0].second == "Bearer sk-test");

  // Setup validation refusals.
  { auto bad = setup; bad.instructions = "no"; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.translation_setup_invalid"); }
  { auto bad = setup; bad.tools = {weather(R"({"type":"object"})")}; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.translation_setup_invalid"); }
  { auto bad = setup; bad.resume = ""; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).kind == ErrorKind::Unsupported); }
  { auto bad = setup; bad.turn_detection = false; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).kind == ErrorKind::Unsupported); }
  { auto bad = setup; bad.target_language = "es/us"; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.target_language_invalid"); }
  { auto bad = setup; bad.noise_reduction = "max"; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.noise_reduction_invalid"); }
  { auto bad = setup; bad.output_speed = 2.0; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.output_speed_invalid"); }
  { auto bad = setup; bad.transcription_model.clear(); CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.transcription_model_required"); }
  { auto bad = setup; bad.output = {realtime::Modality::Text}; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.translation_setup_invalid"); }
  { auto bad = setup; bad.output = {realtime::Modality::Audio, realtime::Modality::Audio}; CHECK(std::get<Error>(realtime::connect(d, bad, "k")).reason == "request.realtime.translation_setup_invalid"); }
  {
    realtime::Setup non_tr;
    non_tr.model = "gpt-realtime-2.1-mini";
    non_tr.target_language = "es";
    CHECK(std::get<Error>(realtime::connect(d, non_tr, "k")).kind == ErrorKind::Unsupported);
  }
  {
    realtime::Setup live_bad;
    live_bad.endpoint = realtime::Endpoint::OpenAILive;
    live_bad.model = "gpt-live-1.2";
    live_bad.target_language = "es";
    CHECK(std::get<Error>(realtime::connect(d, live_bad, "k")).kind == ErrorKind::Unsupported);
  }

  // open() emits session.update matching OpenAI realtime translations schema.
  auto codec = realtime::make_codec(d, realtime::Endpoint::OpenAITranslations);
  CHECK(codec);
  const auto opened = frames_of(codec->open(setup));
  CHECK(opened.size() == 1);
  {
    const auto doc = document(opened[0]);
    const auto root = doc->root();
    const auto audio = root.get("session").get("audio");
    CHECK(root.get("type").as_string() == "session.update" &&
          audio.get("input").get("format").get("type").as_string() == "audio/pcm" &&
          audio.get("input").get("format").get("rate").as_uint() == 24000u &&
          audio.get("input").get("noise_reduction").get("type").as_string() == "near_field" &&
          audio.get("input").get("transcription").get("model").as_string() == "gpt-live-transcribe" &&
          audio.get("output").get("language").as_string() == "es" &&
          audio.get("output").get("voice").as_string() == "marin" &&
          audio.get("output").get("speed").as_double() == 1.1);
  }

  // Client command encoding.
  const auto aud = frames_of(codec->encode(realtime::Audio{pcm_ramp(1)}));
  CHECK(document(aud[0])->root().get("type").as_string() == "session.input_audio_buffer.append");
  const auto commit = frames_of(codec->encode(realtime::EndAudio{}));
  CHECK(document(commit[0])->root().get("type").as_string() == "session.input_audio_buffer.commit");
  const auto close = frames_of(codec->encode(realtime::Complete{"evt_close"}));
  {
    const auto doc = document(close[0]);
    CHECK(doc->root().get("type").as_string() == "session.close" && doc->root().get("event_id").as_string() == "evt_close");
  }
  // UpdateConfig: turn transcription off (-> null) and change language / noise_reduction.
  realtime::UpdateConfig upd;
  upd.event_id = "evt_upd";
  upd.target_language = "fr";
  upd.noise_reduction = "off";
  upd.input_transcription = false;
  const auto upd_frames = frames_of(codec->encode(upd));
  {
    const auto doc = document(upd_frames[0]);
    const auto audio = doc->root().get("session").get("audio");
    CHECK(doc->root().get("type").as_string() == "session.update" &&
          doc->root().get("event_id").as_string() == "evt_upd" &&
          audio.get("input").get("noise_reduction").is_null() &&
          audio.get("input").get("transcription").is_null() &&
          audio.get("output").get("language").as_string() == "fr");
  }
  CHECK(std::get<Error>(codec->encode(realtime::UpdateConfig{})).reason == "request.realtime.update_config_empty");
  CHECK(std::get<Error>(codec->encode(realtime::Text{"hi"})).kind == ErrorKind::Unsupported);
  CHECK(std::get<Error>(codec->encode(realtime::Respond{})).kind == ErrorKind::Unsupported);
  CHECK(std::get<Error>(codec->encode(realtime::Cancel{})).kind == ErrorKind::Unsupported);
  CHECK(std::get<Error>(codec->encode(realtime::VideoFrame{"AAAA"})).kind == ErrorKind::Unsupported);

  // Server event decoding.
  const std::string server_frames[] = {
      R"({"type":"session.created","session":{"id":"sess_1","model":"gpt-realtime-translate","expires_at":1756310470}})",
      R"({"type":"session.updated","event_id":"e2","session":{"id":"sess_1"}})",
      R"({"type":"session.output_audio.delta","delta":"AAAA","start_ms":10,"end_ms":20})",
      R"({"type":"session.output_transcript.delta","event_id":"e3","item_id":"i1","delta":"Hola","start_ms":10,"end_ms":20})",
      R"({"type":"session.output_transcript.done","event_id":"e4","item_id":"i1","transcript":"Hola mundo"})",
      R"({"type":"session.input_transcript.delta","event_id":"e5","item_id":"i2","delta":"Hello"})",
      R"({"type":"session.input_transcript.done","event_id":"e6","item_id":"i2","text":"Hello world"})",
      R"({"type":"session.input_audio_buffer.speech_started"})",
      R"({"type":"session.input_audio_buffer.speech_stopped"})",
      R"({"type":"session.input_audio_buffer.committed"})",
      R"({"type":"error","event_id":"e7","error":{"code":"bad_lang","type":"invalid_request_error","param":"language","client_event_id":"c1"}})",
      R"({"type":"session.closed","event_id":"e8","reason":"client_closed","session":{"id":"sess_1"},"usage":{"seconds":12}})",
      R"({"type":"future.event","x":1})",
  };
  std::size_t ready_n = 0, upd_n = 0, aud_n = 0, tr_n = 0, ss_n = 0, sp_n = 0, err_n = 0, closed_n = 0, unm_n = 0;
  for (const auto& raw : server_frames) {
    const auto decoded = codec->decode(false, raw);
    CHECK(std::holds_alternative<std::vector<realtime::Event>>(decoded));
    for (const auto& ev : std::get<std::vector<realtime::Event>>(decoded)) {
      if (const auto* r = std::get_if<realtime::Ready>(&ev)) { CHECK(r->session_id == "sess_1"); ++ready_n; }
      else if (const auto* u = std::get_if<realtime::StatusUpdate>(&ev)) {
        if (u->terminal) { CHECK(u->status == "client_closed" && u->usage && u->usage->extra.at("total_audio_seconds").value == 12u); ++closed_n; }
        else { CHECK(u->status == "updated"); ++upd_n; }
      } else if (const auto* a = std::get_if<realtime::AudioDelta>(&ev)) { CHECK(a->pcm.size() == 3 && a->start_ms == 10u); ++aud_n; }
      else if (const auto* t = std::get_if<realtime::Transcript>(&ev)) {
        if (t->event_id == "e4") CHECK(!t->input && !t->partial && t->done && t->text == "Hola mundo");
        if (t->event_id == "e6") CHECK(t->input && !t->partial && t->done && t->text == "Hello world");
        ++tr_n;
      } else if (std::holds_alternative<realtime::SpeechStarted>(ev)) ++ss_n;
      else if (std::holds_alternative<realtime::SpeechStopped>(ev)) ++sp_n;
      else if (const auto* e = std::get_if<realtime::ProviderError>(&ev)) { CHECK(e->error.vendor_code == "bad_lang" && e->param == "language"); ++err_n; }
      else if (std::holds_alternative<realtime::Unmodelled>(ev)) ++unm_n;
    }
  }
  CHECK(ready_n == 1 && upd_n == 1 && aud_n == 1 && tr_n == 4 && ss_n == 1 && sp_n == 1 && err_n == 1 && closed_n == 1 && unm_n == 1);
  CHECK(std::get<Error>(codec->decode(false, R"({"type":"session.output_audio.delta","delta":"!!!"})")).reason == "realtime.audio.not_base64");
  // Mixed token + second usage erases raw seconds keys so pricing never double-counts duration.
  {
    const auto mixed = codec->decode(false, R"({"type":"session.closed","reason":"client_closed","usage":{"input_tokens":10,"output_tokens":5,"total_tokens":15,"seconds":12,"active_seconds":8,"paused_seconds":4}})");
    const auto& su = std::get<realtime::StatusUpdate>(std::get<std::vector<realtime::Event>>(mixed)[0]);
    CHECK(su.usage && su.usage->input_total->value == 10u && su.usage->output_total->value == 5u &&
          su.usage->extra.at("total_audio_seconds").value == 8u &&
          su.usage->extra.at("total_standby_seconds").value == 4u &&
          !su.usage->extra.contains("seconds") &&
          !su.usage->extra.contains("active_seconds") &&
          !su.usage->extra.contains("paused_seconds"));
  }
  // Malformed token counter marks usage inconsistent; detail-only token objects are preserved.
  {
    const auto bad_tok = codec->decode(false, R"({"type":"session.closed","reason":"client_closed","usage":{"input_tokens":"bad","output_tokens":5}})");
    const auto& su = std::get<realtime::StatusUpdate>(std::get<std::vector<realtime::Event>>(bad_tok)[0]);
    CHECK(su.usage && su.usage->quality == UsageQuality::Inconsistent);
    const auto det_only = codec->decode(false, R"({"type":"session.closed","reason":"client_closed","usage":{"input_token_details":{"audio_tokens":10}}})");
    const auto& su2 = std::get<realtime::StatusUpdate>(std::get<std::vector<realtime::Event>>(det_only)[0]);
    CHECK(su2.usage && su2.usage->extra.at("input_token_details.audio_tokens").value == 10u);
  }
  // Redact secret-bearing keys from session.created / session.updated WS events.
  {
    const auto evs = std::get<std::vector<realtime::Event>>(codec->decode(
        false, R"({"type":"session.created","session":{"id":"sess_r","client_secret":{"value":"ek_ws"},"token":"ek_tok"}})"));
    const auto& r = std::get<realtime::Ready>(evs[0]);
    const std::string dumped = r.session ? r.session->root().dump() : std::string();
    CHECK(dumped.find("ek_ws") == std::string::npos && dumped.find("ek_tok") == std::string::npos);
  }
  // Foreign UpdateConfig fields return Unsupported.
  {
    realtime::UpdateConfig bad_upd;
    bad_upd.instructions = "nope";
    CHECK(std::get<Error>(codec->encode(bad_upd)).kind == ErrorKind::Unsupported);
  }

  // response_bound reports Unmodeled for continuous translation streams.
  const auto empty_cat = std::get<descriptor::CatalogueSnapshot>(descriptor::load_catalogue(R"({"version":1,"models":[]})"));
  const auto bound = realtime::response_bound(d, setup, {}, *empty_cat);
  CHECK(!bound.total && bound.unbounded.size() == 1 && bound.unbounded[0].by == pricing::UnboundedBy::Unmodeled &&
        bound.unbounded[0].subject == "realtime_translations");

  // Client secrets encoding and redacted decoding (value strictly in Completion::secret, never in raw_events).
  realtime_translations::CreateClientSecret req;
  req.expires_after_seconds = 600;
  req.model = "gpt-realtime-translate";
  req.target_language = "ko";
  req.voice = "alloy";
  req.output_speed = 1.0;
  req.noise_reduction = "far_field";
  req.transcription_model = "gpt-live-transcribe";
  const auto enc = std::get<realtime_translations::Encoded>(realtime_translations::encode(d, req));
  CHECK(enc.path == "/v1/realtime/translations/client_secrets" && enc.method == "POST" && !enc.charge_on_accept);
  {
    const auto doc = document(enc.body);
    CHECK(doc->root().get("expires_after").get("anchor").as_string() == "created_at" &&
          doc->root().get("expires_after").get("seconds").as_uint() == 600u &&
          doc->root().get("session").get("audio").get("output").get("language").as_string() == "ko" &&
          doc->root().get("session").get("audio").get("input").get("noise_reduction").get("type").as_string() == "far_field");
  }
  {
    auto bad = req; bad.expires_after_seconds = 0;
    CHECK(std::get<Error>(realtime_translations::encode(d, bad)).reason == "request.realtime_translations.expires_after_invalid");
  }
  {
    auto bad = req; bad.output_speed = 0.1;
    CHECK(std::get<Error>(realtime_translations::encode(d, bad)).reason == "request.realtime_translations.output_speed_invalid");
  }
  {
    Accumulator acc;
    realtime_translations::Codec secret_codec(d, acc);
    const std::string raw_secret = "ek_synthetic_translation_secret_value";
    secret_codec.buffered(R"({"value":")" + raw_secret + R"(","expires_at":1756310470,"session":{"id":"sess_tr_1","type":"translation","client_secret":{"value":"nested_secret"},"value":"nested_val","token":"ek_other_secret","echo":")" + raw_secret + R"("}})", {});
    const auto out = std::get<realtime_translations::ClientSecret>(realtime_translations::typed(*acc.outcome()));
    CHECK(out.value == raw_secret && out.expires_at == 1756310470u && out.session_id == "sess_tr_1" && out.token_sha256.size() == 64);
    for (const auto& ev : out.raw_events) {
      const std::string dumped = ev.payload ? ev.payload->root().dump() : std::string();
      CHECK(dumped.find(raw_secret) == std::string::npos &&
            dumped.find("nested_secret") == std::string::npos &&
            dumped.find("nested_val") == std::string::npos &&
            dumped.find("ek_other_secret") == std::string::npos &&
            dumped.find("translation") == std::string::npos);
    }
  }
}

void google_live_translate_and_transcribe_extras() {
  const auto gd = descriptor::presets::google_generate();
  const auto gid = descriptor::presets::google_interactions();
  const auto od = descriptor::presets::openai_chat();

  // 1. Google Gemini 4 Live Translate setup JSON & validation.
  {
    realtime::Setup tr;
    tr.model = "gemini-4-live-translate";
    tr.target_language = "en";
    tr.echo_target_language = false;
    tr.input_transcription = true;
    tr.output_transcription = true;
    const auto conn = realtime::connect(gd, tr, "gk-test");
    CHECK(std::holds_alternative<realtime::Connection>(conn));
    auto codec = realtime::make_codec(gd);
    const auto opened = frames_of(codec->open(tr));
    CHECK(opened.size() == 1);
    const auto doc = document(opened[0]);
    const auto tc = doc->root().get("setup").get("generationConfig").get("translationConfig");
    CHECK(tc.get("targetLanguageCode").as_string() == "en" &&
          tc.get("echoTargetLanguage").is_bool() && !tc.get("echoTargetLanguage").as_bool());

    auto check_bad = [&](auto mutate, std::string_view expected_reason) {
      auto bad = tr;
      mutate(bad);
      const auto c = realtime::connect(gd, bad, "gk-test");
      CHECK(std::holds_alternative<Error>(c) && std::get<Error>(c).reason == expected_reason);
      const auto o = realtime::make_codec(gd)->open(bad);
      CHECK(std::holds_alternative<Error>(o) && std::get<Error>(o).reason == expected_reason);
    };
    check_bad([](realtime::Setup& s) { s.instructions = "no"; }, "request.realtime.translation_setup_invalid");
    check_bad([](realtime::Setup& s) { s.tools = {weather(R"({"type":"object"})")}; }, "request.realtime.translation_setup_invalid");
    check_bad([](realtime::Setup& s) { s.output = {realtime::Modality::Text}; }, "request.realtime.translation_setup_invalid");
    check_bad([](realtime::Setup& s) { s.noise_reduction = "near_field"; }, "request.realtime.translation_setup_invalid");
    check_bad([](realtime::Setup& s) { s.output_speed = 1.1; }, "request.realtime.translation_setup_invalid");
    check_bad([](realtime::Setup& s) { s.target_language = "en/US"; }, "request.realtime.target_language_invalid");

    // target_language-only and echo_target_language-only forms serialize cleanly.
    {
      realtime::Setup only_lang;
      only_lang.model = "gemini-4-live-translate";
      only_lang.target_language = "ko";
      const auto d1 = document(frames_of(realtime::make_codec(gd)->open(only_lang))[0]);
      const auto tc1 = d1->root().get("setup").get("generationConfig").get("translationConfig");
      CHECK(tc1.get("targetLanguageCode").as_string() == "ko" && !tc1.get("echoTargetLanguage").valid());
      realtime::Setup only_echo;
      only_echo.model = "gemini-4-live-translate";
      only_echo.echo_target_language = true;
      const auto d2 = document(frames_of(realtime::make_codec(gd)->open(only_echo))[0]);
      const auto tc2 = d2->root().get("setup").get("generationConfig").get("translationConfig");
      CHECK(!tc2.get("targetLanguageCode").valid() && tc2.get("echoTargetLanguage").as_bool());
    }

    // echo_target_language-only refused on OpenAI Realtime, OpenAI Live, OpenAI Translations, and Google Live Interactions.
    auto check_refused = [&](const descriptor::ValidatedDescriptor& d, realtime::Endpoint ep) {
      realtime::Setup bad;
      bad.model = "m";
      bad.endpoint = ep;
      bad.echo_target_language = false;
      const auto c = realtime::connect(d, bad, "k");
      CHECK(std::holds_alternative<Error>(c) && std::get<Error>(c).kind == ErrorKind::Unsupported);
      const auto o = realtime::make_codec(d, ep)->open(bad);
      CHECK(std::holds_alternative<Error>(o) && std::get<Error>(o).kind == ErrorKind::Unsupported);
    };
    check_refused(od, realtime::Endpoint::Auto);
    check_refused(od, realtime::Endpoint::OpenAILive);
    check_refused(od, realtime::Endpoint::OpenAITranslations);
    check_refused(gid, realtime::Endpoint::Auto);
  }

  // 2. Google Gemini Transcribe Live 1 (8 kHz PCM + languageCodes + customVocabulary).
  {
    realtime::Setup tx;
    tx.model = "gemini-transcribe-live-1";
    tx.output = {};
    tx.input_audio = "audio/pcm;rate=8000";
    tx.transcription_language_codes = {"en-US", "ko-KR"};
    tx.transcription_vocabulary = {"SchemaProvider", "BigQuery"};
    CHECK(std::holds_alternative<realtime::Connection>(realtime::connect(gd, tx, "gk-test")));
    auto codec = realtime::make_codec(gd);
    const auto opened = frames_of(codec->open(tx));
    CHECK(opened.size() == 1);
    const auto doc = document(opened[0]);
    const auto itx = doc->root().get("setup").get("inputAudioTranscription");
    CHECK(itx.get("languageCodes").size() == 2 &&
          itx.get("languageCodes").at(0).as_string() == "en-US" &&
          itx.get("customVocabulary").size() == 2 &&
          itx.get("customVocabulary").at(0).as_string() == "SchemaProvider");
    CHECK(codec->input_rate() == 8000 && codec->input_bytes_per_second() == 16000);
    CHECK(document(frames_of(codec->encode(realtime::Audio{"ab"})).at(0))->root()
              .get("realtimeInput").get("audio").get("mimeType").as_string() == "audio/pcm;rate=8000");

    auto check_tx_bad = [&](auto mutate) {
      auto bad = tx;
      mutate(bad);
      const auto c = realtime::connect(gd, bad, "gk-test");
      CHECK(std::holds_alternative<Error>(c) && std::get<Error>(c).reason == "request.realtime.transcription_config_invalid");
      const auto o = realtime::make_codec(gd)->open(bad);
      CHECK(std::holds_alternative<Error>(o) && std::get<Error>(o).reason == "request.realtime.transcription_config_invalid");
    };
    check_tx_bad([](realtime::Setup& s) {
      s.output = {realtime::Modality::Audio};
      s.input_transcription = false;
    });
    check_tx_bad([](realtime::Setup& s) { s.transcription_language_codes = {"en-US", "en-US"}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_language_codes = {"en/US"}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_language_codes.assign(33, "en-US"); });
    check_tx_bad([](realtime::Setup& s) { s.transcription_vocabulary = {"dup", "dup"}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_vocabulary = {""}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_vocabulary = {"   "}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_vocabulary = {"bad\nword"}; });
    check_tx_bad([](realtime::Setup& s) { s.transcription_vocabulary = {std::string("a\xc2\x80z", 4)}; });
    check_tx_bad([](realtime::Setup& s) {
      s.transcription_vocabulary.clear();
      for (int i = 0; i < 1001; ++i) s.transcription_vocabulary.push_back("w" + std::to_string(i));
    });
    // Also works with output={Audio} when input_transcription=true.
    {
      realtime::Setup with_audio;
      with_audio.model = "gemini-4-live";
      with_audio.input_transcription = true;
      with_audio.transcription_language_codes = {"en-US"};
      with_audio.transcription_vocabulary = {"SchemaProvider"};
      const auto d = document(frames_of(realtime::make_codec(gd)->open(with_audio))[0]);
      CHECK(d->root().get("setup").get("inputAudioTranscription").get("customVocabulary").at(0).as_string() == "SchemaProvider");
    }

    // Refused on OpenAI Realtime, OpenAI Live, OpenAI Translations, and Google Live Interactions (both vocab and language_codes).
    auto check_tx_refused = [&](const descriptor::ValidatedDescriptor& d, realtime::Endpoint ep, bool with_tx_model, bool langs_only) {
      realtime::Setup bad;
      bad.model = "m";
      bad.endpoint = ep;
      bad.input_transcription = true;
      if (with_tx_model) bad.transcription_model = "gpt-live-transcribe";
      if (langs_only) bad.transcription_language_codes = {"en-US"};
      else bad.transcription_vocabulary = {"SchemaProvider"};
      const auto c = realtime::connect(d, bad, "k");
      CHECK(std::holds_alternative<Error>(c) && std::get<Error>(c).kind == ErrorKind::Unsupported);
      const auto o = realtime::make_codec(d, ep)->open(bad);
      CHECK(std::holds_alternative<Error>(o) && std::get<Error>(o).kind == ErrorKind::Unsupported);
    };
    for (bool langs_only : {false, true}) {
      check_tx_refused(od, realtime::Endpoint::Auto, true, langs_only);
      check_tx_refused(od, realtime::Endpoint::OpenAILive, false, langs_only);
      check_tx_refused(od, realtime::Endpoint::OpenAITranslations, true, langs_only);
      check_tx_refused(gid, realtime::Endpoint::Auto, false, langs_only);
    }
  }
}

void genie_world_streaming() {
  const auto gd = descriptor::presets::google_interactions();
  auto codec = realtime::make_codec(gd);
  CHECK(codec);
  const auto jpeg_b64 = base64_encode(std::string("\xff\xd8\xff\xd9", 4));
  const auto png_b64 = base64_encode(std::string("\x89PNG\r\n\x1a\n", 8));

  // 1. control() / turn_marker() lane classification.
  CHECK(realtime::control(realtime::WorldSetup{}));
  CHECK(realtime::control(realtime::UserAction{}));
  CHECK(!realtime::turn_marker(realtime::WorldSetup{}));
  CHECK(!realtime::turn_marker(realtime::UserAction{}));

  // 2. Valid WorldSetup variants: text-only, text+base64 JPEG, image-only base64, URI variants.
  {
    const auto f = frames_of(codec->encode(realtime::world_setup("Cobblestone canal bridge at twilight")));
    CHECK(f.size() == 1);
    const auto doc = document(f[0]);
    const auto r = doc->root();
    CHECK(r.get("event_type").as_string() == "world_setup" &&
          r.get("world_prompt").is_object() &&
          r.get("world_prompt").get("text").as_string() == "Cobblestone canal bridge at twilight" &&
          !r.get("world_prompt").get("type").valid() &&
          !r.get("reference_image").valid());
  }
  {
    realtime::WorldReferenceImage img{jpeg_b64, "image/jpeg", {}};
    const auto f = frames_of(codec->encode(realtime::world_setup("Cliffside path", img)));
    const auto doc = document(f[0]);
    const auto r = doc->root();
    const auto ri = r.get("reference_image");
    CHECK(r.get("event_type").as_string() == "world_setup" &&
          r.get("world_prompt").get("text").as_string() == "Cliffside path" &&
          !r.get("world_prompt").get("reference_image").valid() &&
          ri.is_object() && !ri.get("type").valid() &&
          ri.get("mime_type").as_string() == "image/jpeg" &&
          ri.get("data").as_string() == jpeg_b64 &&
          !ri.get("uri").valid());
  }
  {
    realtime::WorldSetup img_only;
    img_only.reference_image = realtime::WorldReferenceImage{jpeg_b64, "image/jpeg", {}};
    const auto doc = document(frames_of(codec->encode(img_only))[0]);
    const auto r = doc->root();
    CHECK(!r.get("world_prompt").valid() && r.get("reference_image").get("data").as_string() == jpeg_b64);
  }
  for (const std::string_view uri : {"https://example.test/start.jpg", "gs://bucket/start.png", "files/abc123"}) {
    realtime::WorldSetup ws_uri;
    ws_uri.reference_image = realtime::WorldReferenceImage{{}, {}, std::string(uri)};
    const auto doc1 = document(frames_of(codec->encode(ws_uri))[0]);
    const auto ri1 = doc1->root().get("reference_image");
    CHECK(ri1.get("uri").as_string() == uri && !ri1.get("mime_type").valid() && !ri1.get("data").valid());

    ws_uri.reference_image->mime_type = "image/jpeg";
    const auto doc2 = document(frames_of(codec->encode(ws_uri))[0]);
    const auto ri2 = doc2->root().get("reference_image");
    CHECK(ri2.get("uri").as_string() == uri && ri2.get("mime_type").as_string() == "image/jpeg");
  }

  // 3. Invalid WorldSetup refusals.
  const auto expect_ws_err = [&](const realtime::WorldSetup& ws, ErrorKind kind, std::string_view reason) {
    const auto res = codec->encode(ws);
    CHECK(std::holds_alternative<Error>(res) &&
          std::get<Error>(res).kind == kind &&
          std::get<Error>(res).reason == reason);
  };
  expect_ws_err(realtime::WorldSetup{}, ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::string(""), std::nullopt}, ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::string(" \t\r\n"), std::nullopt}, ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::string("bad\xffutf8"), std::nullopt}, ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{}}, ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{jpeg_b64, "image/jpeg", "https://example.test/a.jpg"}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{"not-base64!", "image/jpeg", {}}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{jpeg_b64, "", {}}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{jpeg_b64, "video/mp4", {}}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{png_b64, "image/jpeg", {}}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  for (const std::string_view bad_uri : {"http://example.test/a.jpg", "file:///tmp/a.jpg", "https://", "gs://", "files/",
                                         "https:///foo", "gs:///foo", "files/.", "files/..", "files/../models",
                                         "files/a/b", "files/a?b#c", "https://example.test/a b.jpg"}) {
    expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{{}, "image/jpeg", std::string(bad_uri)}},
                  ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  }
  expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{{}, "text/plain", "https://example.test/a.jpg"}},
                ErrorKind::InvalidRequest, "request.realtime.world_setup_invalid");
  {
    const auto& resources = gd.policy()->resources();
    expect_ws_err(realtime::WorldSetup{std::string(resources.request_bytes + 1, 'a'), std::nullopt},
                  ErrorKind::ResourceLimit, "request.realtime.setup_bounds");
    std::string big_jpeg = "\xff\xd8\xff";
    big_jpeg.resize(resources.image_decoded_bytes + 1, '\0');
    expect_ws_err(realtime::WorldSetup{std::nullopt, realtime::WorldReferenceImage{base64_encode(big_jpeg), "image/jpeg", {}}},
                  ErrorKind::ResourceLimit, "request.realtime.setup_bounds");
  }

  // 4. All 3 UserActionKind x 10 UserActionKey values + invalid enum casts.
  const std::pair<realtime::UserActionKind, std::string_view> kinds[]{
      {realtime::UserActionKind::KeyDown, "key_down"},
      {realtime::UserActionKind::KeyUp, "key_up"},
      {realtime::UserActionKind::KeyClick, "key_click"},
  };
  const std::pair<realtime::UserActionKey, std::string_view> keys[]{
      {realtime::UserActionKey::KeyW, "key_w"},
      {realtime::UserActionKey::KeyA, "key_a"},
      {realtime::UserActionKey::KeyS, "key_s"},
      {realtime::UserActionKey::KeyD, "key_d"},
      {realtime::UserActionKey::ArrowUp, "arrow_up"},
      {realtime::UserActionKey::ArrowDown, "arrow_down"},
      {realtime::UserActionKey::ArrowLeft, "arrow_left"},
      {realtime::UserActionKey::ArrowRight, "arrow_right"},
      {realtime::UserActionKey::KeyE, "key_e"},
      {realtime::UserActionKey::Space, "space"},
  };
  for (const auto& [kind, kname] : kinds) {
    for (const auto& [key, iname] : keys) {
      const auto doc = document(frames_of(codec->encode(realtime::user_action(kind, key)))[0]);
      const auto r = doc->root();
      CHECK(r.get("event_type").as_string() == "user_action" &&
            r.get("action").as_string() == kname &&
            r.get("input").as_string() == iname);
    }
  }
  {
    const auto bad_k = codec->encode(realtime::UserAction{static_cast<realtime::UserActionKind>(99), realtime::UserActionKey::KeyW});
    CHECK(std::holds_alternative<Error>(bad_k) && std::get<Error>(bad_k).reason == "request.realtime.user_action_invalid");
    const auto bad_i = codec->encode(realtime::UserAction{realtime::UserActionKind::KeyDown, static_cast<realtime::UserActionKey>(99)});
    CHECK(std::holds_alternative<Error>(bad_i) && std::get<Error>(bad_i).reason == "request.realtime.user_action_invalid");
  }

  // 5. encode_batch coalesces WorldSetup, UserAction, and Text into one {"events":[...]} frame.
  {
    const auto batched = frames_of(codec->encode_batch({
        realtime::world_setup("Start"),
        realtime::user_action(realtime::UserActionKind::KeyDown, realtime::UserActionKey::KeyW),
        realtime::Text{"Snow falls"},
    }));
    CHECK(batched.size() == 1);
    const auto doc = document(batched[0]);
    const auto evs = doc->root().get("events");
    CHECK(evs.is_array() && evs.size() == 3 &&
          evs.at(0).get("event_type").as_string() == "world_setup" &&
          evs.at(1).get("event_type").as_string() == "user_action" &&
          evs.at(2).get("event_type").as_string() == "input");
  }

  // 6. All other codecs refuse WorldSetup and UserAction as Unsupported.
  const auto legacy_g = realtime::make_codec(descriptor::presets::google_generate());
  const auto legacy_o = realtime::make_codec(descriptor::presets::openai_chat());
  const auto oai_live = realtime::make_codec(descriptor::presets::openai_chat(), realtime::Endpoint::OpenAILive);
  const auto oai_tr = realtime::make_codec(descriptor::presets::openai_chat(), realtime::Endpoint::OpenAITranslations);
  for (realtime::Codec* other : {legacy_g.get(), legacy_o.get(), oai_live.get(), oai_tr.get()}) {
    for (const realtime::Command& cmd : {realtime::world_setup("x"),
                                         realtime::user_action(realtime::UserActionKind::KeyDown, realtime::UserActionKey::KeyW)}) {
      const auto res = other->encode(cmd);
      CHECK(std::holds_alternative<Error>(res) &&
            std::get<Error>(res).kind == ErrorKind::Unsupported &&
            std::get<Error>(res).reason == "request.realtime.command_unsupported");
    }
  }

  // 7. Server decode: step.delta video/audio, metadata.total_usage, step.stop usage, batch lifecycle, error paths.
  {
    const std::string pcm48_bytes = std::string(16, '\x07');
    const std::string pcm48_b64 = base64_encode(pcm48_bytes);
    const std::string batch_wire =
        std::string(R"({"events":[)") +
        R"({"event_type":"interaction.created","interaction_id":"int_genie_1"},)" +
        R"({"event_type":"step.start","index":0,"step":{"type":"model_output"}},)" +
        R"({"event_type":"step.delta","event_id":"ev_v1","index":0,"delta":{"type":"video","mime_type":"image/jpeg","resolution":"medium","data":")" + jpeg_b64 + R"("}},)" +
        R"({"event_type":"step.delta","event_id":"ev_v2","index":0,"delta":{"type":"video","uri":"https://example.test/frame.jpg"}},)" +
        R"({"event_type":"step.delta","index":0,"delta":{"type":"video"}},)" +
        R"({"event_type":"step.delta","event_id":"ev_a1","index":0,"delta":{"type":"audio","mime_type":"audio/l16","sample_rate":48000,"channels":2,"data":")" + pcm48_b64 + R"("}},)" +
        R"({"event_type":"step.delta","event_id":"ev_v3","index":0,"delta":{"type":"video","data":")" + jpeg_b64 + R"("},"metadata":{"total_usage":{"total_input_tokens":40,"total_output_tokens":960,"output_tokens_by_modality":[{"modality":"video","tokens":960}]}}},)" +
        R"({"event_type":"step.stop","event_id":"ev_s0","index":0,"step_usage":{"total_output_tokens":240}},)" +
        R"({"event_type":"step.stop","event_id":"ev_s1","index":1,"usage":{"total_input_tokens":50,"total_output_tokens":1920,"output_tokens_by_modality":[{"modality":"video","tokens":1920}]}}]})";
    const auto evs = std::get<std::vector<realtime::Event>>(codec->decode(false, batch_wire));
    const auto vids = all<realtime::VideoDelta>(evs);
    CHECK(vids.size() == 3);
    CHECK(vids[0]->data == std::string("\xff\xd8\xff\xd9", 4) && vids[0]->mime == "image/jpeg" &&
          vids[0]->resolution == "medium" && vids[0]->step_index == 0u && vids[0]->event_id == "ev_v1");
    CHECK(vids[1]->data.empty() && vids[1]->uri == "https://example.test/frame.jpg" &&
          vids[1]->mime.empty() && vids[1]->event_id == "ev_v2");
    CHECK(vids[2]->data.size() == 4 && vids[2]->mime.empty() && vids[2]->event_id == "ev_v3");
    const auto auds = all<realtime::AudioDelta>(evs);
    CHECK(auds.size() == 1 && auds[0]->pcm == pcm48_bytes && auds[0]->mime == "audio/l16" &&
          auds[0]->sample_rate == 48000u && auds[0]->channels == 2u);
    const auto stats = all<realtime::StatusUpdate>(evs);
    // Only metadata.total_usage and step.stop.usage emit StatusUpdate (step_usage alone does not).
    CHECK(stats.size() == 2);
    CHECK(!stats[0]->terminal && stats[0]->interaction_id == "int_genie_1" && stats[0]->event_id == "ev_v3" &&
          stats[0]->usage && stats[0]->usage->output_total->value == 960u &&
          stats[0]->usage->extra.at("output_tokens_by_modality.video").value == 960u);
    CHECK(!stats[1]->terminal && stats[1]->interaction_id == "int_genie_1" && stats[1]->event_id == "ev_s1" &&
          stats[1]->usage && stats[1]->usage->output_total->value == 1920u &&
          stats[1]->usage->extra.at("output_tokens_by_modality.video").value == 1920u);

    // Corrupt / non-string base64 video & audio deltas reject cleanly.
    CHECK(std::get<Error>(codec->decode(false, R"({"event_type":"step.delta","index":0,"delta":{"type":"video","data":"!!!"}})")).reason ==
          "realtime.video.not_base64");
    CHECK(std::get<Error>(codec->decode(false, R"({"event_type":"step.delta","index":0,"delta":{"type":"video","data":123}})")).reason ==
          "realtime.video.not_base64");
    CHECK(std::get<Error>(codec->decode(false, R"({"event_type":"step.delta","index":0,"delta":{"type":"audio","data":"!!!"}})")).reason ==
          "realtime.audio.not_base64");
    CHECK(std::get<Error>(codec->decode(false, R"({"event_type":"step.delta","index":0,"delta":{"type":"audio","data":123}})")).reason ==
          "realtime.audio.not_base64");
  }
}

int main(int argc, char** argv) {
  try {
    if (argc != 2) throw std::runtime_error("usage: sp_realtime_tests <fixture directory>");
    fixtures = argv[1];
    google_live(); openai_realtime(); response_statuses(); usage_details(); tool_turn_usage(); turn_usage_is_priced(); audio_formats(); policy_facts(); transcription();
    response_bounds(); live_cached_audio_turns(); live_duplex_interactions(); openai_live_codec(); openai_translations();
    google_live_translate_and_transcribe_extras(); genie_world_streaming();
    std::cout << "realtime properties passed\n";
    return 0;
  } catch (const std::exception& error) { std::cerr << "realtime test failed: " << error.what() << '\n'; return 1; }
}
