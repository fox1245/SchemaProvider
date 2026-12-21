#include "codecs/voices.h"
#include "descriptor/descriptor.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include "runtime/client.h"
#include "runtime/cost.h"
#include "sp/config_defaults.h"
#include "support/endpoint_fakes.h"
#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

namespace {
using namespace sp;
using namespace sp::test;
using namespace std::chrono_literals;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); } while (false)

constexpr std::string_view openai_origin = "https://api.openai.com";
constexpr std::string_view google_origin = "https://generativelanguage.googleapis.com";

descriptor::ValidatedDescriptor at(std::string_view origin) {
  const bool g = origin == google_origin;
  const std::string family = g ? "google.generate" : "openai.chat";
  const std::string path = g ? "/v1beta/models/{model}:generateContent" : "/v1/chat/completions";
  const std::string stream = g ? "/v1beta/models/{model}:streamGenerateContent?alt=sse" : path;
  auto loaded = descriptor::load(
      R"({"descriptor_version":1,"revision":1,"id":"voices-fixture","family":)" + json::quote(family) +
      R"(,"connection":{"base_url":)" + json::quote(origin) + R"(,"paths":{"buffered":)" + json::quote(path) +
      R"(,"streaming":)" + json::quote(stream) + "}}}",
      descriptor::builtin_policy());
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
json::Document parse(std::string_view text) {
  auto parsed = json::parse(text);
  CHECK(std::holds_alternative<json::Document>(parsed));
  return std::get<json::Document>(std::move(parsed));
}
std::shared_ptr<const std::string> bytes(std::string_view s) {
  return std::make_shared<const std::string>(s);
}
template <class Req>
voices::Encoded enc_ok(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = voices::encode(d, r);
  CHECK(std::holds_alternative<voices::Encoded>(res));
  return std::get<voices::Encoded>(std::move(res));
}
template <class Req>
Error enc_err(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = voices::encode(d, r);
  CHECK(std::holds_alternative<Error>(res));
  return std::get<Error>(std::move(res));
}

void test_encode_and_validation() {
  const auto openai = at(openai_origin);
  const auto google = at(google_origin);

  // AudioSample multipart (in-memory).
  voices::Create sample;
  sample.mode = voices::Mode::AudioSample;
  sample.name = "My Voice";
  sample.consent_id = "cons_1";
  sample.audio_sample.bytes = bytes("FAKEAUDIO");
  sample.filename = "sample.mp3";
  sample.mime = "audio/mpeg";
  const auto s_enc = enc_ok(openai, sample);
  CHECK(s_enc.method == "POST" && s_enc.path == "/v1/audio/voices" && !s_enc.charge_on_accept);
  CHECK(s_enc.content_type.starts_with("multipart/form-data; boundary="));
  CHECK(s_enc.body.find("name=\"type\"\r\n\r\naudio_sample\r\n") != std::string::npos);
  CHECK(s_enc.body.find("name=\"name\"\r\n\r\nMy Voice\r\n") != std::string::npos);
  CHECK(s_enc.body.find("name=\"consent\"\r\n\r\ncons_1\r\n") != std::string::npos);
  CHECK(s_enc.body.find("name=\"audio_sample\"; filename=\"sample.mp3\"\r\nContent-Type: audio/mpeg\r\n\r\nFAKEAUDIO\r\n--") != std::string::npos);
  CHECK(s_enc.body.ends_with("--\r\n"));

  // AudioSample multipart (FileSlice streaming).
  voices::Create file_sample;
  file_sample.name = "File Voice";
  file_sample.consent_id = "cons_2";
  file_sample.audio_sample.file = endpoints::FileSlice{"/tmp/sample.wav", 0, 128, std::string(64, 'a')};
  file_sample.filename = "sample.wav";
  file_sample.mime = "audio/wav";
  const auto fs_enc = enc_ok(openai, file_sample);
  CHECK(fs_enc.file && fs_enc.file->size == 128 && !fs_enc.body_suffix.empty());

  // Prompt JSON mode.
  voices::Create prompt;
  prompt.mode = voices::Mode::Prompt;
  prompt.name = "Narrator";
  prompt.prompt = "A warm baritone voice.";
  prompt.model = "auto";
  prompt.script_hint = "Hello world";
  const auto p_enc = enc_ok(openai, prompt);
  CHECK(p_enc.method == "POST" && p_enc.path == "/v1/audio/voices" && !p_enc.charge_on_accept);
  const auto p_doc = parse(p_enc.body);
  CHECK(p_doc.root().get("type").as_string() == "prompt" &&
        p_doc.root().get("name").as_string() == "Narrator" &&
        p_doc.root().get("prompt").as_string() == "A warm baritone voice." &&
        p_doc.root().get("model").as_string() == "auto" &&
        p_doc.root().get("script_hint").as_string() == "Hello world");

  // Non-OpenAI origin refused.
  CHECK(enc_err(google, prompt).kind == ErrorKind::Unsupported);
  CHECK(enc_err(google, prompt).reason == "request.voices.endpoint_not_admitted");

  // Cross-mode field mismatch.
  {
    auto bad = sample;
    bad.prompt = "oops";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = prompt;
    bad.consent_id = "cons_1";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = prompt;
    bad.filename = "a.mp3";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = prompt;
    bad.audio_sample.file.size = 10;
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = prompt;
    bad.mime = "audio/wav";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = sample;
    bad.model = "auto";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = sample;
    bad.script_hint = "hi";
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }
  {
    auto bad = sample;
    bad.mode = static_cast<voices::Mode>(99);
    CHECK(enc_err(openai, bad).reason == "request.voices.mode_fields_mismatch");
  }

  // Script hint Unicode codepoint limit (2000 ok, 2001 refused).
  {
    std::string ok_hint;
    for (int i = 0; i < 2000; ++i) ok_hint += "\xC3\xA9";  // 'é' (2 bytes, 1 codepoint)
    auto ok = prompt;
    ok.script_hint = ok_hint;
    (void)enc_ok(openai, ok);
    auto bad = prompt;
    bad.script_hint = ok_hint + "x";
    CHECK(enc_err(openai, bad).reason == "request.voices.script_hint_invalid");
  }

  // Validation refusals.
  {
    auto bad = sample;
    bad.name = "";
    CHECK(enc_err(openai, bad).reason == "request.voices.name_invalid");
    bad.name = std::string(257, 'n');
    CHECK(enc_err(openai, bad).reason == "request.voices.name_invalid");
    bad.name = "bad\nname";
    CHECK(enc_err(openai, bad).reason == "request.voices.name_invalid");
    bad.name = std::string("\xFF", 1);
    CHECK(enc_err(openai, bad).reason == "request.voices.name_invalid");
  }
  {
    auto bad = sample;
    bad.consent_id = "bad/id";
    CHECK(enc_err(openai, bad).reason == "request.voices.consent_id_invalid");
  }
  {
    for (std::string_view fn : {"../evil.mp3", "a/b.mp3", "a\\b.mp3", "a\"b.mp3", "a\rb.mp3", "a\nb.mp3", ".", ".."}) {
      auto bad = sample;
      bad.filename = std::string(fn);
      CHECK(enc_err(openai, bad).reason == "request.voices.filename_invalid");
    }
  }
  {
    auto bad = sample;
    bad.mime = "text/plain";
    CHECK(enc_err(openai, bad).reason == "request.voices.mime_invalid");
    bad.mime = "audio/mpeg;codecs=opus";
    CHECK(enc_err(openai, bad).reason == "request.voices.mime_invalid");
    bad.mime = "AUDIO/mpeg";
    CHECK(enc_err(openai, bad).reason == "request.voices.mime_invalid");
  }
  {
    auto bad = sample;
    bad.audio_sample = {};
    CHECK(enc_err(openai, bad).reason == "request.voices.source_invalid");
    bad.audio_sample.bytes = bytes("");
    CHECK(enc_err(openai, bad).reason == "request.voices.source_invalid");
    bad.audio_sample = sample.audio_sample;
    bad.audio_sample.file.size = 10;
    CHECK(enc_err(openai, bad).reason == "request.voices.source_invalid");
    bad.audio_sample = {};
    bad.audio_sample.file = endpoints::FileSlice{"/tmp/x.mp3", 0, 0, {}};
    CHECK(enc_err(openai, bad).reason == "request.voices.source_invalid");
    bad.audio_sample.file = endpoints::FileSlice{"/tmp/x.mp3", 0, 10, "not-hex"};
    CHECK(enc_err(openai, bad).reason == "request.voices.source_invalid");
  }
  {
    auto bad = prompt;
    bad.model = "bad model!";
    CHECK(enc_err(openai, bad).reason == "request.voices.model_invalid");
  }
  {
    auto bad = prompt;
    bad.prompt = "";
    CHECK(enc_err(openai, bad).reason == "request.voices.prompt_invalid");
    bad.prompt = std::string("a\0b", 3);
    CHECK(enc_err(openai, bad).reason == "request.voices.prompt_invalid");
    bad.prompt = std::string("\xFF", 1);
    CHECK(enc_err(openai, bad).reason == "request.voices.prompt_invalid");
  }
  {
    auto bad = prompt;
    bad.script_hint = "";
    CHECK(enc_err(openai, bad).reason == "request.voices.script_hint_invalid");
    bad.script_hint = std::string("a\0b", 3);
    CHECK(enc_err(openai, bad).reason == "request.voices.script_hint_invalid");
    bad.script_hint = std::string("\xFF", 1);
    CHECK(enc_err(openai, bad).reason == "request.voices.script_hint_invalid");
  }

  // CreateConsent.
  voices::CreateConsent cc;
  cc.name = "Alice Consent";
  cc.language = "en-US";
  cc.recording.bytes = bytes("REC");
  cc.filename = "consent.wav";
  cc.mime = "audio/wav";
  const auto cc_enc = enc_ok(openai, cc);
  CHECK(cc_enc.method == "POST" && cc_enc.path == "/v1/audio/voice_consents");
  CHECK(cc_enc.body.find("name=\"language\"\r\n\r\nen-US\r\n") != std::string::npos);
  CHECK(cc_enc.body.find("name=\"recording\"; filename=\"consent.wav\"\r\nContent-Type: audio/wav\r\n\r\nREC") != std::string::npos);
  const std::string long_tag(65, 'a');
  for (std::string_view tag : std::initializer_list<std::string_view>{
           "", "en_US", "-en", "en-", "en--US", "123", "1-2-3", "abcdefghi", "en-x",
           "en-1234567890", long_tag}) {
    auto bad = cc;
    bad.language = std::string(tag);
    CHECK(enc_err(openai, bad).reason == "request.voices.language_invalid");
  }
  for (std::string_view tag : {"en", "ko-KR", "zh-Hant-TW", "es-419"}) {
    auto ok = cc;
    ok.language = std::string(tag);
    (void)enc_ok(openai, ok);
  }
  // Multipart size limit check.
  {
    auto loaded_tight = descriptor::load_policy(
        std::string(config_defaults::descriptor_policy_json),
        [] {
          std::string s(config_defaults::codec_defaults_json);
          const auto rp = s.find(R"("request_bytes":)");
          const auto re = s.find(',', rp);
          if (rp != std::string::npos && re != std::string::npos) s.replace(rp, re - rp, R"("request_bytes":256)");
          return s;
        }());
    if (const auto* pol = std::get_if<descriptor::PolicySnapshot>(&loaded_tight)) {
      auto d_tight = descriptor::load(
          R"({"descriptor_version":1,"revision":1,"id":"tight","family":"openai.chat","connection":{"base_url":"https://api.openai.com","paths":{"buffered":"/v1/chat/completions","streaming":"/v1/chat/completions"}}})",
          *pol);
      CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(d_tight));
      auto big = sample;
      big.audio_sample.bytes = bytes(std::string(300, 'a'));
      CHECK(enc_err(std::get<descriptor::ValidatedDescriptor>(d_tight), big).reason == "request.voices.size_limit");
    }
  }

  // Other operations & pagination.
  CHECK(enc_ok(openai, voices::Get{"voice_1"}).path == "/v1/audio/voices/voice_1");
  CHECK(enc_ok(openai, voices::List{5, "v_a"}).path == "/v1/audio/voices?limit=5&after=v_a");
  CHECK(enc_err(openai, voices::List{0, ""}).reason == "request.voices.limit_invalid");
  CHECK(enc_err(openai, voices::List{1, std::string(4097, 'a')}).reason == "request.voices.cursor_invalid");
  CHECK(enc_ok(openai, voices::Delete{"voice_1"}).method == "DELETE");
  CHECK(enc_ok(openai, voices::GetConsent{"cons_1"}).path == "/v1/audio/voice_consents/cons_1");
  CHECK(enc_ok(openai, voices::ListConsents{2, "c_1"}).path == "/v1/audio/voice_consents?limit=2&after=c_1");
  const auto uc_enc = enc_ok(openai, voices::UpdateConsent{"cons_1", "Renamed"});
  CHECK(uc_enc.method == "POST" && uc_enc.path == "/v1/audio/voice_consents/cons_1" &&
        uc_enc.body == R"({"name":"Renamed"})");
  CHECK(enc_ok(openai, voices::DeleteConsent{"cons_1"}).path == "/v1/audio/voice_consents/cons_1");
}

