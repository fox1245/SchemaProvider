// Token counting (D7): the request and response shape for each origin.
#include "codecs/tokens.h"
#include "descriptor/presets.h"
#include "json/json.h"
#include "sp/config_defaults.h"
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>

namespace {
using namespace sp;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); } while (false)
std::shared_ptr<const json::Document> document(std::string_view text) {
  auto parsed = json::parse(text);
  CHECK(std::holds_alternative<json::Document>(parsed));
  return std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
}
endpoints::Encoded encoded(const descriptor::ValidatedDescriptor& d, FamilyRequest request) {
  auto result = tokens::encode(d, tokens::Count{std::move(request)});
  if (const auto* error = std::get_if<Error>(&result)) throw std::runtime_error("encode refused: " + error->safe_message);
  return std::get<endpoints::Encoded>(std::move(result));
}
std::string_view header(const endpoints::Encoded& wire, std::string_view name) {
  for (const auto& [key, value] : wire.headers) if (key == name) return value;
  return {};
}
tokens::Outcome counted(const descriptor::ValidatedDescriptor& d, std::string_view body) {
  Accumulator accumulator;
  tokens::Codec codec(d, accumulator);
  codec.buffered(body, {});
  CHECK(accumulator.outcome());
  return tokens::typed(*accumulator.outcome());
}

void requests() {
  const auto anthropic = descriptor::presets::anthropic_messages();
  auto messages = messages::Request::simple("claude-haiku-4-5", "Hello there", 64, "Be brief.");
  messages.temperature = 0.5;
  const auto claude = encoded(anthropic, messages);
  {
    const auto body = document(claude.body);
    const auto root = body->root();
    // Generation controls are not counted, and the count endpoint refuses them.
    CHECK(claude.method == "POST" && claude.auth == "x-api-key" && claude.path == "/v1/messages/count_tokens" &&
          !claude.charge_on_accept && header(claude, "anthropic-version") == "2023-06-01" &&
          root.get("model").as_string() == "claude-haiku-4-5" && root.get("messages").size() == 1 && root.get("system").valid() &&
          !root.get("max_tokens").valid() && !root.get("temperature").valid() && !root.get("stream").valid());
  }
  const auto openai = descriptor::presets::openai_responses();
  auto responses = responses::Request::simple("gpt-5-nano", "Hello there", 64);
  responses.reasoning = responses::ReasoningOptions{"low", std::nullopt};
  const auto gpt = encoded(openai, responses);
  {
    const auto body = document(gpt.body);
    const auto root = body->root();
    CHECK(gpt.method == "POST" && gpt.auth == "bearer" && gpt.path == "/v1/responses/input_tokens" &&
          root.get("input").valid() && root.get("reasoning").get("effort").as_string() == "low" &&
          !root.get("max_output_tokens").valid() && !root.get("store").valid() && !root.get("include").valid() && !root.get("stream").valid());
  }
  const auto google = descriptor::presets::google_generate();
  const auto gemini = encoded(google, gemini::Request::simple("gemini-3.5-flash-lite", "Hello there", 64));
  {
    const auto body = document(gemini.body);
    const auto request = body->root().get("generateContentRequest");
    CHECK(gemini.path == "/v1beta/models/gemini-3.5-flash-lite:countTokens" && request.get("model").as_string() == "models/gemini-3.5-flash-lite" &&
          request.get("contents").size() == 1 && request.get("generationConfig").get("maxOutputTokens").as_uint() == 64);
  }
  // A family the origin does not count.
  CHECK(std::get<Error>(tokens::encode(anthropic, tokens::Count{responses})).kind == ErrorKind::Unsupported);
  auto non_create = responses;
  non_create.lifecycle = responses::Lifecycle::Get;
  non_create.response_id = "resp_1";
  non_create.messages.clear();
  CHECK(std::get<Error>(tokens::encode(openai, tokens::Count{non_create})).kind == ErrorKind::InvalidRequest);
  CHECK(std::get<Error>(tokens::encode(descriptor::presets::openai_chat(), tokens::Count{chat::Request::simple("gpt-5-nano", "x")})).kind == ErrorKind::Unsupported);
  CHECK(std::get<Error>(tokens::encode(descriptor::presets::openrouter_chat(), tokens::Count{chat::Request::simple("x/y", "x")})).kind == ErrorKind::Unsupported);
}

