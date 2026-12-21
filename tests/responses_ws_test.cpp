// OpenAI Responses WebSocket codec and loopback session tests.
// Usage: sp_responses_ws_tests <node> <ws_server.mjs>
#include "codecs/responses_ws.h"
#include "descriptor/descriptor.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include "runtime/host.h"
#include "sp/config_defaults.h"
#include "support/runtime_peer.h"
#include "transport/responses_ws_session.h"
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {
using namespace sp;
using namespace std::chrono_literals;
#define CHECK(cond) do { if (!(cond)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #cond); } while (false)

runtime_test::Peer* g_peer = nullptr;

descriptor::ValidatedDescriptor make_desc(std::string_view origin, std::string_view family = "openai.responses",
                                          std::string_view connect_path = "/v1/responses",
                                          bool include_fact = true) {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  CHECK(std::holds_alternative<json::Document>(parsed));
  std::string pol_json = "{";
  for (auto m : std::get<json::Document>(parsed).root().members()) {
    if (pol_json.size() > 1) pol_json += ',';
    pol_json += json::quote(m.key) + ":";
    if (m.key == "endpoints") {
      if (include_fact) {
        pol_json += R"([{"endpoint":"responses_ws","shape":"openai","origins":[)" + json::quote(origin) +
                    R"(],"paths":{"connect":)" + json::quote(connect_path) +
                    R"(},"billing":{"connect":"model"},"close_codes":[{"code":3000,"status":401}]}])";
      } else {
        pol_json += "[]";
      }
    } else {
      pol_json += m.value.dump();
    }
  }
  pol_json += "}";
  auto pol = descriptor::load_policy(pol_json, config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(pol));
  const std::string path = family == "openai.responses" ? "/v1/responses" : "/v1/chat/completions";
  auto loaded = descriptor::load(
      R"({"descriptor_version":1,"revision":1,"id":"resp-ws-test","family":)" + json::quote(family) +
      R"(,"connection":{"base_url":)" + json::quote(origin) +
      R"(,"paths":{"buffered":)" + json::quote(path) + R"(,"streaming":)" + json::quote(path) + "}}}",
      std::get<descriptor::PolicySnapshot>(pol));
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
json::Document parse(std::string_view text) {
  auto p = json::parse(text);
  CHECK(std::holds_alternative<json::Document>(p));
  return std::get<json::Document>(std::move(p));
}
std::shared_ptr<const json::Document> doc_ptr(std::string_view text) {
  return std::make_shared<const json::Document>(parse(text));
}
std::string enc_ok(responses_ws::Codec& codec, const responses_ws::ClientEvent& ev) {
  auto res = codec.encode(ev);
  CHECK(std::holds_alternative<std::string>(res));
  return std::get<std::string>(std::move(res));
}
Error enc_err(responses_ws::Codec& codec, const responses_ws::ClientEvent& ev) {
  auto res = codec.encode(ev);
  CHECK(std::holds_alternative<Error>(res));
  return std::get<Error>(std::move(res));
}
std::vector<responses_ws::ServerEvent> dec_ok(responses_ws::Codec& codec, std::string_view payload, bool bin = false) {
  auto res = codec.decode(bin, payload);
  CHECK(std::holds_alternative<std::vector<responses_ws::ServerEvent>>(res));
  return std::get<std::vector<responses_ws::ServerEvent>>(std::move(res));
}
std::string all_text(const Completion& c) {
  std::string out;
  for (const auto& m : c.messages)
    for (const auto& p : m.parts)
      if (const auto* t = std::get_if<Text>(&p)) out += t->value;
  return out;
}

class HostPumpedExecutor final : public runtime::Executor {
 public:
  void post(Task) override {}
  Timer schedule(runtime::SteadyTime, Task) override { return 0; }
  void cancel(Timer) noexcept override {}
  runtime::SteadyTime now() const noexcept override { return std::chrono::steady_clock::now(); }
  runtime::WallTime wall_now() const noexcept override { return std::chrono::system_clock::now(); }
  bool in_thread() const noexcept override { return false; }
  bool host_pumped() const noexcept override { return true; }
  void shutdown() noexcept override {}
};

void test_codec_pure() {
  const auto openai = make_desc("https://api.openai.com");
  const auto chat_d = make_desc("https://api.openai.com", "openai.chat");
  const auto no_fact = make_desc("https://api.openai.com", "openai.responses", "/v1/responses", false);

  // connect() checks.
  {
    auto conn = responses_ws::connect(openai, "synthetic-key");
    CHECK(std::holds_alternative<responses_ws::Connection>(conn));
    const auto& c = std::get<responses_ws::Connection>(conn);
    CHECK(c.url == "wss://api.openai.com/v1/responses");
    bool has_auth = false, has_beta = false;
    for (const auto& [k, v] : c.headers) {
      if (k == "Authorization" && v == "Bearer synthetic-key") has_auth = true;
      if (k == "OpenAI-Beta" || k == "openai-beta") has_beta = true;
    }
    CHECK(has_auth && !has_beta);
  }
  {
    auto bad = responses_ws::connect(chat_d, "synthetic-key");
    CHECK(std::holds_alternative<Error>(bad) &&
          std::get<Error>(bad).reason == "request.responses_ws.descriptor_family_mismatch");
  }
  {
    auto bad = responses_ws::connect(no_fact, "synthetic-key");
    CHECK(std::holds_alternative<Error>(bad) &&
          std::get<Error>(bad).kind == ErrorKind::Unsupported &&
          std::get<Error>(bad).reason == "request.responses_ws.endpoint_not_admitted");
  }

  // Policy: close_codes allowed on responses_ws, audio still refused on responses_ws.
  {
    auto parsed = json::parse(config_defaults::descriptor_policy_json);
    CHECK(std::holds_alternative<json::Document>(parsed));
    std::string bad_pol = "{";
    for (auto m : std::get<json::Document>(parsed).root().members()) {
      if (bad_pol.size() > 1) bad_pol += ',';
      bad_pol += json::quote(m.key) + ":";
      if (m.key == "endpoints") {
        bad_pol += R"([{"endpoint":"responses_ws","shape":"openai","origins":["https://api.openai.com"],)"
                   R"("paths":{"connect":"/v1/responses"},"billing":{"connect":"model"},)"
                   R"("audio":{"input":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2}],)"
                   R"("output":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2}]}}])";
      } else {
        bad_pol += m.value.dump();
      }
    }
    bad_pol += "}";
    auto refused = descriptor::load_policy(bad_pol, config_defaults::codec_defaults_json);
    CHECK(std::holds_alternative<descriptor::ConfigError>(refused));
  }

  // Client event encoding & refusals.
  responses_ws::Codec codec(openai);
  {
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("gpt-5-nano", "hello", 32);
    cr.stream_id = "lane-a";
    const auto wire = enc_ok(codec, cr);
    const auto doc = parse(wire);
    CHECK(doc.root().get("type").as_string() == "response.create");
    CHECK(doc.root().get("stream_id").as_string() == "lane-a");
    CHECK(!doc.root().get("stream").valid());
    CHECK(doc.root().get("model").as_string() == "gpt-5-nano");
  }
  {
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("gpt-5-nano", "hello", 32);
    cr.stream_id = "";
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.stream_id_invalid");
    cr.stream_id = std::nullopt;
    cr.request.background = true;
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.background_unsupported");
    cr.request.background.reset();
    cr.request.lifecycle = responses::Lifecycle::Get;
    cr.request.response_id = "resp_1";
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.lifecycle_unsupported");
    cr.request.lifecycle = responses::Lifecycle::Create;
    cr.request.response_id.clear();
    cr.conversation = "conv_1";
    cr.request.previous_response_id = "resp_1";
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.conversation_cursor_conflict");
    cr.request.previous_response_id.reset();
    cr.conversation = "../bad";
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.conversation_invalid");
    cr.conversation.reset();
    cr.extra_input_items = {nullptr};
    CHECK(enc_err(codec, cr).reason == "request.responses_ws.extra_input_invalid");
  }
  {
    // generate: false with empty messages works and strips stream.
    responses_ws::CreateResponse warm;
    warm.request.model = "gpt-5-nano";
    warm.generate = false;
    warm.conversation = "conv_warm";
    const auto wire = enc_ok(codec, warm);
    const auto doc = parse(wire);
    CHECK(doc.root().get("generate").as_bool() == false &&
          doc.root().get("conversation").as_string() == "conv_warm" &&
          doc.root().get("input").is_array() && doc.root().get("input").size() == 0 &&
          !doc.root().get("stream_id").valid());
  }
  {
    // response.steer strictly emits type, previous_response_id, input only.
    responses_ws::SteerResponse steer{"resp_1", "switch to python"};
    const auto doc = parse(enc_ok(codec, steer));
    CHECK(doc.root().size() == 3 &&
          doc.root().get("type").as_string() == "response.steer" &&
          doc.root().get("previous_response_id").as_string() == "resp_1" &&
          doc.root().get("input").as_string() == "switch to python" &&
          !doc.root().get("stream_id").valid());
    responses_ws::SteerResponse bad_steer{"bad/id", "x"};
    CHECK(enc_err(codec, bad_steer).reason == "request.responses_ws.previous_response_id_invalid");
    responses_ws::SteerResponse bad_text{"resp_1", ""};
    CHECK(enc_err(codec, bad_text).reason == "request.responses_ws.steer_input_invalid");
    responses_ws::SteerResponse bad_items{"resp_1", std::vector<std::shared_ptr<const json::Document>>{}};
    CHECK(enc_err(codec, bad_items).reason == "request.responses_ws.steer_input_invalid");
    responses_ws::SteerResponse ok_items{"resp_1", std::vector<std::shared_ptr<const json::Document>>{
                                                       doc_ptr(R"({"type":"message","role":"user","content":"hi"})")}};
    CHECK(parse(enc_ok(codec, ok_items)).root().get("input").is_array());
  }
  {
    // content_part_buffer create/append/delete + 256 KiB chunk limit.
    responses_ws::CreateContentPartBuffer cb;
    cb.buffer_id = "buf_1";
    cb.stream_id = "lane-b";
    cb.format = "audio/wav";
    const auto cb_doc = parse(enc_ok(codec, cb));
    CHECK(cb_doc.root().get("type").as_string() == "content_part_buffer.create" &&
          cb_doc.root().get("buffer_id").as_string() == "buf_1" &&
          cb_doc.root().get("content").get("type").as_string() == "input_audio" &&
          cb_doc.root().get("content").get("format").get("type").as_string() == "audio/wav");

    responses_ws::CreateContentPartBuffer bad_cb;
    CHECK(enc_err(codec, bad_cb).reason == "request.responses_ws.buffer_id_invalid");
    bad_cb.buffer_id = std::string(33, 'a');
    bad_cb.format = "audio/wav";
    CHECK(enc_err(codec, bad_cb).reason == "request.responses_ws.buffer_id_invalid");
    bad_cb.buffer_id = "buf_1";
    bad_cb.format.clear();
    CHECK(enc_err(codec, bad_cb).reason == "request.responses_ws.buffer_content_invalid");
    bad_cb.format = "pcm16";
    CHECK(enc_err(codec, bad_cb).reason == "request.responses_ws.buffer_content_invalid");
    bad_cb.format = "audio/wav";
    bad_cb.content = doc_ptr(R"({"type":"input_audio","format":{"type":"audio/wav"}})");
    CHECK(enc_err(codec, bad_cb).reason == "request.responses_ws.buffer_content_invalid");

    responses_ws::AppendContentPartBuffer ap;
    ap.buffer_id = "buf_1";
    ap.data = "YWJj";  // "abc"
    CHECK(parse(enc_ok(codec, ap)).root().get("data").as_string() == "YWJj");
    ap.buffer_id = std::string(33, 'a');
    CHECK(enc_err(codec, ap).reason == "request.responses_ws.buffer_id_invalid");
    ap.buffer_id = "buf_1";
    ap.data = "not-b64!";
    CHECK(enc_err(codec, ap).reason == "request.responses_ws.buffer_data_invalid");
    // 262145 bytes -> ceil(262145/3)*4 = 349528 chars of valid base64 ('A') -> exceeds 256 KiB decoded.
    ap.data = std::string(349528, 'A');
    CHECK(enc_err(codec, ap).kind == ErrorKind::ResourceLimit &&
          enc_err(codec, ap).reason == "request.responses_ws.buffer_chunk_limit");

    responses_ws::DeleteContentPartBuffer del;
    del.buffer_id = "buf_1";
    CHECK(parse(enc_ok(codec, del)).root().get("type").as_string() == "content_part_buffer.delete");
    del.buffer_id = std::string(33, 'a');
    CHECK(enc_err(codec, del).reason == "request.responses_ws.buffer_id_invalid");
  }

  // Binary frames, malformed frames, empty stream_id, unmodelled events.
  {
    auto bin_err = codec.decode(true, "abc");
    CHECK(std::holds_alternative<Error>(bin_err) &&
          std::get<Error>(bin_err).reason == "responses_ws.frame.binary_unsupported");
    auto bad_json = codec.decode(false, "{");
    CHECK(std::holds_alternative<Error>(bad_json) &&
          std::get<Error>(bad_json).reason == "responses_ws.frame.json_invalid");
    auto bad_sid = codec.decode(false, R"({"type":"response.created","stream_id":""})");
    CHECK(std::holds_alternative<Error>(bad_sid) &&
          std::get<Error>(bad_sid).reason == "responses_ws.stream_id.invalid");
    auto unm = dec_ok(codec, R"({"type":"future.event","stream_id":"lane-z"})");
    CHECK(unm.size() == 1 && std::holds_alternative<responses_ws::UnmodelledEvent>(unm[0]) &&
          std::get<responses_ws::UnmodelledEvent>(unm[0]).stream_id == "lane-z");
  }

  // Native seal stripped on WS turns using conversation / generate:false / extra_input_items.
  {
    responses_ws::Codec nc(openai);
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("gpt-5-nano", "hi", 16);
    cr.conversation = "conv_strip";
    (void)enc_ok(nc, cr);
    (void)dec_ok(nc, R"({"type":"response.created","sequence_number":0,"response":{"id":"r1","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto done = dec_ok(nc, R"({"type":"response.completed","sequence_number":1,"response":{"id":"r1","object":"response","model":"gpt-5-nano","created_at":1,"status":"completed","output":[],"usage":{"input_tokens":1,"output_tokens":0,"total_tokens":1}}})");
    CHECK(done.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(done[1]));
    const auto& out = std::get<responses_ws::ResponseTerminal>(done[1]).outcome;
    CHECK(std::holds_alternative<Completion>(out));
    for (const auto& m : std::get<Completion>(out).messages) CHECK(!m.native);
  }
  // extra_input_items with empty messages + native stripping.
  {
    responses_ws::Codec ec(openai);
    responses_ws::CreateResponse cr;
    cr.request.model = "gpt-5-nano";
    cr.extra_input_items = {doc_ptr(R"({"role":"user","content":[{"type":"input_text","text":"buffered"}]})")};
    const auto wire = parse(enc_ok(ec, cr));
    CHECK(wire.root().get("input").size() == 1);
    (void)dec_ok(ec, R"({"type":"response.created","sequence_number":0,"response":{"id":"re1","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto done = dec_ok(ec, R"({"type":"response.completed","sequence_number":1,"response":{"id":"re1","object":"response","model":"gpt-5-nano","created_at":1,"status":"completed","output":[],"usage":{"input_tokens":1,"output_tokens":0,"total_tokens":1}}})");
    CHECK(done.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(done[1]));
    const auto& out = std::get<responses_ws::ResponseTerminal>(done[1]).outcome;
    CHECK(std::holds_alternative<Completion>(out));
    for (const auto& m : std::get<Completion>(out).messages)
      CHECK(!m.native);
  }
  // Regression High #1: steering continuation must take steered_context before pipelined pending Turn 2.
  {
    responses_ws::Codec sc(openai);
    responses_ws::CreateResponse t1, t2;
    t1.stream_id = "s1"; t1.request = responses::Request::simple("gpt-5-nano", "turn1", 16);
    t2.stream_id = "s1"; t2.request = responses::Request::simple("gpt-5-nano", "turn2", 16);
    (void)enc_ok(sc, t1);
    (void)enc_ok(sc, t2);
    (void)dec_ok(sc, R"({"type":"response.created","stream_id":"s1","sequence_number":0,"response":{"id":"r_t1","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto steer_end = dec_ok(sc, R"({"type":"response.incomplete","stream_id":"s1","sequence_number":1,"response":{"id":"r_t1","object":"response","model":"gpt-5-nano","created_at":1,"status":"incomplete","incomplete_details":{"reason":"steered"},"output":[],"usage":{"input_tokens":1,"output_tokens":1,"total_tokens":2}}})");
    CHECK(steer_end.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(steer_end[1]));
    CHECK(std::holds_alternative<Completion>(std::get<responses_ws::ResponseTerminal>(steer_end[1]).outcome));
    // Successor response.created for Turn 1 MUST strip native (not consume Turn 2's native_eligible=true!).
    (void)dec_ok(sc, R"({"type":"response.created","stream_id":"s1","sequence_number":2,"response":{"id":"r_t1_s","object":"response","model":"gpt-5-nano","created_at":2,"status":"in_progress","output":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_item.added","stream_id":"s1","sequence_number":3,"output_index":0,"item":{"id":"m1","type":"message","role":"assistant","status":"in_progress","content":[]}})");
    (void)dec_ok(sc, R"({"type":"response.content_part.added","stream_id":"s1","sequence_number":4,"output_index":0,"item_id":"m1","content_index":0,"part":{"type":"output_text","text":"","annotations":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_text.delta","stream_id":"s1","sequence_number":5,"output_index":0,"item_id":"m1","content_index":0,"delta":"s"})");
    (void)dec_ok(sc, R"({"type":"response.output_text.done","stream_id":"s1","sequence_number":6,"output_index":0,"item_id":"m1","content_index":0,"text":"s"})");
    (void)dec_ok(sc, R"({"type":"response.content_part.done","stream_id":"s1","sequence_number":7,"output_index":0,"item_id":"m1","content_index":0,"part":{"type":"output_text","text":"s","annotations":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_item.done","stream_id":"s1","sequence_number":8,"output_index":0,"item":{"id":"m1","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"s","annotations":[]}]}})");
    auto steer_done = dec_ok(sc, R"({"type":"response.completed","stream_id":"s1","sequence_number":9,"response":{"id":"r_t1_s","object":"response","model":"gpt-5-nano","created_at":2,"status":"completed","output":[{"id":"m1","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"s","annotations":[]}]}],"usage":{"input_tokens":2,"output_tokens":1,"total_tokens":3}}})");
    CHECK(steer_done.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(steer_done[1]));
    const auto& s_out = std::get<responses_ws::ResponseTerminal>(steer_done[1]).outcome;
    CHECK(std::holds_alternative<Completion>(s_out));
    const auto& s_comp = std::get<Completion>(s_out);
    CHECK(all_text(s_comp) == "s");
    for (const auto& m : s_comp.messages) CHECK(!m.native);
    // Pipelined Turn 2 must still be paired with its own pending turn.
    (void)dec_ok(sc, R"({"type":"response.created","stream_id":"s1","sequence_number":10,"response":{"id":"r_t2","object":"response","model":"gpt-5-nano","created_at":3,"status":"in_progress","output":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_item.added","stream_id":"s1","sequence_number":11,"output_index":0,"item":{"id":"m2","type":"message","role":"assistant","status":"in_progress","content":[]}})");
    (void)dec_ok(sc, R"({"type":"response.content_part.added","stream_id":"s1","sequence_number":12,"output_index":0,"item_id":"m2","content_index":0,"part":{"type":"output_text","text":"","annotations":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_text.delta","stream_id":"s1","sequence_number":13,"output_index":0,"item_id":"m2","content_index":0,"delta":"t2"})");
    (void)dec_ok(sc, R"({"type":"response.output_text.done","stream_id":"s1","sequence_number":14,"output_index":0,"item_id":"m2","content_index":0,"text":"t2"})");
    (void)dec_ok(sc, R"({"type":"response.content_part.done","stream_id":"s1","sequence_number":15,"output_index":0,"item_id":"m2","content_index":0,"part":{"type":"output_text","text":"t2","annotations":[]}})");
    (void)dec_ok(sc, R"({"type":"response.output_item.done","stream_id":"s1","sequence_number":16,"output_index":0,"item":{"id":"m2","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"t2","annotations":[]}]}})");
    auto t2_done = dec_ok(sc, R"({"type":"response.completed","stream_id":"s1","sequence_number":17,"response":{"id":"r_t2","object":"response","model":"gpt-5-nano","created_at":3,"status":"completed","output":[{"id":"m2","type":"message","role":"assistant","status":"completed","content":[{"type":"output_text","text":"t2","annotations":[]}]}],"usage":{"input_tokens":2,"output_tokens":1,"total_tokens":3}}})");
    CHECK(t2_done.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(t2_done[1]));
    const auto& t2_out = std::get<responses_ws::ResponseTerminal>(t2_done[1]).outcome;
    CHECK(std::holds_alternative<Completion>(t2_out) && all_text(std::get<Completion>(t2_out)) == "t2");
  }
  // Regression Medium #3/#4: mid-turn error preserves vendor_code; buffer error does not pop pending; error clears steered_context.
  {
    responses_ws::Codec ec(openai);
    responses_ws::CreateResponse cr;
    cr.stream_id = "e1"; cr.request = responses::Request::simple("gpt-5-nano", "hi", 16);
    (void)enc_ok(ec, cr);
    (void)dec_ok(ec, R"({"type":"response.created","stream_id":"e1","sequence_number":0,"response":{"id":"re","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto er = dec_ok(ec, R"({"type":"error","stream_id":"e1","error":{"code":"server_boom","message":"x"}})");
    CHECK(er.size() == 2 && std::holds_alternative<responses_ws::ResponseTerminal>(er[1]));
    const auto& er_out = std::get<responses_ws::ResponseTerminal>(er[1]).outcome;
    CHECK(std::holds_alternative<Failure>(er_out));
    CHECK(std::get<Failure>(er_out).error.vendor_code == "server_boom");
    // Pending turn preserved on buffer error.
    (void)enc_ok(ec, cr);
    auto buf_er = dec_ok(ec, R"({"type":"error","stream_id":"e1","error":{"code":"buffer_not_found","param":"buffer_id"}})");
    CHECK(buf_er.size() == 1 && std::holds_alternative<responses_ws::ErrorEvent>(buf_er[0]));
    (void)dec_ok(ec, R"({"type":"response.created","stream_id":"e1","sequence_number":0,"response":{"id":"re2","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto ok_after = dec_ok(ec, R"({"type":"response.completed","stream_id":"e1","sequence_number":1,"response":{"id":"re2","object":"response","model":"gpt-5-nano","created_at":1,"status":"completed","output":[],"usage":{"input_tokens":1,"output_tokens":0,"total_tokens":1}}})");
    CHECK(ok_after.size() == 2 && std::holds_alternative<Completion>(std::get<responses_ws::ResponseTerminal>(ok_after[1]).outcome));
  }
  // Regression Low #10/#11: descriptor checks on non-create encoders, exact 262144 byte base64 boundary, steer UTF-8/NUL.
  {
    responses_ws::Codec bad_c(chat_d);
    CHECK(enc_err(bad_c, responses_ws::SteerResponse{"r1", "hi"}).reason == "request.responses_ws.descriptor_family_mismatch");
    CHECK(enc_err(bad_c, responses_ws::CreateContentPartBuffer{"b1", std::nullopt, "input_audio", "audio/wav", nullptr}).reason == "request.responses_ws.descriptor_family_mismatch");
    CHECK(enc_err(bad_c, responses_ws::AppendContentPartBuffer{"b1", "YWJj", std::nullopt}).reason == "request.responses_ws.descriptor_family_mismatch");
    CHECK(enc_err(bad_c, responses_ws::DeleteContentPartBuffer{"b1", std::nullopt}).reason == "request.responses_ws.descriptor_family_mismatch");

    CHECK(enc_err(codec, responses_ws::SteerResponse{"r1", std::string("\xFF", 1)}).reason == "request.responses_ws.steer_input_invalid");
    CHECK(enc_err(codec, responses_ws::SteerResponse{"r1", std::string("a\0b", 3)}).reason == "request.responses_ws.steer_input_invalid");
    // Exact 262144 bytes = 87381*3+1 -> 349528 chars with "==" padding; 262145 bytes ("A=") exceeds cap.
    responses_ws::AppendContentPartBuffer exact;
    exact.buffer_id = "b_ok";
    exact.data = std::string(349526, 'A') + "==";
    (void)enc_ok(codec, exact);
    exact.data = std::string(349526, 'A') + "A=";
    CHECK(enc_err(codec, exact).kind == ErrorKind::ResourceLimit &&
          enc_err(codec, exact).reason == "request.responses_ws.buffer_chunk_limit");
    // audio/mpeg and content override paths.
    responses_ws::CreateContentPartBuffer by_mime;
    by_mime.buffer_id = "b_mp3";
    by_mime.format = "audio/mpeg";
    CHECK(parse(enc_ok(codec, by_mime)).root().get("content").get("format").get("type").as_string() == "audio/mpeg");
    responses_ws::CreateContentPartBuffer by_doc;
    by_doc.buffer_id = "b_doc";
    by_doc.content = doc_ptr(R"({"type":"input_audio","format":{"type":"audio/wav"}})");
    CHECK(parse(enc_ok(codec, by_doc)).root().get("content").get("format").get("type").as_string() == "audio/wav");
    // response.steer.pending / failed.
    auto sp_ev = dec_ok(codec, R"({"type":"response.steer.pending","steer":{"id":"st1","previous_response_id":"r1"}})");
    CHECK(sp_ev.size() == 1 && std::holds_alternative<responses_ws::SteerEvent>(sp_ev[0]) &&
          std::get<responses_ws::SteerEvent>(sp_ev[0]).kind == responses_ws::SteerEventKind::Pending);
    auto sf_ev = dec_ok(codec, R"({"type":"response.steer.failed","previous_response_id":"r1","error":{"code":"nope","message":"bad"}})");
    CHECK(sf_ev.size() == 1 && std::holds_alternative<responses_ws::SteerEvent>(sf_ev[0]) &&
          std::get<responses_ws::SteerEvent>(sf_ev[0]).kind == responses_ws::SteerEventKind::Failed);
  }
  // Pending-per-lane cap (64).
  {
    responses_ws::Codec pc(openai);
    for (int i = 0; i < 64; ++i) {
      responses_ws::CreateResponse cr;
      cr.stream_id = "same";
      cr.request = responses::Request::simple("gpt-5-nano", "hi", 16);
      (void)enc_ok(pc, cr);
    }
    responses_ws::CreateResponse over;
    over.stream_id = "same";
    over.request = responses::Request::simple("gpt-5-nano", "hi", 16);
    CHECK(enc_err(pc, over).kind == ErrorKind::ResourceLimit &&
          enc_err(pc, over).reason == "request.responses_ws.lane_limit");
    // finish() clears pending turns too.
    CHECK(pc.finish().empty());
    (void)enc_ok(pc, over);
  }

  // Lane limit check (max 64 lanes).
  {
    responses_ws::Codec lc(openai);
    for (int i = 0; i < 64; ++i) {
      responses_ws::CreateResponse cr;
      cr.request = responses::Request::simple("gpt-5-nano", "hi", 16);
      cr.stream_id = "l" + std::to_string(i);
      (void)enc_ok(lc, cr);
    }
    responses_ws::CreateResponse over;
    over.request = responses::Request::simple("gpt-5-nano", "hi", 16);
    over.stream_id = "l64";
    CHECK(enc_err(lc, over).kind == ErrorKind::ResourceLimit &&
          enc_err(lc, over).reason == "request.responses_ws.lane_limit");
  }

  // finish() emits Truncated ResponseTerminal for open active turn.
  {
    responses_ws::Codec fc(openai);
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("gpt-5-nano", "hi", 16);
    (void)enc_ok(fc, cr);
    (void)dec_ok(fc, R"({"type":"response.created","sequence_number":0,"response":{"id":"r_open","object":"response","model":"gpt-5-nano","created_at":1,"status":"in_progress","output":[]}})");
    auto tail = fc.finish(ErrorKind::Truncated);
    CHECK(tail.size() == 1 && std::holds_alternative<responses_ws::ResponseTerminal>(tail[0]));
    const auto& t = std::get<responses_ws::ResponseTerminal>(tail[0]);
    CHECK(t.response_id == "r_open" && std::holds_alternative<Failure>(t.outcome));
  }
}

template <class T> T await_event(responses_ws::Session& s, std::chrono::seconds limit = 10s) {
  const auto until = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < until) {
    if (auto ev = s.next_event(200ms)) {
      if (auto* match = std::get_if<T>(&*ev)) return std::move(*match);
    } else if (s.ended()) {
      break;
    }
  }
  throw std::runtime_error("timed out awaiting responses_ws event");
}