void test_codec_and_client() {
  const auto openai = at(openai_origin);
  auto executor = std::make_shared<QueueExecutor>();
  auto wire = std::make_shared<ScriptTransport>();
  runtime::Options opts;
  opts.api_key = "synthetic-key";
  auto client = runtime::detail::ClientAccess::make(openai, opts, executor, wire);
  const auto run_for = [&] {
    runtime::RunOptions run;
    run.deadline = executor->now() + 10s;
    return run;
  };
  const auto call_sync = [&](auto req) {
    auto call = client.start(client.prepare(std::move(req), run_for()));
    executor->drain();
    return call.join();
  };

  // Billing is None for all 9 operations.
  for (std::string_view op : {"create", "get", "list", "delete", "consent_create", "consent_get",
                              "consent_list", "consent_update", "consent_delete"})
    CHECK(openai.policy()->endpoint_billing("voices", openai_origin, op) == descriptor::EndpointBilling::None);

  // Voice create & get + inspect outgoing Exchange::request.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"id":"voice_123","object":"audio.voice","name":"Narrator","type":"prompt","model":"auto","created_at":1700000010})");
  };
  {
    voices::Create req;
    req.mode = voices::Mode::Prompt;
    req.name = "Narrator";
    req.prompt = "Calm";
    auto out = call_sync(req);
    CHECK(std::holds_alternative<voices::Voice>(out));
    const auto& v = std::get<voices::Voice>(out);
    CHECK(v.id == "voice_123" && v.name == "Narrator" && v.type == "prompt" && v.model == "auto" &&
          v.created_at == 1700000010ULL && v.raw);
    const auto& ex = wire->exchanges.back()->request;
    CHECK(ex.method == "POST" && ex.url == "https://api.openai.com/v1/audio/voices" &&
          header(ex, "Content-Type") == "application/json" &&
          header(ex, "Authorization") == "Bearer synthetic-key");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"voice_other","name":"Other"})"); };
  {
    auto out = call_sync(voices::Get{"voice_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "voices.voice.id_mismatch");
  }

  // Voices list.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"object":"list","data":[{"id":"voice_1","name":"One"}],"first_id":"voice_1","last_id":"voice_1","has_more":true})");
  };
  {
    auto out = call_sync(voices::List{});
    CHECK(std::holds_alternative<voices::Page>(out));
    const auto& p = std::get<voices::Page>(out);
    CHECK(p.voices.size() == 1 && p.voices[0].id == "voice_1" && p.voices[0].raw && p.has_more && p.next == "voice_1");
  }

  // Consent prefers "name" and falls back to "label".
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"cons_1","label":"Fallback Label","language":"en-US","created_at":1700000020})");
  };
  {
    auto out = call_sync(voices::GetConsent{"cons_1"});
    CHECK(std::holds_alternative<voices::VoiceConsent>(out));
    const auto& c = std::get<voices::VoiceConsent>(out);
    CHECK(c.id == "cons_1" && c.name == "Fallback Label" && c.language == "en-US" && c.created_at == 1700000020ULL);
  }
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"cons_1","name":"Primary Name","label":"Ignored Label","language":"ko-KR"})");
  };
  {
    auto out = call_sync(voices::UpdateConsent{"cons_1", "Primary Name"});
    CHECK(std::holds_alternative<voices::VoiceConsent>(out));
    CHECK(std::get<voices::VoiceConsent>(out).name == "Primary Name");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"cons_other","name":"Wrong"})"); };
  {
    auto out = call_sync(voices::GetConsent{"cons_1"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "voices.consent.id_mismatch");
  }

  // Consent list & missing cursor check.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"object":"list","data":[{"id":"cons_1","label":"L","language":"en"}],"last_id":"cons_1","has_more":false})");
  };
  {
    auto out = call_sync(voices::ListConsents{});
    CHECK(std::holds_alternative<voices::Page>(out));
    const auto& p = std::get<voices::Page>(out);
    CHECK(p.consents.size() == 1 && p.consents[0].name == "L" && p.consents[0].raw && !p.has_more && p.next.empty());
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"object":"list","data":[],"has_more":true})"); };
  {
    auto out = call_sync(voices::ListConsents{});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "voices.page.cursor_missing");
  }

  // Delete voice and consent (200 JSON, omitted id, 204 empty, invalid cases).
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"voice_123","deleted":true})"); };
  {
    auto out = call_sync(voices::Delete{"voice_123"});
    CHECK(std::holds_alternative<voices::Deleted>(out));
    CHECK(std::get<voices::Deleted>(out).id == "voice_123");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"deleted":true,"extra":"kept"})"); };
  {
    auto out = call_sync(voices::DeleteConsent{"cons_1"});
    CHECK(std::holds_alternative<voices::Deleted>(out));
    const auto& del = std::get<voices::Deleted>(out);
    CHECK(del.id == "cons_1" && del.deleted);
    bool kept_extra = false;
    for (const auto& ev : del.raw_events)
      if (ev.type == "voices.response" && ev.payload &&
          ev.payload->root().get("extra").as_string() == "kept")
        kept_extra = true;
    CHECK(kept_extra);
  }
  wire->script = [](Exchange& e) { e.reply(204, "application/json", ""); };
  {
    auto out = call_sync(voices::Delete{"voice_123"});
    CHECK(std::holds_alternative<voices::Deleted>(out));
    CHECK(std::get<voices::Deleted>(out).id == "voice_123");
  }
  wire->script = [](Exchange& e) { e.reply(204, "application/json", "extra"); };
  {
    auto out = call_sync(voices::Delete{"voice_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "voices.delete.unconfirmed");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"error":{"message":"fail"}})"); };
  {
    auto out = call_sync(voices::Get{"voice_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.kind == ErrorKind::RemoteFailure);
    CHECK(std::get<Failure>(out).error.reason == "voices.response.remote_error");
  }
  // Direct codec checks: 202, 200 empty, deleted:false, mismatch, non-object, abnormal close, max_parts, small budget, fail-closed typed_*.
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Deleted, "v1");
    endpoints::Close close;
    close.status = 202;
    CHECK(!codec.buffered(R"({"id":"v1","deleted":true})", close));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.delete.unconfirmed");
  }
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Deleted, "v1");
    CHECK(!codec.buffered("", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.delete.unconfirmed");
  }
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Deleted, "v1");
    CHECK(!codec.buffered(R"({"id":"v1","deleted":false})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.delete.unconfirmed");
  }
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Deleted, "v1");
    CHECK(!codec.buffered(R"({"id":"v2","deleted":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.delete.unconfirmed");
  }
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Voice, "");
    CHECK(!codec.buffered("[]", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.response.not_object");
  }
  {
    Accumulator acc;
    voices::Codec codec(openai, acc, voices::Codec::Kind::Voice, "");
    endpoints::Close close;
    close.normal = false;
    close.error = ErrorKind::Truncated;
    CHECK(!codec.buffered("{}", close));
    CHECK(std::get<Failure>(*acc.outcome()).error.kind == ErrorKind::Truncated);
  }
  {
    SemanticLimits lim;
    lim.max_parts = 1;
    Accumulator acc(lim);
    voices::Codec codec(openai, acc, voices::Codec::Kind::Voices, "", lim);
    CHECK(!codec.buffered(R"({"data":[{"id":"v1"},{"id":"v2"}]})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "voices.page.limit");
  }
  {
    SemanticLimits lim;
    lim.max_content_bytes = 64;
    lim.max_json_depth = 2;
    Accumulator acc(lim);
    voices::Codec codec(openai, acc, voices::Codec::Kind::Voice, "");
    CHECK(codec.buffered(R"({"id":"v1"})", {}));
    CHECK(std::holds_alternative<voices::Voice>(voices::typed_voice(*acc.outcome())));
  }
  {
    sp::Completion empty{};
    CHECK(std::holds_alternative<Failure>(voices::typed_voice(empty)));
    CHECK(std::holds_alternative<Failure>(voices::typed_consent(empty)));
    CHECK(std::holds_alternative<Failure>(voices::typed_page(empty)));
    CHECK(std::holds_alternative<Failure>(voices::typed_deleted(empty)));
    voices::Deleted d{};
    CHECK(!d.deleted);
  }
}
}  // namespace

int main() {
  try {
    test_encode_and_validation();
    test_codec_and_client();
    std::cout << "voices_properties passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