void google_prompts() {
  const auto google = descriptor::presets::google_generate();
  auto prompt = tokens::GooglePrompt::simple("gemini-2.5-flash", "Read \"this\".\n한글");
  prompt.contents[0].parts.push_back(Media::file(MediaKind::Video, "gs://bucket/video.mp4", "video/mp4"));
  prompt.contents.push_back(Message::assistant_text("OK"));
  prompt.contents.push_back(Message::user_text("Summarize it."));
  prompt.history_mode = gemini::HistoryMode::PortableForeign;
  const auto wire = std::get<tokens::Encoded>(tokens::encode(google, prompt));
  CHECK(wire.path == "/v1beta/models/gemini-2.5-flash:countTokens" && wire.method == "POST" &&
        wire.auth == "x-goog-api-key" && !wire.charge_on_accept);
  const auto body = document(wire.body);
  const auto contents = body->root().get("contents");
  CHECK(body->root().size() == 1 && contents.size() == 3);
  CHECK(contents.at(0).get("parts").at(0).get("text").as_string() == "Read \"this\".\n한글");
  CHECK(contents.at(0).get("parts").at(1).get("fileData").get("fileUri").as_string() == "gs://bucket/video.mp4");
  CHECK(contents.at(1).get("role").as_string() == "model" && contents.at(2).get("role").as_string() == "user");
  CHECK(std::get<Error>(tokens::encode(descriptor::presets::openai_responses(), prompt)).kind == ErrorKind::Unsupported);
  CHECK(std::get<Error>(tokens::encode(descriptor::presets::google_generate("another"), prompt)).kind == ErrorKind::InvalidConfig);
  prompt.history_mode = gemini::HistoryMode::NativeOnly;
  CHECK(std::get<Error>(tokens::encode(google, prompt)).kind == ErrorKind::ReplayIneligible);
  prompt.contents.clear();
  CHECK(std::get<Error>(tokens::encode(google, prompt)).kind == ErrorKind::InvalidRequest);

  // Both forms use the same messages binding as Generate.
  const auto custom = descriptor::presets::unwrap(descriptor::load(R"({
    "descriptor_version":1,"revision":1,"id":"custom","family":"google.generate",
    "connection":{"base_url":"https://generativelanguage.googleapis.com","paths":{
      "buffered":"/v1beta/models/{model}:generateContent","streaming":"/v1beta/models/{model}:streamGenerateContent?alt=sse"}},
    "bindings":{"messages":"input"}})"));
  const auto direct = std::get<tokens::Encoded>(tokens::encode(custom, tokens::GooglePrompt::simple("gemini-2.5-flash", "Hi")));
  CHECK(document(direct.body)->root().get("input").size() == 1);
  const auto wrapped = encoded(custom, gemini::Request::simple("gemini-2.5-flash", "Hi"));
  CHECK(document(wrapped.body)->root().get("generateContentRequest").get("input").size() == 1);

  // This is a valid request whose base64 exceeds the 1 MiB standalone JSON parser default.
  auto large = tokens::GooglePrompt::simple("gemini-2.5-flash", "Listen");
  const auto data = std::make_shared<const std::string>(1u << 20, 'A');
  large.contents[0].parts.push_back(Media::audio("audio/wav", data));
  CHECK(std::get<tokens::Encoded>(tokens::encode(google, large)).body.find(*data) != std::string::npos);
  CHECK(encoded(google, gemini::Request::simple(large.model, large.contents)).body.find(*data) != std::string::npos);
}