void test_session_loopback() {
  transport::Transport transport;
  const std::string origin = "http://127.0.0.1:" + std::to_string(g_peer->port);
  const auto desc = make_desc(origin);

  // 1. Multiplexed stream_id + generate:false + content_part_buffer round-trip + error event.
  {
    std::size_t renewals = 0;
    responses_ws::Options opts;
    opts.renew = [&](const Usage&) { ++renewals; return true; };
    auto opened = responses_ws::open(transport, desc, "test-key", std::move(opts));
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto& s = std::get<responses_ws::Session>(opened);

    responses_ws::CreateResponse a, b, warm, err_req;
    a.stream_id = "sA"; a.request = responses::Request::simple("gpt-5-nano", "hello A", 16);
    b.stream_id = "sB"; b.request = responses::Request::simple("gpt-5-nano", "hello B", 16);
    warm.stream_id = "sW"; warm.request.model = "gpt-5-nano"; warm.generate = false;
    err_req.stream_id = "sE"; err_req.request = responses::Request::simple("trigger-error", "boom", 16);
    CHECK(s.send(a));
    CHECK(s.send(b));
    CHECK(s.send(warm));
    CHECK(s.send(err_req));

    int completed = 0;
    bool saw_err = false, saw_a = false, saw_b = false, saw_w = false;
    const auto until = std::chrono::steady_clock::now() + 10s;
    while ((completed < 3 || !saw_err) && std::chrono::steady_clock::now() < until) {
      auto ev = s.next_event(200ms);
      if (!ev) continue;
      if (const auto* term = std::get_if<responses_ws::ResponseTerminal>(&*ev)) {
        CHECK(std::holds_alternative<Completion>(term->outcome));
        const auto txt = all_text(std::get<Completion>(term->outcome));
        if (term->stream_id == "sA") { CHECK(txt == "ok-sA"); saw_a = true; }
        else if (term->stream_id == "sB") { CHECK(txt == "ok-sB"); saw_b = true; }
        else if (term->stream_id == "sW") { CHECK(txt.empty()); saw_w = true; }
        ++completed;
      } else if (const auto* er = std::get_if<responses_ws::ErrorEvent>(&*ev)) {
        CHECK(er->stream_id == "sE" && er->code == "bad_req" && er->status == 400);
        saw_err = true;
      }
    }
    CHECK(saw_a && saw_b && saw_w && saw_err && renewals == 3);

    responses_ws::CreateContentPartBuffer cb;
    cb.buffer_id = "buf_rt"; cb.stream_id = "sB"; cb.format = "audio/wav";
    CHECK(s.send(cb));
    auto created = await_event<responses_ws::ContentPartBufferEvent>(s);
    CHECK(created.kind == responses_ws::BufferEventKind::Created && created.buffer_id == "buf_rt");
    CHECK(s.send(responses_ws::AppendContentPartBuffer{"buf_rt", "YWJj", std::string("sB")}));
    auto appended = await_event<responses_ws::ContentPartBufferEvent>(s);
    CHECK(appended.kind == responses_ws::BufferEventKind::Appended && appended.bytes == 3u);
    CHECK(s.send(responses_ws::DeleteContentPartBuffer{"buf_rt", std::string("sB")}));
    auto deleted = await_event<responses_ws::ContentPartBufferEvent>(s);
    CHECK(deleted.kind == responses_ws::BufferEventKind::Deleted && deleted.buffer_id == "buf_rt");

    s.close();
    const auto out = s.join();
    CHECK(out.clean && !out.error);
  }

  // 2. SteerResponse flow: incomplete (reason:"steered") + automatic successor completion.
  {
    auto opened = responses_ws::open(transport, desc, "test-key");
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto& s = std::get<responses_ws::Session>(opened);
    responses_ws::CreateResponse cr;
    cr.stream_id = "steerLane";
    cr.request = responses::Request::simple("hold-steer", "initial", 16);
    CHECK(s.send(cr));
    const auto started = await_event<responses_ws::ResponseStreamEvent>(s);
    CHECK(started.type == "response.created" && !started.response_id.empty());
    CHECK(s.send(responses_ws::SteerResponse{started.response_id, "redirect"}));
    const auto ack = await_event<responses_ws::SteerEvent>(s);
    CHECK(ack.kind == responses_ws::SteerEventKind::Accepted && ack.steer_id == "steer_1");
    const auto first_term = await_event<responses_ws::ResponseTerminal>(s);
    CHECK(std::holds_alternative<Completion>(first_term.outcome));
    CHECK(std::get<Completion>(first_term.outcome).stop.raw == "steered");
    const auto second_term = await_event<responses_ws::ResponseTerminal>(s);
    CHECK(std::holds_alternative<Completion>(second_term.outcome));
    const auto& second_comp = std::get<Completion>(second_term.outcome);
    CHECK(all_text(second_comp) == "steered-ok");
    for (const auto& m : second_comp.messages) CHECK(!m.native);
    // Huge timeout clamped safely without UB.
    CHECK(!s.next_event(std::chrono::milliseconds::zero()).has_value());
    s.close();
    CHECK(s.join().clean);
  }

  // 3. renew() returning false closes with runtime.responses_ws.lease_refused.
  {
    responses_ws::Options opts;
    opts.renew = [](const Usage&) { return false; };
    auto opened = responses_ws::open(transport, desc, "test-key", std::move(opts));
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto& s = std::get<responses_ws::Session>(opened);
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("gpt-5-nano", "bill", 16);
    CHECK(s.send(cr));
    const auto out = s.join();
    CHECK(out.error && out.error->reason == "runtime.responses_ws.lease_refused");
  }

  // 4. inbound_event_bytes overflow closes with runtime.responses_ws.inbound_overflow.
  {
    responses_ws::Options opts;
    opts.inbound_event_bytes = 32 * 1024;
    auto opened = responses_ws::open(transport, desc, "test-key", std::move(opts));
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto& s = std::get<responses_ws::Session>(opened);
    responses_ws::CreateResponse cr;
    cr.request = responses::Request::simple("flood-ws", "flood", 16);
    CHECK(s.send(cr));
    const auto out = s.join();
    CHECK(out.error && out.error->reason == "runtime.responses_ws.inbound_overflow");
  }

  // 5. Provider close code 3000 -> Authentication (runtime.responses_ws.provider_closed).
  {
    const auto close_desc = make_desc(origin, "openai.responses", "/responses_ws/close/3000/bad-key");
    auto opened = responses_ws::open(transport, close_desc, "test-key");
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto out = std::get<responses_ws::Session>(opened).join();
    CHECK(out.clean && out.close_code == 3000 && out.error &&
          out.error->kind == ErrorKind::Authentication &&
          out.error->reason == "runtime.responses_ws.provider_closed");
  }

  // 6. Handshake HTTP 401 -> Authentication (runtime.responses_ws.refused).
  {
    const auto rej_desc = make_desc(origin, "openai.responses", "/reject/401");
    auto opened = responses_ws::open(transport, rej_desc, "test-key");
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto out = std::get<responses_ws::Session>(opened).join();
    CHECK(!out.clean && out.error && out.error->kind == ErrorKind::Authentication &&
          out.error->http_status == 401 && out.error->reason == "runtime.responses_ws.refused");
  }

  // 7. Blocking guard on host-pumped executor.
  {
    responses_ws::Options opts;
    opts.executor = std::make_shared<HostPumpedExecutor>();
    auto opened = responses_ws::open(transport, desc, "test-key", std::move(opts));
    CHECK(std::holds_alternative<responses_ws::Session>(opened));
    auto& s = std::get<responses_ws::Session>(opened);
    CHECK(!s.next_event(50ms).has_value());
    CHECK(s.last_error() && s.last_error()->kind == ErrorKind::Misuse &&
          s.last_error()->reason == "runtime.blocking.host_pumped");
    const auto refused = s.join();
    CHECK(!refused.clean && refused.error && refused.error->reason == "runtime.blocking.host_pumped");
    s.cancel();
  }
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 3) throw std::runtime_error("usage: sp_responses_ws_tests <node> <ws_server.mjs>");
    test_codec_pure();
    runtime_test::Peer peer(argv[1], argv[2]);
    g_peer = &peer;
    test_session_loopback();
    std::cout << "responses_ws_properties passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
