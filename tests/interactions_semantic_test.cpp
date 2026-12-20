#include "codecs/interaction_jobs.h"
#include "codecs/interactions.h"
#include "codecs/interactions_request.h"
#include "core/native.h"
#include "json/json.h"
#include "sp/config_defaults.h"
#include "support/policy_edit.h"
#include "support/vision_fixture.h"
#include <algorithm>
#include <iostream>
#include <map>
#include <source_location>
#include <stdexcept>

namespace {
using namespace sp;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while (false)
using Frame = std::pair<std::string, std::string>;
json::Document parse(std::string_view bytes) { auto p = json::parse(bytes); CHECK(std::holds_alternative<json::Document>(p)); return std::get<json::Document>(std::move(p)); }
std::shared_ptr<const json::Document> own(std::string_view bytes) { return std::make_shared<const json::Document>(parse(bytes)); }
constexpr const char* descriptor_source = R"({"descriptor_version":1,"revision":1,"id":"interactions-test","family":"google.interactions","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1beta/interactions","streaming":"/v1beta/interactions"}},"bindings":{"model":"model","messages":"input","stream":"stream","max_output_tokens":"max_output_tokens","usage":["usage"]}})";
const descriptor::ValidatedDescriptor& desc() {
  static auto d = descriptor::load(descriptor_source);
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(d)); return std::get<descriptor::ValidatedDescriptor>(d);
}
// The built-in policy with `xhigh` left out of every thinking level list that carries it.
descriptor::PolicySnapshot policy_without_xhigh() {
  std::string text(config_defaults::descriptor_policy_json);
  const std::string listed = "\"thinking_levels\":[\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\"]", narrowed = "\"thinking_levels\":[\"minimal\",\"low\",\"medium\",\"high\"]";
  std::size_t replaced = 0;
  for (auto at = text.find(listed); at != std::string::npos; at = text.find(listed, at + narrowed.size())) { text.replace(at, listed.size(), narrowed); ++replaced; }
  CHECK(replaced == 2);
  auto loaded = descriptor::load_policy(text, config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(loaded)); return std::get<descriptor::PolicySnapshot>(std::move(loaded));
}
const descriptor::ValidatedDescriptor& desc_without_xhigh() {
  static auto d = descriptor::load(descriptor_source, policy_without_xhigh());
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(d)); return std::get<descriptor::ValidatedDescriptor>(d);
}
interactions::Request request() {
  interactions::Request r; r.model = "fixture-model"; r.account_scope = "fixture"; r.system = "Brief";
  r.thinking_level = "low"; r.max_output_tokens = 128;
  r.tools.push_back({"lookup", "Find", own(R"({"type":"object","properties":{"x":{"type":"integer"}}})")});
  r.messages.push_back(Message{"", Role::User, {Text{"before"}, vision_test::scene_a().image(), Text{"after"}, vision_test::scene_b().image()}});
  return r;
}
std::shared_ptr<const NativeContext> context() { auto e = interactions::encode(desc(), request(), true); CHECK(std::holds_alternative<interactions::EncodedRequest>(e)); return std::get<interactions::EncodedRequest>(e).context; }
const std::string thought = R"({"type":"thought","signature":"FINAL_OPAQUE","summary":[{"type":"text","text":"first"},{"type":"text","text":"second"}],"extra":"retain"})";
const std::string call = R"({"type":"function_call","id":"call1","name":"lookup","arguments":{"x":1}})";
const std::string output = R"({"type":"model_output","content":[{"type":"text","text":"answer","annotations":[]}],"extra":17})";
const std::string counters = R"({"total_input_tokens":100,"total_output_tokens":25,"total_thought_tokens":22,"total_tokens":147,"total_tool_use_tokens":50,"total_cached_tokens":4,"future_tokens":6})";
std::string resource(std::string_view steps, std::string_view status = "completed", std::string_view usage = counters) {
  return "{\"id\":\"i1\",\"model\":\"fixture-model\",\"status\":" + json::quote(status) + ",\"steps\":" + std::string(steps) + ",\"usage\":" + std::string(usage) + "}";
}
Frame frame(std::string name, std::string fields) { return {name, "{\"event_type\":" + json::quote(name) + fields + "}"}; }
Frame created() { return frame("interaction.created", R"(,"interaction":{"id":"i1","status":"in_progress","model":"fixture-model"})"); }
Frame start(unsigned i, std::string_view step) { return frame("step.start", ",\"index\":" + std::to_string(i) + ",\"step\":" + std::string(step)); }
Frame delta(unsigned i, std::string_view value) { return frame("step.delta", ",\"index\":" + std::to_string(i) + ",\"delta\":" + std::string(value)); }
Frame stop(unsigned i) { return frame("step.stop", ",\"index\":" + std::to_string(i)); }
Frame end(std::string_view steps, std::string_view status = "completed", std::string_view usage = counters) { return frame("interaction.completed", ",\"interaction\":" + resource(steps, status, usage)); }
std::vector<Frame> frames(bool tool = false) {
  std::vector<Frame> f{created(), start(0, R"({"type":"thought","signature":"","summary":[],"extra":"retain"})"),
    start(1, tool ? R"({"type":"function_call","id":"call1","name":"lookup","arguments":{}})" : R"({"type":"model_output","content":[],"extra":17})"),
    delta(0, R"({"type":"thought_summary","content":{"type":"text","text":"first"}})"),
    delta(1, tool ? R"({"type":"arguments_delta","arguments":"{\"x\": 1}"})" : R"({"type":"text","text":"ans"})"),
    delta(0, R"({"type":"thought_summary","content":{"type":"text","text":"second"}})"),
    delta(0, R"({"type":"thought_signature","signature":"STREAM_OPAQUE"})"), stop(0)};
  if (!tool) f.push_back(delta(1, R"({"type":"text","text":"wer"})"));
  f.push_back(stop(1)); f.push_back(end("[" + thought + "," + (tool ? call : output) + "]", tool ? "requires_action" : "completed"));
  f.push_back({"done", "[DONE]"}); return f;
}
Outcome buffered(std::string_view bytes, interactions::Close close = {}, SemanticLimits limits = {}) {
  Accumulator a(limits); interactions::Codec c(desc(), interactions::Mode::Buffered, a, context(), limits);
  c.buffered(bytes, close); CHECK(a.outcome()); return *a.outcome();
}
Outcome stream(const std::vector<Frame>& f, interactions::Close close = {}, SemanticLimits limits = {}) {
  Accumulator a(limits); interactions::Codec c(desc(), interactions::Mode::Sse, a, context(), limits);
  for (const auto& [event, data] : f) if (!c.frame(event, data)) break;
  c.finish(close); CHECK(a.outcome()); return *a.outcome();
}
const Completion& complete(const Outcome& o) { CHECK(std::holds_alternative<Completion>(o)); return std::get<Completion>(o); }
const Failure& failure(const Outcome& o, ErrorKind kind) { CHECK(std::holds_alternative<Failure>(o)); CHECK(std::get<Failure>(o).error.kind == kind); return std::get<Failure>(o); }
// The service's own tools, in the shapes captured live on 2026-10-19 (code_execution on gemini-3.1-flash-lite): the
// call and its result are steps of their own. Buffered they are complete; streamed, the start carries the identity
// and an empty signature, and one delta of the step's type carries the content.
void service_tool_steps() {
  const std::string tool_call = R"({"type":"code_execution_call","id":"call_9","signature":"CALL_SIG","arguments":{"language":"python","code":"print(17 * 23)\n"}})";
  const std::string tool_result = R"({"type":"code_execution_result","call_id":"call_9","result":"391\n","is_error":false})";
  const std::string answer = R"({"type":"model_output","content":[{"type":"text","text":"391"}]})";
  const std::vector<Frame> streamed{created(),
      start(0, R"({"type":"code_execution_call","id":"call_9","signature":""})"),
      delta(0, R"({"type":"code_execution_call","signature":"CALL_SIG","arguments":{"language":"python","code":"print(17 * 23)\n"}})"), stop(0),
      start(1, R"({"type":"code_execution_result","call_id":"call_9","signature":""})"),
      delta(1, R"({"type":"code_execution_result","result":"391\n","is_error":false})"), stop(1),
      start(2, R"({"type":"model_output"})"), delta(2, R"({"type":"text","text":"391"})"), stop(2),
      frame("interaction.completed", R"(,"interaction":{"id":"i1","status":"completed","model":"fixture-model","usage":)" + counters + "}"),
      {"done", "[DONE]"}};
  const auto whole = buffered(resource("[" + tool_call + "," + tool_result + "," + answer + "]"));
  const auto live = stream(streamed);
  for (const auto* outcome : {&whole, &live}) {
    const auto& c = complete(*outcome);
    CHECK(c.stop.kind == StopKind::EndTurn && c.joined_text() == "391" && c.messages.size() == 1);
    const auto& m = c.messages[0];
    CHECK(m.parts.size() == 3 && m.native && m.native->complete());
    const auto& run = std::get<ToolCall>(m.parts[0]);
    CHECK(run.kind == ToolCallKind::ServerExecuted && run.id == "call_9" && run.name == "code_execution" && run.wire_type == "code_execution_call");
    CHECK(run.input->root().get("code").as_string() == "print(17 * 23)\n");
    const auto& result = std::get<ServerToolResult>(m.parts[1]);
    CHECK(result.tool_use_id == "call_9" && result.wire_type == "code_execution_result" && result.content && result.content->root().get("result").as_string() == "391\n");
    CHECK(m.wire_output->root().size() == 3 && m.wire_output->root().at(0).get("signature").as_string() == "CALL_SIG");
    // The steps replay as received.
    auto next = request(); next.messages.push_back(m); next.messages.push_back(Message{"", Role::User, {Text{"again"}}});
    const auto encoded = interactions::encode(desc(), next, false);
    CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
    const auto document = parse(std::get<interactions::EncodedRequest>(encoded).body);
    const auto input = document.root().get("input");
    CHECK(input.at(1).get("type").as_string() == "code_execution_call" && input.at(1).get("signature").as_string() == "CALL_SIG");
    CHECK(input.at(2).get("type").as_string() == "code_execution_result");
  }
  // A streamed step with a second content delta, or a final step of another call, is corrupt.
  auto twice = streamed; twice.insert(twice.begin() + 3, delta(0, R"({"type":"code_execution_call","arguments":{}})"));
  failure(stream(twice), ErrorKind::ProtocolCorrupt);
  failure(buffered(resource(R"([{"type":"code_execution_result"}])")), ErrorKind::ProtocolCorrupt);
}
// The request side: built-in tools, a stored interaction, a continued one and a video task.
void service_request_controls() {
  auto r = request();
  r.builtin_tools = {interactions::GoogleSearchTool{{"web_search", "image_search"}}, interactions::UrlContextTool{}, interactions::CodeExecutionTool{}};
  r.store = true; r.video_task = "edit";
  const auto encoded = interactions::encode(desc(), r, false);
  CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
  const auto body = parse(std::get<interactions::EncodedRequest>(encoded).body);
  const auto root = body.root();
  CHECK(root.get("store").as_bool() && !root.get("previous_interaction_id").valid());
  CHECK(root.get("tools").size() == 4 && root.get("tools").at(1).get("type").as_string() == "google_search" &&
        root.get("tools").at(1).get("search_types").at(1).as_string() == "image_search" &&
        root.get("tools").at(2).get("type").as_string() == "url_context" && root.get("tools").at(3).get("type").as_string() == "code_execution");
  CHECK(root.get("generation_config").get("video_config").get("task").as_string() == "edit");
  CHECK(!parse(std::get<interactions::EncodedRequest>(interactions::encode(desc(), request(), false)).body).root().get("store").as_bool());
  // A continuation sends the new input only; its result has no client-held replay authority.
  auto next = request(); next.previous_interaction_id = "v1_ChdpaW50ZXJhY3Rpb24";
  const auto continued = interactions::encode(desc(), next, false);
  CHECK(std::holds_alternative<interactions::EncodedRequest>(continued));
  const auto& wire = std::get<interactions::EncodedRequest>(continued);
  CHECK(parse(wire.body).root().get("previous_interaction_id").as_string() == "v1_ChdpaW50ZXJhY3Rpb24" && !wire.context->replay_eligible());
  Accumulator a; interactions::Codec c(desc(), interactions::Mode::Buffered, a, wire.context);
  c.buffered(resource("[" + output + "]"), {});
  CHECK(a.outcome() && complete(*a.outcome()).joined_text() == "answer" && !complete(*a.outcome()).messages[0].native &&
        complete(*a.outcome()).messages[0].id == "i1");
  auto with_history = next; with_history.messages.push_back(complete(buffered(resource("[" + output + "]"))).messages[0]);
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), with_history, false)));
  auto bad_id = next; bad_id.previous_interaction_id = "has space";
  CHECK(std::get<Error>(interactions::encode(desc(), bad_id, false)).kind == ErrorKind::InvalidRequest);
  auto bad_task = request(); bad_task.video_task = "Edit!";
  CHECK(std::get<Error>(interactions::encode(desc(), bad_task, false)).kind == ErrorKind::InvalidRequest);
  auto bad_search = request(); bad_search.builtin_tools = {interactions::GoogleSearchTool{{"web_search", "web_search"}}};
  CHECK(std::get<Error>(interactions::encode(desc(), bad_search, false)).kind == ErrorKind::InvalidRequest);
}
// Background interactions and the operations on a stored one, in the shapes captured live on 2026-10-19.
void background_and_lifecycle() {
  const auto decode = [](const interactions::Request& r, std::string_view body) {
    auto encoded = interactions::encode(desc(), r, false);
    CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
    Accumulator a; interactions::Codec c(desc(), interactions::Mode::Buffered, a, std::get<interactions::EncodedRequest>(encoded).context);
    c.buffered(body, {}); CHECK(a.outcome()); return *a.outcome();
  };
  // A background create needs store and answers Pending at once.
  auto background = request(); background.background = true;
  CHECK(std::get<Error>(interactions::encode(desc(), background, false)).kind == ErrorKind::InvalidRequest);
  background.store = true;
  const auto created_wire = interactions::encode(desc(), background, false);
  CHECK(parse(std::get<interactions::EncodedRequest>(created_wire).body).root().get("background").as_bool());
  const auto pending = decode(background, R"({"id":"bg1","status":"in_progress","object":"interaction","model":"fixture-model"})");
  CHECK(complete(pending).stop.kind == StopKind::Pending && complete(pending).messages.at(0).id == "bg1");
  // Get, Cancel and Delete send no input, put the id in the path and have no client-held replay authority.
  interactions::Request get; get.model = "fixture-model"; get.lifecycle = interactions::Lifecycle::Get; get.interaction_id = "bg1";
  const auto get_wire_result = interactions::encode(desc(), get, false);
  const auto& get_wire = std::get<interactions::EncodedRequest>(get_wire_result);
  CHECK(get_wire.method == "GET" && get_wire.path == "/v1beta/interactions/bg1" && get_wire.body.empty() && !get_wire.context->replay_eligible());
  auto cancel = get; cancel.lifecycle = interactions::Lifecycle::Cancel;
  const auto cancel_wire_result = interactions::encode(desc(), cancel, false);
  const auto& cancel_wire = std::get<interactions::EncodedRequest>(cancel_wire_result);
  CHECK(cancel_wire.method == "POST" && cancel_wire.path == "/v1beta/interactions/bg1/cancel" && cancel_wire.body == "{}");
  auto erase = get; erase.lifecycle = interactions::Lifecycle::Delete;
  const auto delete_wire_result = interactions::encode(desc(), erase, false);
  const auto& delete_wire = std::get<interactions::EncodedRequest>(delete_wire_result);
  CHECK(delete_wire.method == "DELETE" && delete_wire.path == "/v1beta/interactions/bg1");
  auto with_input = get; with_input.messages.push_back(Message::user_text("x"));
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), with_input, false)));
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), get, true)));
  for (const std::string id : std::vector<std::string>{"", "a/b", "a?b", std::string(257, 'a')}) {
    auto bad = get; bad.interaction_id = id;
    CHECK(std::holds_alternative<Error>(interactions::encode(desc(), bad, false)));
  }
  // A stored interaction read back lists the request's own input first; it is not output.
  const std::string echoed = R"({"type":"user_input","content":[{"type":"text","text":"Say hello in one word."}]})";
  const auto done = decode(get, resource("[" + echoed + "," + thought + "," + output + "]"));
  CHECK(complete(done).stop.kind == StopKind::EndTurn && complete(done).joined_text() == "answer" && !complete(done).messages[0].native);
  CHECK(complete(done).messages[0].wire_output->root().size() == 2);
  const auto running = decode(get, R"({"id":"i1","status":"queued","model":"fixture-model"})");
  CHECK(complete(running).stop.kind == StopKind::Pending && complete(running).stop.raw == "queued");
  // Cancel succeeds with what the interaction produced; a read-back cancelled one is a cancelled call.
  const auto cancelled = decode(cancel, resource("[" + echoed + "," + output + "]", "cancelled"));
  CHECK(complete(cancelled).stop.kind == StopKind::Unknown && complete(cancelled).stop.raw == "cancelled" && complete(cancelled).joined_text() == "answer");
  failure(decode(get, resource("[" + output + "]", "cancelled")), ErrorKind::Cancelled);
  const auto deleted = decode(erase, "{}");
  CHECK(complete(deleted).stop.raw == "deleted" && complete(deleted).messages.empty());
  CHECK(std::get<jobs::State>(jobs::interaction_state(desc(), deleted)).status == jobs::Status::Completed);
  // An agent runs instead of a model.
  auto agent = request(); agent.model.clear(); agent.agent = "deep-research-preview-04-2026"; agent.background = true; agent.store = true;
  const auto agent_wire = parse(std::get<interactions::EncodedRequest>(interactions::encode(desc(), agent, false)).body);
  CHECK(agent_wire.root().get("agent").as_string() == "deep-research-preview-04-2026" && !agent_wire.root().get("model").valid());
  auto both = agent; both.model = "fixture-model";
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), both, false)));
  const auto researched = decode(agent, R"({"id":"r1","status":"completed","agent":"deep-research-preview-04-2026","steps":[)" + output + "]}");
  CHECK(complete(researched).joined_text() == "answer" && complete(researched).model.relation == ServedRelation::NotReported);
}
void exact_steps_and_replay() {
  for (auto o : {buffered(resource("[" + thought + "," + call + "]", "requires_action")), stream(frames(true))}) {
    const auto& c = complete(o); CHECK(c.stop.kind == StopKind::ToolUse && c.messages.size() == 1);
    const auto& m = c.messages[0]; CHECK(m.native && m.native->complete());
    CHECK(json::equal(m.wire_output->root(), parse("[" + thought + "," + call + "]").root()));
    const auto& t = std::get<Thought>(m.parts[0]); CHECK(t.summary == std::vector<std::string>({"first", "second"}) && t.signature == "FINAL_OPAQUE");
    const auto& fn = std::get<ToolCall>(m.parts[1]); CHECK(fn.id == "call1" && fn.name == "lookup" && fn.kind == ToolCallKind::ClientExecuted && fn.input->root().get("x").as_uint() == 1);
    CHECK(c.usage.output_total->value == 47 && c.usage.reasoning->value == 22 && c.usage.total->value == 147);
    CHECK(c.usage.provider_reported_total->value == 147 && c.usage.extra.at("total_tool_use_tokens").value == 50 && c.usage.extra.at("future_tokens").value == 6);
    CHECK(c.usage.input_uncached->value == 96 && c.usage.output_total->evidence == Evidence::Derived && c.usage.quality == UsageQuality::Consistent);
    auto next = request(); next.messages.push_back(m); next.messages.push_back(Message{"", Role::Tool, {ToolResult{"call1", "one"}}});
    auto encoded = interactions::encode(desc(), next, false); CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
    auto wire = parse(std::get<interactions::EncodedRequest>(encoded).body); auto input = wire.root().get("input");
    CHECK(json::equal(input.at(1), m.wire_output->root().at(0)) && json::equal(input.at(2), m.wire_output->root().at(1)));
    CHECK(input.at(3).get("call_id").as_string() == "call1" && input.at(3).get("name").as_string() == "lookup" && input.at(3).get("result").as_string() == "one");
    auto reject = [&](interactions::Request bad) { auto e = interactions::encode(desc(), bad, false); CHECK(std::holds_alternative<Error>(e) && std::get<Error>(e).kind == ErrorKind::ReplayIneligible); };
    auto bad = next; std::get<Thought>(bad.messages[1].parts[0]).signature = "edited"; reject(bad);
    bad = next; std::get<Thought>(bad.messages[1].parts[0]).summary[0] = "edited"; reject(bad);
    bad = next; std::get<Media>(bad.messages[0].parts[1]) = vision_test::scene_b().image(); reject(bad);
    bad = next; bad.messages[1].native.reset(); reject(bad);
    bad = next; bad.messages[1].wire_output.reset(); reject(bad);
    bad = next; std::swap(bad.messages[1].parts[0], bad.messages[1].parts[1]); reject(bad);
    bad = next; bad.thinking_level = "high"; reject(bad);
    bad = next; bad.account_scope = "foreign"; reject(bad);
    bad = next; bad.thinking_summaries = false; reject(bad);
    bad = next; bad.max_output_tokens = 129;
    auto increased = interactions::encode(desc(), bad, false);
    CHECK(std::holds_alternative<interactions::EncodedRequest>(increased));
    const auto& larger = std::get<interactions::EncodedRequest>(increased);
    CHECK(larger.max_output_tokens == 129);
    const auto larger_wire = parse(larger.body);
    CHECK(larger_wire.root().get("generation_config").get("max_output_tokens").as_uint() == 129);
    CHECK(json::equal(larger_wire.root().get("input").at(1), m.wire_output->root().at(0)));
    bad = next; bad.service_tier = "unsupported";
    auto invalid_tier = interactions::encode(desc(), bad, false);
    CHECK(std::holds_alternative<Error>(invalid_tier) && std::get<Error>(invalid_tier).kind == ErrorKind::InvalidRequest);
  }
  auto o = stream(frames()); CHECK(std::get<Text>(complete(o).messages[0].parts[1]).value == "answer");
}
void input_boundaries() {
  auto r = request(); auto e = interactions::encode(desc(), r, false); CHECK(std::holds_alternative<interactions::EncodedRequest>(e));
  auto d = parse(std::get<interactions::EncodedRequest>(e).body); auto content = d.root().get("input").at(0).get("content");
  CHECK(content.at(0).get("text").as_string() == "before" && content.at(1).get("data").as_string() == *vision_test::scene_a().base64);
  CHECK(content.at(2).get("text").as_string() == "after" && content.at(3).get("data").as_string() == *vision_test::scene_b().base64);
  r.thinking_level = "none"; CHECK(std::holds_alternative<Error>(interactions::encode(desc(), r, false)));
  r = request(); std::get<Media>(r.messages[0].parts[1]).data = std::make_shared<const std::string>("not base64"); CHECK(std::holds_alternative<Error>(interactions::encode(desc(), r, false)));
  r = request(); r.required_tool = "missing"; CHECK(std::holds_alternative<Error>(interactions::encode(desc(), r, false)));
  r = request(); r.messages.push_back(Message{"", Role::Tool, {ToolResult{"orphan", "one"}}}); CHECK(std::holds_alternative<Error>(interactions::encode(desc(), r, false)));
}
// `xhigh` is a listed Interactions level: it is encoded as given, and a policy that does not list it refuses it before dispatch.
void thinking_level_xhigh() {
  auto r = request(); r.thinking_level = "xhigh";
  const auto e = interactions::encode(desc(), r, false); CHECK(std::holds_alternative<interactions::EncodedRequest>(e));
  const auto wire = parse(std::get<interactions::EncodedRequest>(e).body);
  CHECK(wire.root().get("generation_config").get("thinking_level").as_string() == "xhigh");
  const auto unlisted = interactions::encode(desc_without_xhigh(), r, false);
  CHECK(std::holds_alternative<Error>(unlisted) && std::get<Error>(unlisted).kind == ErrorKind::InvalidRequest);
  CHECK(std::get<Error>(unlisted).reason == "request.choice.unsupported_typed_semantic_control");
  r.thinking_level = "high"; CHECK(std::holds_alternative<interactions::EncodedRequest>(interactions::encode(desc_without_xhigh(), r, false)));
}
void lifecycle_and_errors() {
  for (auto [status, kind] : std::vector<std::pair<std::string, ErrorKind>>{{"failed", ErrorKind::RemoteFailure}, {"cancelled", ErrorKind::Cancelled}, {"in_progress", ErrorKind::Unsupported}, {"queued", ErrorKind::Unsupported}}) {
    if (status == "failed" || status == "cancelled") failure(buffered(resource("[" + output + "]", status)), kind);
    failure(stream({created(), start(0, output), stop(0), end("[" + output + "]", status)}), kind);
  }
  // Buffered, a running interaction is Pending: what it produced so far, under its id.
  for (const std::string status : {"in_progress", "queued"}) {
    const auto pending = buffered(resource("[" + output + "]", status));
    CHECK(complete(pending).stop.kind == StopKind::Pending && complete(pending).stop.raw == status && complete(pending).messages.at(0).id == "i1");
    CHECK(complete(pending).usage.stage != UsageStage::Final);
  }
  auto incomplete = buffered(resource("[" + thought + "," + output + "]", "incomplete"));
  CHECK(complete(incomplete).stop.kind == StopKind::MaxTokens && !complete(incomplete).messages[0].native->complete());
  failure(stream({created(), frame("interaction.status_update", R"(,"interaction_id":"i1","status":"completed")")}), ErrorKind::Truncated);
  failure(stream({created(), frame("interaction.status_update", R"(,"interaction_id":"i1","status":"failed")")}), ErrorKind::RemoteFailure);
  failure(buffered(resource("[{\"type\":\"future_step\"}]")), ErrorKind::Unsupported);
  // A service tool step needs its identity.
  failure(buffered(resource("[{\"type\":\"google_search_call\"}]")), ErrorKind::ProtocolCorrupt);
  failure(buffered(resource("[{\"type\":\"function_call\",\"id\":\"x\",\"name\":\"server\",\"arguments\":{}}]", "requires_action")), ErrorKind::Unsupported);
  failure(stream({created(), frame("future.event", "")}), ErrorKind::Unsupported);
  failure(stream({created(), delta(0, R"({"type":"text","text":"x"})")}), ErrorKind::ProtocolCorrupt);
  auto f = frames(); f.insert(f.end() - 2, frame("error", R"(,"error":{"message":"secret"})")); failure(stream(f), ErrorKind::RemoteFailure);
  f = {created(), start(0, R"({"type":"thought","signature":""})"), delta(0, R"({"type":"thought_signature","signature":"one"})"), delta(0, R"({"type":"thought_signature","signature":"two"})")}; failure(stream(f), ErrorKind::ProtocolCorrupt);
  for (auto close : {interactions::Close{false, ErrorKind::Truncated}, interactions::Close{false, ErrorKind::Cancelled}, interactions::Close{false, ErrorKind::DeadlineExceeded}}) {
    auto failed = stream(frames(), close); const auto& partial = failure(failed, close.error).partial;
    CHECK(!partial.messages[0].native->complete() && partial.usage.stage != UsageStage::Final);
  }
  f = frames(); for (size_t n = 0; n + 2 < f.size(); ++n) failure(stream(std::vector<Frame>(f.begin(), f.begin() + n)), ErrorKind::Truncated);
  auto limited = SemanticLimits{}; limited.max_parts = 1; failure(stream(frames(), {}, limited), ErrorKind::ResourceLimit);
}
void unknown_usage_and_signature() {
  for (auto usage : {R"({"total_input_tokens":10,"total_output_tokens":5,"total_thought_tokens":null,"total_tokens":15})", R"({"total_input_tokens":10,"total_output_tokens":5,"total_tokens":15})"}) {
    auto o = buffered(resource("[{\"type\":\"thought\"}," + output + "]", "completed", usage)); const auto& c = complete(o);
    CHECK(!c.usage.output_total && !c.usage.reasoning && c.usage.total->evidence == Evidence::Reported);
    const auto& t = std::get<Thought>(c.messages[0].parts[0]); CHECK(t.summary.empty() && !t.signature);
  }
  auto o = buffered(resource("[" + output + "]", "completed", R"({"total_input_tokens":10,"total_output_tokens":5,"total_thought_tokens":2,"total_tokens":15,"total_tool_use_tokens":4})"));
  CHECK(complete(o).usage.total->value == 17 && complete(o).usage.provider_reported_total->value == 15 && complete(o).usage.quality == UsageQuality::Inconsistent);
  failure(buffered(resource("[" + output + "]", "completed", R"({"total_input_tokens":-1})")), ErrorKind::ProtocolCorrupt);
  auto no_usage = buffered(resource("[" + output + "]", "completed", "null")); CHECK(complete(no_usage).usage.stage == UsageStage::Missing);
}
// Captured gemini-2.5-flash-lite interaction usage: typed aggregates are not repeated in extra and a
// modality breakdown is keyed by modality name rather than array position.
void modality_keyed_usage() {
  const std::string captured = R"({"total_tokens":23,"total_input_tokens":22,"input_tokens_by_modality":[{"modality":"text","tokens":22}],"total_cached_tokens":0,"total_output_tokens":1,"total_tool_use_tokens":0,"total_thought_tokens":0})";
  for (const auto& o : {buffered(resource("[" + output + "]", "completed", captured)),
                        stream({created(), start(0, R"({"type":"model_output","content":[],"extra":17})"), delta(0, R"({"type":"text","text":"answer"})"),
                                stop(0), end("[" + output + "]", "completed", captured), {"done", "[DONE]"}})}) {
    const auto& u = complete(o).usage;
    CHECK(u.input_total->value == 22 && u.output_total->value == 1 && u.reasoning->value == 0 && u.cache_read->value == 0);
    CHECK(u.total->value == 23 && u.provider_reported_total->value == 23 && u.quality == UsageQuality::Consistent);
    const std::map<std::string, uint64_t> expected{{"input_tokens_by_modality.text", 22}, {"total_output_tokens", 1}, {"total_tool_use_tokens", 0}};
    CHECK(u.extra.size() == expected.size());
    for (const auto& [key, value] : expected) CHECK(u.extra.contains(key) && u.extra.at(key).value == value);
  }
  auto u = complete(buffered(resource("[" + output + "]", "completed",
      R"({"total_input_tokens":300,"total_output_tokens":5,"total_tokens":305,"input_tokens_by_modality":[{"modality":"text","tokens":42},{"modality":"image","tokens":258,"future_tokens":3}],"cached_tokens_by_modality":[{"modality":"text","tokens":4}],"output_tokens_by_modality":[{"tokens":5}]})"))).usage;
  CHECK(u.extra.at("input_tokens_by_modality.text").value == 42 && u.extra.at("input_tokens_by_modality.image").value == 258);
  CHECK(u.extra.at("input_tokens_by_modality.image.future_tokens").value == 3 && u.extra.at("cached_tokens_by_modality.text").value == 4);
  // an entry without a modality name keeps its position
  CHECK(u.extra.at("output_tokens_by_modality.0.tokens").value == 5 && !u.extra.contains("total_input_tokens") && !u.extra.contains("total_tokens"));
  failure(buffered(resource("[" + output + "]", "completed",
      R"({"total_input_tokens":2,"input_tokens_by_modality":[{"modality":"text","tokens":1},{"modality":"text","tokens":1}]})")), ErrorKind::ProtocolCorrupt);
  failure(buffered(resource("[" + output + "]", "completed",
      R"({"total_input_tokens":2,"input_tokens_by_modality":[{"modality":"text","tokens":-1}]})")), ErrorKind::ProtocolCorrupt);
}
// Captured gemini-2.5-flash-lite usage with thoughts and a cached prefix. Interactions has no
// cache-write counter, so input_uncached = total_input_tokens - total_cached_tokens (Derived).
// total_output_tokens is the response-only count (output_total also adds total_thought_tokens) and
// total_tool_use_tokens has no typed slot: both stay in extra as unmapped vendor counters, which
// are never summed with the typed slots.
void uncached_input_and_unmapped_counters() {
  const std::string captured = R"({"total_tokens":6703,"total_input_tokens":6616,"input_tokens_by_modality":[{"modality":"text","tokens":6616}],"total_cached_tokens":6119,"cached_tokens_by_modality":[{"modality":"text","tokens":6119}],"total_output_tokens":3,"total_tool_use_tokens":0,"total_thought_tokens":84})";
  for (const auto& o : {buffered(resource("[" + output + "]", "completed", captured)),
                        stream({created(), start(0, R"({"type":"model_output","content":[],"extra":17})"), delta(0, R"({"type":"text","text":"answer"})"),
                                stop(0), end("[" + output + "]", "completed", captured), {"done", "[DONE]"}})}) {
    const auto& u = complete(o).usage;
    CHECK(u.quality == UsageQuality::Consistent && !u.cache_write);
    CHECK(u.input_uncached->value == 497 && u.input_uncached->evidence == Evidence::Derived);
    CHECK(u.output_total->value == 87 && u.output_total->evidence == Evidence::Derived && u.reasoning->value == 84);
    CHECK(u.input_total->value + u.output_total->value == u.provider_reported_total->value);
    // Distinct counters, not copies of a typed slot.
    CHECK(u.extra.at("total_output_tokens").value == 3 && u.extra.at("total_output_tokens").value != u.output_total->value);
    CHECK(u.extra.at("total_output_tokens").value + u.reasoning->value == u.output_total->value);
    CHECK(u.extra.at("total_tool_use_tokens").value == 0);
    for (const auto* typed : {"total_input_tokens", "total_cached_tokens", "total_thought_tokens", "total_tokens"}) CHECK(!u.extra.contains(typed));
  }
}
void missing_terminal_usage() {
  for (const bool null_usage : {false, true}) {
    auto change = delta(0, R"({"type":"text","text":"answer"})");
    auto closed = stop(0);
    if (null_usage) change = frame("step.delta", ",\"index\":0,\"delta\":{\"type\":\"text\",\"text\":\"answer\"},\"metadata\":{\"total_usage\":" + counters + "}");
    else closed = frame("step.stop", ",\"index\":0,\"usage\":" + counters);
    auto terminal = frame("interaction.completed", ",\"interaction\":{\"id\":\"i1\",\"status\":\"completed\"" +
        std::string(null_usage ? ",\"usage\":null" : "") + "}");
    const auto outcome = stream({created(), start(0, R"({"type":"model_output","content":[]})"), change, closed, terminal});
    const auto& done = complete(outcome);
    CHECK(std::get<Text>(done.messages[0].parts[0]).value == "answer");
    CHECK(done.messages[0].native && done.messages[0].native->complete());
    CHECK(done.usage.stage == UsageStage::Missing && !done.usage.input_total && !done.usage.output_total &&
        !done.usage.reasoning && !done.usage.provider_reported_total);
  }
}
void stateless_missing_resource_id() {
  const auto value = "{\"model\":\"fixture-model\",\"status\":\"completed\",\"steps\":[" + output + "],\"usage\":" + counters + "}";
  const auto buffered_outcome = buffered(value);
  const auto& done = complete(buffered_outcome);
  CHECK(done.messages[0].id.empty() && done.messages[0].native && done.messages[0].native->complete());
  CHECK(std::get<Text>(done.messages[0].parts[0]).value == "answer");
  const auto streamed = stream({
      frame("interaction.created", R"(,"interaction":{"model":"fixture-model","status":"in_progress"})"),
      start(0, R"({"type":"model_output","content":[],"extra":17})"),
      delta(0, R"({"type":"text","text":"answer"})"), stop(0),
      frame("interaction.completed", ",\"interaction\":" + value)});
  CHECK(complete(streamed).messages[0].id.empty() && complete(streamed).messages[0].native->complete());
  const auto stateless = stream({
      frame("interaction.created", R"(,"interaction":{"id":"","model":"fixture-model","status":"in_progress"})"),
      frame("interaction.status_update", R"(,"interaction_id":"","status":"in_progress")"),
      start(0, R"({"type":"model_output","content":[],"extra":17})"),
      delta(0, R"({"type":"text","text":"answer"})"), stop(0),
      frame("interaction.completed", ",\"interaction\":{\"id\":\"\",\"model\":\"fixture-model\",\"status\":\"completed\",\"steps\":[" + output + "],\"usage\":" + counters + "}")});
  CHECK(complete(stateless).messages[0].id.empty() && complete(stateless).messages[0].native->complete());
}
void creation_without_status_transcription() {
  const auto initial = frame("interaction.created", R"(,"interaction":{"object":"interaction","model":"fixture-model"})");
  const auto words = R"([{"type":"word_info","start_index":0,"end_index":4,"text":"7421","start_offset":"0.300s","end_offset":"1.100s","speaker":"spk:0"}])";
  const auto annotation = delta(0, std::string(R"({"type":"text_annotation_delta","annotations":)") + words + "}");
  const auto terminal = frame("interaction.completed", ",\"interaction\":{\"status\":\"completed\",\"usage\":" + counters + "}");
  const std::vector<Frame> f{
      initial, frame("interaction.status_update", R"(,"status":"in_progress")"),
      start(0, R"({"type":"model_output"})"), delta(0, R"({"type":"text","text":"7421"})"),
      annotation, stop(0), terminal, {"done", "[DONE]"}};
  const auto outcome = stream(f);
  const auto& done = complete(outcome);
  CHECK(done.stop.kind == StopKind::EndTurn && done.messages.size() == 1);
  const auto& message = done.messages[0];
  CHECK(std::get<Text>(message.parts[0]).value == "7421" && std::get<Text>(message.parts[0]).citations.empty());
  CHECK(message.id.empty() && message.native && message.native->complete());
  // A citation annotation is a citation of the text; word timings are not.
  const auto cited = R"([{"type":"url_citation","start_index":0,"end_index":4,"url":"https://example.invalid/source","title":"source"}])";
  const auto cited_outcome = stream({initial, frame("interaction.status_update", R"(,"status":"in_progress")"),
      start(0, R"({"type":"model_output"})"), delta(0, R"({"type":"text","text":"7421"})"), annotation,
      delta(0, std::string(R"({"type":"text_annotation_delta","annotations":)") + cited + "}"), stop(0), terminal, {"done", "[DONE]"}});
  const auto& cited_text = std::get<Text>(complete(cited_outcome).messages[0].parts[0]);
  CHECK(cited_text.citations.size() == 1 && cited_text.citations[0].kind == "url_citation" && cited_text.citations[0].url == "https://example.invalid/source" &&
        cited_text.citations[0].title == "source" && cited_text.citations[0].start == 0u && cited_text.citations[0].end == 4u);
  const auto content = message.wire_output->root().at(0).get("content").at(0);
  CHECK(json::equal(content.get("annotations"), parse(words).root()));
  auto next = request(); next.messages.push_back(message);
  const auto encoded = interactions::encode(desc(), next, false);
  CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
  const auto replay = parse(std::get<interactions::EncodedRequest>(encoded).body);
  CHECK(json::equal(replay.root().get("input").at(1).get("content").at(0).get("annotations"), content.get("annotations")));

  // Creation alone grants neither completion nor authority to replay its prefix.
  const auto prefix_outcome = stream({initial, start(0, R"({"type":"model_output"})"),
                                     delta(0, R"({"type":"text","text":"7421"})"), annotation, stop(0)});
  const auto& partial = failure(prefix_outcome, ErrorKind::Truncated).partial;
  CHECK(!partial.messages[0].native->complete());
  next = request(); next.messages.push_back(partial.messages[0]);
  const auto refused = interactions::encode(desc(), next, false);
  CHECK(std::holds_alternative<Error>(refused) && std::get<Error>(refused).kind == ErrorKind::ReplayIneligible);
  const auto abnormal = stream(f, {false, ErrorKind::Truncated});
  CHECK(!failure(abnormal, ErrorKind::Truncated).partial.messages[0].native->complete());

  // Only an omitted creation status is optional; supplied and terminal values remain strict.
  for (const auto* status : {"null", "0", "\"\"", "\"completed\"", "\"queued\""}) {
    const auto invalid = frame("interaction.created", std::string(",\"interaction\":{\"model\":\"fixture-model\",\"status\":") + status + "}");
    failure(stream({invalid}), ErrorKind::ProtocolCorrupt);
  }
  failure(stream({initial, initial}), ErrorKind::ProtocolCorrupt);
  auto missing = f;
  missing[6] = frame("interaction.completed", R"(,"interaction":{"usage":{}})");
  failure(stream(missing), ErrorKind::ProtocolCorrupt);
  failure(buffered(R"({"model":"fixture-model","steps":[]})"), ErrorKind::ProtocolCorrupt);
  auto foreign = f;
  foreign[0] = frame("interaction.created", R"(,"interaction":{"model":"foreign-model"})");
  CHECK(complete(stream(foreign)).model.relation == ServedRelation::Unexplained);
}
void raw_observation_ownership() {
  auto wire = resource("[" + output + "]");
  wire.pop_back(); wire += R"(,"future":{"z":[null,{"b":2,"a":1}],"a":false}})";
  auto outcome = buffered(wire);
  CHECK(complete(outcome).raw_events.size() == 1 && complete(outcome).raw_events[0].payload->root().dump() == wire);
  const auto sequence = frames();
  outcome = stream(sequence);
  const auto& history = complete(outcome).raw_events;
  CHECK(history.size() + 1 == sequence.size());
  for (size_t i = 0; i < history.size(); ++i)
    CHECK(history[i].type == sequence[i].first && history[i].payload->root().dump() == sequence[i].second);
  const std::vector<Frame> prefix{created(), start(0, R"({"type":"model_output","content":[]})"),
      delta(0, R"({"type":"text","text":"owned prefix"})")};
  outcome = stream(prefix);
  const auto& partial = failure(outcome, ErrorKind::Truncated).partial;
  CHECK(partial.raw_events.size() == prefix.size());
  for (size_t i = 0; i < prefix.size(); ++i) CHECK(partial.raw_events[i].payload->root().dump() == prefix[i].second);
  CHECK(std::get<Text>(partial.messages[0].parts[0]).value == "owned prefix");
  const auto unsupported = resource(R"([{"type":"future_atomic_step","vendor":{"b":2,"a":[3,2,1]}}])");
  outcome = buffered(unsupported);
  const auto& unknown_step = failure(outcome, ErrorKind::Unsupported).partial;
  CHECK(unknown_step.raw_events.size() == 1 && unknown_step.raw_events[0].payload->root().dump() == unsupported);
  const auto future = frame("future.event", R"(,"metadata":{"b":2,"a":[3,2,1]})");
  outcome = stream({created(), future});
  const auto& unknown_event = failure(outcome, ErrorKind::Unsupported).partial;
  CHECK(unknown_event.raw_events.size() == 2 && unknown_event.raw_events[1].payload->root().dump() == future.second);
  const auto remote = R"({"error":{"message":"private","vendor":{"b":2,"a":1}}})";
  outcome = buffered(remote);
  CHECK(failure(outcome, ErrorKind::RemoteFailure).partial.raw_events[0].payload->root().dump() == remote);
  auto late_error = sequence; late_error.push_back({"error", remote});
  outcome = stream(late_error);
  const auto& rejected = failure(outcome, ErrorKind::RemoteFailure).partial;
  CHECK(rejected.raw_events.size() == sequence.size() && rejected.raw_events.back().payload->root().dump() == remote);
  CHECK(rejected.stop && rejected.stop->kind == StopKind::EndTurn);
}
void named_error_raw_ownership() {
  const auto initial = created();
  const auto structured = R"({"code":429,"details":{"future":[{"b":2,"a":1}]},"message":"private"})";
  for (const auto& error : {std::string(structured), std::string("{"), std::string("unstructured"), std::string("[]")}) {
    const auto outcome = [&] {
      Accumulator a; interactions::Codec c(desc(), interactions::Mode::Sse, a, context());
      CHECK(c.frame(initial.first, initial.second)); CHECK(!c.frame("error", error));
      CHECK(!c.frame(initial.first, initial.second)); c.finish();
      CHECK(a.outcome()); return *a.outcome();
    }();
    const auto& partial = failure(outcome, ErrorKind::RemoteFailure).partial;
    CHECK(partial.raw_events.size() == (error == structured ? 2U : 1U));
    CHECK(partial.raw_events[0].payload->root().dump() == initial.second);
    if (error == structured) CHECK(partial.raw_events[1].type == "error" &&
        partial.raw_events[1].payload->root().dump() == structured);
  }
  const auto bounded = [&] {
    Accumulator a({}, {}, 0); interactions::Codec c(desc(), interactions::Mode::Sse, a, context());
    CHECK(!c.frame("error", "{\"vendor\":\"" + std::string(8192, 'x') + "\"}"));
    CHECK(a.outcome()); return *a.outcome();
  }();
  CHECK(failure(bounded, ErrorKind::RemoteFailure).partial.raw_events.empty());
}
}
// The served name is recorded and classified, never refused; an unexplained one is delivered
// without a native seal. It must stay the same for the whole interaction.
void served_model_is_recorded() {
  const auto exact = buffered(resource("[" + output + "]"));
  CHECK(complete(exact).model.relation == ServedRelation::Exact && complete(exact).model.served == "fixture-model");
  auto foreign = resource("[" + output + "]");
  foreign.replace(foreign.find("fixture-model"), 13, "other-model");
  const auto outcome = buffered(foreign);
  const auto& c = complete(outcome);
  CHECK(c.model.requested == "fixture-model" && c.model.served == "other-model" && c.model.relation == ServedRelation::Unexplained);
  CHECK(!c.messages.empty() && !c.messages[0].native);
  auto all_foreign = frames();
  for (auto& [event, data] : all_foreign)
    for (auto at = data.find("fixture-model"); at != std::string::npos; at = data.find("fixture-model")) data.replace(at, 13, "other-model");
  const auto streamed_outcome = stream(all_foreign);
  const auto& streamed = complete(streamed_outcome);
  CHECK(streamed.model.relation == ServedRelation::Unexplained && !streamed.messages.at(0).native);
}
// A failure names the check that failed with a code of the fixed table, whatever the response says; the codec's own text
// stays as it was and nothing the vendor sent reaches either.
void failure_reasons() {
  const std::string secret = "VENDOR_SECRET_MARKER_5d2";
  const auto check = [&](const Outcome& outcome, ErrorKind kind, std::string_view message, std::string_view code) {
    const auto& error = failure(outcome, kind).error;
    CHECK(error.safe_message == message && error.reason == code);
    CHECK(error.reason.find(secret) == std::string::npos && error.safe_message.find(secret) == std::string::npos);
  };
  auto changed = frames();
  changed[0] = frame("interaction.created", R"(,"interaction":{"id":"i1","status":"in_progress","model":")" + secret + R"("})");
  check(stream(changed), ErrorKind::ProtocolCorrupt, "interaction model changed", "interactions.model.changed");
  auto unnamed = frames();
  unnamed[0] = frame("interaction.created", R"(,"interaction":{"id":"i1","status":"in_progress","model":""})");
  check(stream(unnamed), ErrorKind::ProtocolCorrupt, "invalid interaction model", "interactions.model.invalid");
  check(stream({created(), start(0, output), stop(0), end("[" + output + "]", "in_progress")}), ErrorKind::Unsupported,
        "unsupported terminal interaction status", "interactions.terminal.status_unsupported");
  auto truncated = frames(); truncated.resize(4);
  check(stream(truncated), ErrorKind::Truncated, "interaction lacks terminal resource", "interactions.terminal.missing");
  const auto cut = stream(truncated, {false, ErrorKind::Transport});
  CHECK(failure(cut, ErrorKind::Transport).error.reason.empty());
}
// A status the codec does not know is delivered. A terminal resource that carries one completes with an Unknown stop
// whose raw value is the status, and gains no native seal. A streamed status update that carries one changes nothing
// and stays in the raw events.
void unknown_statuses_are_kept() {
  const auto sealed = buffered(resource("[" + thought + "," + output + "]"));
  CHECK(complete(sealed).stop.kind == StopKind::EndTurn && complete(sealed).messages.at(0).native && complete(sealed).messages[0].native->complete());
  const std::string status = "paused_for_review";
  const auto kept = buffered(resource("[" + thought + "," + output + "]", status));
  const auto streamed = stream({created(), start(0, output), stop(0), end("[" + output + "]", status)});
  for (const auto* outcome : {&kept, &streamed}) {
    const auto& c = complete(*outcome);
    CHECK(c.stop.kind == StopKind::Unknown && c.stop.raw == status && c.joined_text() == "answer");
    CHECK(!c.messages.at(0).native || !c.messages[0].native->complete());
  }
  auto updated = frames();
  updated.insert(updated.begin() + 1, frame("interaction.status_update", R"(,"interaction_id":"i1","status":"paused_for_review")"));
  const auto finished = stream(updated);
  const auto& c = complete(finished);
  CHECK(c.stop.kind == StopKind::EndTurn && c.stop.raw == "completed" && c.joined_text() == "answer");
  CHECK(std::any_of(c.raw_events.begin(), c.raw_events.end(), [](const RawWire& event) {
    return event.type == "interaction.status_update" && event.payload->root().get("status").as_string() == "paused_for_review";
  }));
  // A failure-class word is not an unknown status: an update with it ends the stream, and so does a terminal resource
  // with it. An update with `incomplete`, a status of the lifecycle, changes nothing, and another spelling of a word
  // is an unknown status.
  const auto with_update = [](std::string_view word) {
    auto f = frames();
    f.insert(f.begin() + 1, frame("interaction.status_update", ",\"interaction_id\":\"i1\",\"status\":" + json::quote(word)));
    return stream(f);
  };
  const auto erred = with_update("error");
  CHECK(failure(erred, ErrorKind::Unsupported).error.reason == "interactions.status.update_unsupported");
  for (const std::string_view word : {"incomplete", "Error"}) {
    const auto kept_update = with_update(word);
    CHECK(complete(kept_update).stop.kind == StopKind::EndTurn && complete(kept_update).stop.raw == "completed");
  }
  const auto terminal_error = buffered(resource("[" + output + "]", "error"));
  const auto streamed_error = stream({created(), start(0, output), stop(0), end("[" + output + "]", "error")});
  for (const auto* outcome : {&terminal_error, &streamed_error})
    CHECK(failure(*outcome, ErrorKind::Unsupported).error.reason == "interactions.terminal.status_unsupported");
  const auto respelled = buffered(resource("[" + output + "]", "Error"));
  CHECK(complete(respelled).stop.kind == StopKind::Unknown && complete(respelled).stop.raw == "Error");
}
// The codec maps the lifecycle statuses in code, so a custom policy without one of the family's embedded rows decodes
// as before.
void embedded_rows_survive_a_custom_policy() {
  auto loaded = descriptor::load_policy(policy_edit::without_stop_row("google.interactions", "completed"), config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(loaded));
  const auto policy = std::get<descriptor::PolicySnapshot>(loaded);
  CHECK(policy->family("google.interactions")->stops.size() + 1 == descriptor::builtin_policy()->family("google.interactions")->stops.size());
  const auto loaded_descriptor = descriptor::load(descriptor_source, policy);
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded_descriptor));
  const auto& d = std::get<descriptor::ValidatedDescriptor>(loaded_descriptor);
  auto encoded = interactions::encode(d, request(), true);
  CHECK(std::holds_alternative<interactions::EncodedRequest>(encoded));
  const auto context = std::get<interactions::EncodedRequest>(encoded).context;
  for (const bool streaming : {false, true}) {
    Accumulator a; interactions::Codec c(d, streaming ? interactions::Mode::Sse : interactions::Mode::Buffered, a, context);
    if (streaming) {
      for (const auto& [event, data] : frames()) if (!c.frame(event, data)) break;
      c.finish();
    } else c.buffered(resource("[" + thought + "," + output + "]"), {});
    CHECK(a.outcome() && complete(*a.outcome()).stop.kind == StopKind::EndTurn && complete(*a.outcome()).stop.raw == "completed");
  }
}
// A step's text, its thought summary and its audio are one part each however many deltas make them, as in the buffered reply.
void long_streams_are_one_part_per_step() {
  constexpr size_t chunks = 3000;
  const std::string answer(chunks, 'x');
  std::string summary;
  for (size_t i = 0; i < chunks; ++i) summary += std::string(i ? "," : "") + R"({"type":"text","text":"s"})";
  const std::string whole_thought = R"({"type":"thought","signature":"SIG","summary":[)" + summary + "]}";
  const std::string whole_output = R"({"type":"model_output","content":[{"type":"text","text":")" + answer + R"("}]})";
  std::vector<Frame> f{created(), start(0, R"({"type":"thought","signature":"","summary":[]})"), start(1, R"({"type":"model_output","content":[]})")};
  for (size_t i = 0; i < chunks; ++i) f.push_back(delta(0, R"({"type":"thought_summary","content":{"type":"text","text":"s"}})"));
  f.push_back(delta(0, R"({"type":"thought_signature","signature":"SIG"})"));
  f.push_back(stop(0));
  for (size_t i = 0; i < chunks; ++i) f.push_back(delta(1, R"({"type":"text","text":"x"})"));
  f.push_back(stop(1));
  f.push_back(end("[" + whole_thought + "," + whole_output + "]", "completed"));
  f.push_back({"done", "[DONE]"});
  const auto live = stream(f);
  const auto whole = buffered(resource("[" + whole_thought + "," + whole_output + "]"));
  for (const auto* outcome : {&live, &whole}) {
    const auto& parts = complete(*outcome).messages[0].parts;
    CHECK(parts.size() == 2 && std::get<Thought>(parts[0]).summary.size() == chunks && std::get<Thought>(parts[0]).signature == "SIG");
    CHECK(std::get<Text>(parts[1]).value == answer);
  }
  CHECK(json::equal(complete(live).messages[0].wire_output->root(), complete(whole).messages[0].wire_output->root()));
}
// A body the encoder writes, compared byte for byte with the one it wrote before tool choices existed.
void same_bytes(const std::string& actual, std::string_view expected) {
  if (actual != expected) throw std::runtime_error("encoded bytes moved: " + actual);
}
// generation_config.tool_choice in every form, the checks that refuse it before anything is sent, and native replay
// that ignores it.
void typed_tool_choice() {
  using interactions::ToolChoice; using interactions::ToolChoiceMode;
  const auto encoded = [](const interactions::Request& value) {
    auto result = interactions::encode(desc(), value, false);
    CHECK(std::holds_alternative<interactions::EncodedRequest>(result)); return std::move(std::get<interactions::EncodedRequest>(result));
  };
  // required_tool keeps its bytes, a request without a choice keeps its own, and Any with that one function is
  // required_tool's choice.
  interactions::Request plain; plain.model = "fixture-model"; plain.max_output_tokens = 16;
  plain.tools.push_back({"lookup", "Find", own(R"({"type":"object"})")});
  plain.messages.push_back(Message{"", Role::User, {Text{"Hello"}}});
  auto forced = plain; forced.required_tool = "lookup";
  same_bytes(encoded(forced).body, R"({"model":"fixture-model","store":false,"stream":false,"service_tier":"standard","tools":[{"type":"function","name":"lookup","description":"Find","parameters":{"type":"object"}}],"generation_config":{"max_output_tokens":16,"tool_choice":{"allowed_tools":{"mode":"any","tools":["lookup"]}}},"input":[{"type":"user_input","content":[{"type":"text","text":"Hello"}]}]})");
  same_bytes(encoded(plain).body, R"({"model":"fixture-model","store":false,"stream":false,"service_tier":"standard","tools":[{"type":"function","name":"lookup","description":"Find","parameters":{"type":"object"}}],"generation_config":{"max_output_tokens":16},"input":[{"type":"user_input","content":[{"type":"text","text":"Hello"}]}]})");
  auto any = plain; any.tool_choice = ToolChoice{ToolChoiceMode::Any, std::vector<std::string>{"lookup"}};
  CHECK(encoded(any).body == encoded(forced).body);

  auto r = request(); r.tools.push_back({"fetch", "Fetch", own(R"({"type":"object"})")});
  const auto sent = [&](ToolChoice value) { auto q = r; q.tool_choice = std::move(value); return parse(encoded(q).body); };
  for (const auto& [mode, name] : std::vector<std::pair<ToolChoiceMode, std::string>>{
      {ToolChoiceMode::Auto, "auto"}, {ToolChoiceMode::Any, "any"}, {ToolChoiceMode::None, "none"}, {ToolChoiceMode::Validated, "validated"}}) {
    // A mode alone is the string form.
    const auto alone = sent(ToolChoice{mode, {}});
    const auto value = alone.root().get("generation_config").get("tool_choice");
    CHECK(value.is_string() && value.as_string() == name);
    // A mode with names is the object form.
    const auto limited = sent(ToolChoice{mode, std::vector<std::string>{"fetch", "lookup"}});
    CHECK(json::equal(limited.root().get("generation_config").get("tool_choice"),
                      parse(R"({"allowed_tools":{"mode":")" + name + R"(","tools":["fetch","lookup"]}})").root()));
  }
  // A refusal names the line of the case that was not refused.
  const auto refuse = [&](ToolChoice value, std::source_location at = std::source_location::current()) {
    auto q = r; q.tool_choice = std::move(value);
    auto result = interactions::encode(desc(), q, false);
    if (!std::holds_alternative<Error>(result) || std::get<Error>(result).kind != ErrorKind::InvalidRequest)
      throw std::runtime_error("tool choice not refused at line " + std::to_string(at.line()));
  };
  refuse(ToolChoice{static_cast<ToolChoiceMode>(99), {}});
  refuse(ToolChoice{static_cast<ToolChoiceMode>(99), std::vector<std::string>{"lookup"}});
  refuse(ToolChoice{ToolChoiceMode::Any, std::vector<std::string>{}});
  refuse(ToolChoice{ToolChoiceMode::Validated, std::vector<std::string>{"lookup", "lookup"}});
  refuse(ToolChoice{ToolChoiceMode::Auto, std::vector<std::string>{"missing"}});
  // A built-in tool has no name to allow.
  auto searched = r; searched.builtin_tools = {interactions::GoogleSearchTool{}};
  searched.tool_choice = ToolChoice{ToolChoiceMode::Any, std::vector<std::string>{"google_search"}};
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), searched, false)));
  auto both = r; both.required_tool = "lookup"; both.tool_choice = ToolChoice{ToolChoiceMode::Any, std::vector<std::string>{"lookup"}};
  CHECK(std::holds_alternative<Error>(interactions::encode(desc(), both, false)));

  // A choice is not bound into native replay, as required_tool is not: the next turn may choose differently.
  auto first = r; first.tool_choice = ToolChoice{ToolChoiceMode::Validated, std::vector<std::string>{"lookup"}};
  auto opened = encoded(first);
  Accumulator a; interactions::Codec c(desc(), interactions::Mode::Buffered, a, opened.context);
  c.buffered(resource("[" + thought + "," + call + "]", "requires_action"), {}); CHECK(a.outcome());
  const auto& m = complete(*a.outcome()).messages.at(0); CHECK(m.native && m.native->complete());
  auto next = first; next.messages.push_back(m); next.messages.push_back(Message{"", Role::Tool, {ToolResult{"call1", "one"}}});
  for (auto value : {ToolChoice{ToolChoiceMode::None, {}}, ToolChoice{ToolChoiceMode::Any, std::vector<std::string>{"fetch"}}}) {
    next.tool_choice = value; encoded(next);
  }
  next.tool_choice.reset(); encoded(next);
  next.required_tool = "fetch"; encoded(next);
  next.thinking_level = "high";
  auto changed = interactions::encode(desc(), next, false);
  CHECK(std::holds_alternative<Error>(changed) && std::get<Error>(changed).kind == ErrorKind::ReplayIneligible);
}
void live_empty_input_and_idle_status() {
  auto live = interactions::Request::live("fixture-model", "Live system", false);
  live.input_mode = "immediate";
  const auto enc_r = interactions::encode(desc(), live, false);
  CHECK(std::holds_alternative<interactions::EncodedRequest>(enc_r));
  const auto& enc = std::get<interactions::EncodedRequest>(enc_r);
  CHECK(enc.context && !enc.context->replay_eligible());
  const auto wire = parse(enc.body);
  CHECK(wire.root().get("model").as_string() == "fixture-model");
  CHECK(!wire.root().get("store").as_bool());
  CHECK(wire.root().get("input_mode").as_string() == "immediate");
  CHECK(wire.root().get("system_instruction").as_string() == "Live system");
  CHECK(!wire.root().get("input").valid());

  // Streaming empty-input creation is refused, invalid input_mode is refused, and lifecycle ops reject empty-input flags.
  CHECK(std::get<Error>(interactions::encode(desc(), live, true)).reason == "request.interactions.empty_input_streaming_unsupported");
  auto bad_mode = live; bad_mode.input_mode = "auto";
  CHECK(std::get<Error>(interactions::encode(desc(), bad_mode, false)).reason == "request.interactions.invalid_input_mode");
  auto bad_lifecycle = live; bad_lifecycle.lifecycle = interactions::Lifecycle::Get; bad_lifecycle.interaction_id = "int_1";
  CHECK(std::get<Error>(interactions::encode(desc(), bad_lifecycle, false)).reason == "request.interactions.lifecycle_request_invalid");
  auto bad_enum = request(); bad_enum.lifecycle = static_cast<interactions::Lifecycle>(7);
  CHECK(std::get<Error>(interactions::encode(desc(), bad_enum, false)).reason == "request.interactions.lifecycle_request_invalid");

  // Buffered `status: "idle"` maps to StopKind::Pending; streaming refuses it.
  const auto idle = complete(buffered(resource("[]", "idle")));
  CHECK(idle.stop.kind == StopKind::Pending && idle.stop.raw == "idle" && idle.messages.at(0).id == "i1");
  CHECK(failure(stream({created(), end("[]", "idle")}), ErrorKind::Unsupported).error.reason ==
        "interactions.terminal.status_unsupported");
}
int main() {
  try { served_model_is_recorded(); long_streams_are_one_part_per_step(); service_tool_steps(); service_request_controls(); background_and_lifecycle(); failure_reasons(); unknown_statuses_are_kept(); embedded_rows_survive_a_custom_policy(); creation_without_status_transcription(); raw_observation_ownership(); named_error_raw_ownership(); stateless_missing_resource_id(); missing_terminal_usage(); exact_steps_and_replay(); input_boundaries(); thinking_level_xhigh(); lifecycle_and_errors(); unknown_usage_and_signature(); modality_keyed_usage(); uncached_input_and_unmapped_counters();
    typed_tool_choice(); live_empty_input_and_idle_status();
    std::cout << "Interactions semantic contracts passed\n"; return 0;
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