void cloud_counts() {
  descriptor::presets::PresetOptions options;
  options.base_url = "https://aiplatform.googleapis.com";
  const auto cloud = descriptor::presets::google_generate(options);
  auto request = gemini::Request::simple("gemini-2.5-flash", "Hello", 64, "Be brief.");
  request.tools.push_back({"lookup", "Find a value", document(R"({"type":"object"})")});
  request.required_tool = "lookup";
  const auto wire = encoded(cloud, request);
  CHECK(wire.path == "/v1/publishers/google/models/gemini-2.5-flash:countTokens" && wire.auth == "x-goog-api-key");
  const auto body = document(wire.body);
  const auto root = body->root();
  CHECK(root.size() == 4 && root.get("contents").size() == 1 && root.get("tools").size() == 1 &&
        root.get("systemInstruction").valid() && root.get("generationConfig").get("maxOutputTokens").as_uint() == 64);
  const auto result = std::get<tokens::Result>(counted(cloud,
      R"({"totalTokens":31,"totalBillableCharacters":96,"promptTokensDetails":[{"modality":"TEXT","tokenCount":10},{"modality":"VIDEO","tokenCount":"21"}]})"));
  CHECK(result.input == 31 && result.billable_characters == 96 && !result.cached && result.modalities.size() == 2);
  CHECK(result.modalities[1].first == "VIDEO" && result.modalities[1].second == 21 && result.raw_events.size() == 1);

  // A host can supply its project's publisher route and a bearer token.
  options.base_url = "https://us-central1-aiplatform.googleapis.com";
  std::string policy(config_defaults::descriptor_policy_json);
  const auto at = policy.find("\"endpoints\":[");
  CHECK(at != std::string::npos);
  policy.insert(at + std::string_view("\"endpoints\":[").size(),
      R"({"endpoint":"tokens","shape":"vertex","origins":["https://us-central1-aiplatform.googleapis.com"],"auth":"bearer","billing":"none","keep":["contents","systemInstruction","tools","generationConfig"],"paths":{"count":"/v1/projects/example/locations/us-central1/publishers/google/models/{model}:countTokens"}},)");
  options.policy = std::get<descriptor::PolicySnapshot>(descriptor::load_policy(policy, config_defaults::codec_defaults_json));
  const auto regional = descriptor::presets::google_generate(options);
  const auto prompt = std::get<tokens::Encoded>(tokens::encode(regional, tokens::GooglePrompt::simple(request.model, "Hello")));
  CHECK(prompt.path == "/v1/projects/example/locations/us-central1/publishers/google/models/gemini-2.5-flash:countTokens" &&
        prompt.auth == "bearer" && prompt.body == R"({"contents":[{"role":"user","parts":[{"text":"Hello"}]}]})");
}

void answers() {
  const auto anthropic = descriptor::presets::anthropic_messages();
  CHECK(std::get<tokens::Result>(counted(anthropic, R"({"input_tokens":9})")).input == 9);
  CHECK(std::get<tokens::Result>(counted(descriptor::presets::openai_responses(), R"({"object":"response.input_tokens","input_tokens":8})")).input == 8);
  const auto google = std::get<tokens::Result>(counted(descriptor::presets::google_generate(),
      R"({"totalTokens":3,"cachedContentTokenCount":"2","promptTokensDetails":[{"modality":"TEXT","tokenCount":3}]})"));
  CHECK(google.input == 3 && google.cached == 2u && google.modalities.size() == 1 && google.modalities[0] == (std::pair<std::string, std::uint64_t>{"TEXT", 3}));
  CHECK(!google.billable_characters);
  const auto gemini = descriptor::presets::google_generate();
  CHECK(std::get<tokens::Result>(counted(gemini, "{}")).input == 0);
  CHECK(std::get<tokens::Result>(counted(gemini, R"({"promptTokensDetails":[{"modality":"TEXT","tokenCount":0}]})")).input == 0);
  const auto zero = std::get<tokens::Result>(counted(gemini, R"({"totalTokens":"0","totalBillableCharacters":0,"cachedContentTokenCount":0})"));
  CHECK(zero.input == 0 && zero.billable_characters == 0 && zero.cached == 0);
  const auto openai = descriptor::presets::openai_responses();
  for (const auto* provider : {&openai, &anthropic}) {
    CHECK(std::get<tokens::Result>(counted(*provider, R"({"input_tokens":0})")).input == 0);
    for (const auto* body : {"{}", R"({"totalTokens":1})", R"({"input_tokens":-1})"})
      CHECK(std::get<Failure>(counted(*provider, body)).error.kind == ErrorKind::ProtocolCorrupt);
  }
  for (const auto* body : {R"({"input_tokens":9})", R"({"totalTokens":-1})", R"({"totalTokens":"18446744073709551616"})",
                           R"({"input_tokens":9,"promptTokensDetails":[]})", R"({"cachedContentTokenCount":7,"promptTokensDetails":[]})",
                           R"({"totalTokens":0,"cachedContentTokenCount":1})",
                           R"({"totalTokens":1,"totalBillableCharacters":1.5})", R"({"totalTokens":1,"cachedContentTokenCount":"no"})",
                           R"({"totalTokens":1,"promptTokensDetails":{}})", R"({"promptTokensDetails":[{"modality":"TEXT","tokenCount":1}]})",
                           R"({"totalTokens":1,"promptTokensDetails":[{"modality":"TEXT","tokenCount":"NaN"}]})"})
    CHECK(std::get<Failure>(counted(gemini, body)).error.reason == "tokens.count.invalid");
  for (const auto* body : {R"({"input_tokens":"x"})", R"({"tokens":3})", "[]"})
    CHECK(std::holds_alternative<Failure>(counted(anthropic, body)) && std::get<Failure>(counted(anthropic, body)).error.reason.starts_with("tokens."));
}
}  // namespace

int main() {
  try { requests(); google_prompts(); cloud_counts(); answers(); std::cout << "token properties passed\n"; return 0; }
  catch (const std::exception& error) { std::cerr << "token test failed: " << error.what() << '\n'; return 1; }
}
