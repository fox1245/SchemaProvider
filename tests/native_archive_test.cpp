#include "core/native_archive.h"
#include "core/native.h"
#include "codecs/chat.h"
#include "codecs/messages.h"
#include "codecs/messages_request.h"
#include "codecs/responses.h"
#include "codecs/gemini.h"
#include "codecs/gemini_request.h"
#include "codecs/interactions.h"
#include "codecs/interactions_request.h"
#include "codecs/responses_request.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "sp/config_defaults.h"
#include "json/json.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <type_traits>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace sp;
#define CHECK(c) do { if (!(c)) throw std::runtime_error("archive check failed at " + std::to_string(__LINE__)); } while(false)
struct Fixture {
  std::string root;
  Fixture() {
    // Custody rejects symlink traversal, including macOS /tmp and /var aliases.
    const auto parent = std::filesystem::canonical(std::filesystem::temp_directory_path());
    auto path = (parent / "sp-native-archive-XXXXXX").string();
    const auto* directory = ::mkdtemp(path.data());
    CHECK(directory);
    root = directory;
  }
  ~Fixture() { std::error_code e;std::filesystem::remove_all(root,e); }
  std::string directory() const { return root+"/records"; }
  std::string key() const { return root+"/activation"; }
};
descriptor::ValidatedDescriptor desc(std::string_view family="anthropic.messages",std::string_view base="http://127.0.0.1:18080") {
  const auto route=family=="anthropic.messages"?"/v1/messages":family=="openai.chat"?"/chat/completions":"/v1/responses";
  auto loaded=descriptor::load("{\"descriptor_version\":1,\"revision\":1,\"id\":\"archive-fixture\",\"family\":"+json::quote(family)+",\"connection\":{\"base_url\":"+json::quote(base)+",\"paths\":{\"buffered\":"+json::quote(route)+",\"streaming\":"+json::quote(route)+"}}}");
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
std::shared_ptr<const json::Document> document(std::string_view bytes) {
  auto parsed=json::parse(bytes);CHECK(std::holds_alternative<json::Document>(parsed));return std::make_shared<const json::Document>(std::get<json::Document>(std::move(parsed)));
}
std::shared_ptr<NativeArchive> admitted(NativeArchive::Activation a) { CHECK(std::holds_alternative<std::shared_ptr<NativeArchive>>(a));return std::get<std::shared_ptr<NativeArchive>>(std::move(a)); }
std::string saved(NativeArchive::Saved s) {CHECK(std::holds_alternative<std::string>(s));return std::get<std::string>(std::move(s));}
std::vector<Message> loaded(NativeArchive::Loaded l) {CHECK(std::holds_alternative<std::vector<Message>>(l));return std::get<std::vector<Message>>(std::move(l));}
Message user(std::string s) {return Message{{},Role::User,{Text{std::move(s)}}};}
messages::Request request() {messages::Request r;r.model="fixture-model";r.account_scope="fixture-account";r.messages.push_back(user("hello"));return r;}
messages::EncodedRequest encoded(const descriptor::ValidatedDescriptor& d,const messages::Request& r) {auto e=messages::encode(d,r,false);CHECK(std::holds_alternative<messages::EncodedRequest>(e));return std::get<messages::EncodedRequest>(std::move(e));}
Message genuine(const descriptor::ValidatedDescriptor& d,const messages::Request& r,bool complete=true) {
  auto e=encoded(d,r);Accumulator a;messages::Codec c(d,messages::Mode::Buffered,a,e.context);
  c.buffered(R"({"id":"msg_archive","type":"message","role":"assistant","model":"fixture-model","content":[{"type":"thinking","thinking":"reason","signature":"synthetic-sensitive-signature"},{"type":"redacted_thinking","data":"synthetic-encrypted-state"},{"type":"text","text":"answer"}],"stop_reason":"end_turn","stop_sequence":null,"usage":{"input_tokens":2,"output_tokens":3}})",{complete,ErrorKind::Truncated});c.finish();CHECK(a.outcome());
  if(complete){CHECK(std::holds_alternative<Completion>(*a.outcome()));auto m=std::get<Completion>(*a.outcome()).messages.at(0);CHECK(m.native && m.native->complete());return m;}
  CHECK(std::holds_alternative<Failure>(*a.outcome()));auto m=std::get<Failure>(*a.outcome()).partial.messages.at(0);CHECK(m.native && !m.native->complete());return m;
}
std::string digest(std::string_view bytes) {
  const auto h=sp::crypto::sha256(bytes);std::string s;constexpr char digits[]="0123456789abcdef";for(auto c:h){s+=digits[c>>4];s+=digits[c&15];}return s;
}
void same_document(const std::shared_ptr<const json::Document>& a,const std::shared_ptr<const json::Document>& b) {CHECK(bool(a)==bool(b));if(a)CHECK(json::equal(a->root(),b->root()));}
void same_media(const Media& p,const Media& q) {
  CHECK(p.kind==q.kind && p.source==q.source && p.mime==q.mime && p.detail==q.detail &&
        p.reference==q.reference && p.name==q.name && p.id==q.id && p.transcript==q.transcript && bool(p.data)==bool(q.data));
  if(p.data)CHECK(*p.data==*q.data);
}
void same_part(const Part& a,const Part& b) {
  CHECK(a.index()==b.index());std::visit([&](const auto& p){using P=std::decay_t<decltype(p)>;const auto& q=std::get<P>(b);
    if constexpr(std::is_same_v<P,Text>) CHECK(p.value==q.value);
    else if constexpr(std::is_same_v<P,Refusal>) CHECK(p.text==q.text && p.raw_code==q.raw_code);
    else if constexpr(std::is_same_v<P,ToolCall> || std::is_same_v<P,InvalidToolCall>){CHECK(p.id==q.id && p.name==q.name && p.kind==q.kind && p.wire_type==q.wire_type);same_document(p.wire_metadata,q.wire_metadata);if constexpr(std::is_same_v<P,ToolCall>)same_document(p.input,q.input);else CHECK(p.raw_fragment==q.raw_fragment && p.reason==q.reason);}
    else if constexpr(std::is_same_v<P,Thinking>)CHECK(p.text==q.text && p.signature==q.signature);
    else if constexpr(std::is_same_v<P,RedactedThinking>)CHECK(p.data==q.data);
    else if constexpr(std::is_same_v<P,ServerToolResult>){CHECK(p.tool_use_id==q.tool_use_id && p.wire_type==q.wire_type);same_document(p.content,q.content);}
    else if constexpr(std::is_same_v<P,ToolResult>){
      CHECK(p.tool_use_id==q.tool_use_id && p.content==q.content && p.is_error==q.is_error && p.host.has_value()==q.host.has_value());
      if(p.host)CHECK(p.host->name==q.host->name && p.host->status==q.host->status && p.host->retryable==q.host->retryable && p.host->effect_uncertain==q.host->effect_uncertain);
      CHECK(p.content_parts.size()==q.content_parts.size());
      for(size_t i=0;i<p.content_parts.size();++i) {
        CHECK(p.content_parts[i].index()==q.content_parts[i].index());
        if(const auto* text=std::get_if<Text>(&p.content_parts[i]))CHECK(text->value==std::get<Text>(q.content_parts[i]).value);
        else same_media(std::get<Media>(p.content_parts[i]),std::get<Media>(q.content_parts[i]));
      }
    }
    else if constexpr(std::is_same_v<P,Reasoning>)CHECK(p.id==q.id && p.summary==q.summary && p.encrypted_content==q.encrypted_content && p.status==q.status && p.content==q.content);
    else if constexpr(std::is_same_v<P,Opaque>){CHECK(p.wire_type==q.wire_type);same_document(p.wire_metadata,q.wire_metadata);}
    else if constexpr(std::is_same_v<P,Media>)same_media(p,q);
    else if constexpr(std::is_same_v<P,Thought>)CHECK(p.summary==q.summary && p.signature==q.signature);
  },a);
}
void full_portable_and_native_roundtrip() {
  Fixture f;auto d=desc();auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"owner-a",d));
  auto object=document(R"({"second":[1,true,null],"first":{"x":"value","float":1.0,"negative_zero":-0.0,"signed":-4,"large":18446744073709551615}})");
  ToolCall call{"call","lookup",ToolCallKind::ApprovalRequest,object,"function_call",object};
  InvalidToolCall invalid{"bad","lookup",ToolCallKind::ClientExecuted,"{",InvalidReason::Truncated,"function_call",object};
  Message portable{"portable",Role::Developer,{Text{std::string("a\0b",3)},Refusal{"no","policy"},call,invalid,Thinking{"t",std::string{}},RedactedThinking{"redacted"},ServerToolResult{"server","search_result",object},ToolResult{"call","error",true},Reasoning{"reason",{"one","two"},"encrypted","completed",{"body"}},Opaque{"future",object},Media::image("image/png",std::make_shared<const std::string>("AAEC"),ImageDetail::Original),Thought{{"thought"},"sig"}}, {},document(R"([{"raw":"ordered"},{"raw":"group"}])")};
  std::get<ToolResult>(portable.parts[7]).host=ToolResultHostMetadata{"lookup","uncertain",true,true};
  ToolResult extended{"nested","",true,ToolResultHostMetadata{"lookup","uncertain",true,true}};
  auto audio=Media::audio("audio/l16;rate=24000",std::make_shared<const std::string>("AQID"));
  audio.name="spoken.raw";audio.id="audio_identity";audio.transcript="spoken text";
  auto image=Media::image("image/png",std::make_shared<const std::string>("AAEC"),ImageDetail::High);
  image.name="image.png";
  extended.content_parts={Text{std::string("nested\0text",11)},audio,
      Media::url(MediaKind::Video,"https://example.test/clip","video/mp4"),image,
      Media::file(MediaKind::Document,"file-owned","application/pdf"),Text{"last"}};
  std::get<Media>(extended.content_parts[4]).name="invoice.pdf";
  portable.parts.emplace_back(extended);
  const auto ref=saved(a->save({portable},"portable-call"));a.reset();a=admitted(NativeArchive::open(f.directory(),f.key(),"owner-a",d));auto h=loaded(a->load(ref,"portable-call"));CHECK(h.size()==1 && !h[0].native && h[0].id==portable.id && h[0].role==portable.role && h[0].parts.size()==portable.parts.size());same_document(portable.wire_output,h[0].wire_output);for(size_t i=0;i<portable.parts.size();++i)same_part(portable.parts[i],h[0].parts[i]);
  std::get<Text>(h[0].parts[0]).value="edited portable";const auto edited=saved(a->save(h,"portable-call"));CHECK(edited!=ref);CHECK(!loaded(a->load(edited,"portable-call"))[0].native);
  auto r=request();r.messages.push_back(genuine(d,r));r.messages.push_back(user("continue"));auto native_ref=saved(a->save(r.messages,"native-call"));auto restored=loaded(a->load(native_ref,"native-call"));auto replay=r;replay.messages=restored;CHECK(encoded(d,replay).body==encoded(d,r).body);
  std::get<Thinking>(restored[1].parts[0]).signature="changed";CHECK(std::holds_alternative<Error>(a->save(restored,"native-call")));replay.messages=restored;CHECK(std::holds_alternative<Error>(messages::encode(d,replay,false)));
  replay.messages=loaded(a->load(native_ref,"native-call"));replay.messages[1].native.reset();CHECK(std::holds_alternative<Error>(messages::encode(d,replay,false)));
  replay=r;replay.account_scope="other-account";CHECK(std::holds_alternative<Error>(messages::encode(d,replay,false)));replay=r;replay.model="other-model";CHECK(std::holds_alternative<Error>(messages::encode(d,replay,false)));replay=r;replay.messages.insert(replay.messages.begin(),user("stale prefix"));CHECK(std::holds_alternative<Error>(messages::encode(d,replay,false)));
  replay=r;replay.messages=loaded(a->load(native_ref,"native-call"));replay.max_tokens=1234;
  const auto resized_messages=document(encoded(d,replay).body);
  CHECK(resized_messages->root().get("max_tokens").as_uint()==1234);
  CHECK(resized_messages->root().get("messages").at(1).get("content").at(0).get("signature").as_string()=="synthetic-sensitive-signature");
  auto incomplete=request();incomplete.messages.push_back(genuine(d,incomplete,false));auto incomplete_ref=saved(a->save(incomplete.messages,"partial"));incomplete.messages=loaded(a->load(incomplete_ref,"partial"));CHECK(incomplete.messages[1].native && !incomplete.messages[1].native->complete());CHECK(std::holds_alternative<Error>(messages::encode(d,incomplete,false)));
}
void responses_ordered_restart() {
  Fixture f;auto d=desc("openai.responses");auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"responses-owner",d));responses::Request r;r.model="fixture-model";r.account_scope="fixture-account";r.max_output_tokens=128;r.messages.push_back(user("hello"));auto e=responses::encode(d,r,false);CHECK(std::holds_alternative<responses::EncodedRequest>(e));
  Accumulator acc;responses::Codec codec(d,responses::Mode::Buffered,acc,std::get<responses::EncodedRequest>(e).context);
  codec.buffered(R"({"id":"resp_archive","object":"response","created_at":1,"model":"fixture-model","status":"completed","output":[{"id":"rs_1","type":"reasoning","status":"completed","summary":[{"type":"summary_text","text":"reason"}],"encrypted_content":"encrypted-native"},{"id":"msg_1","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"answer","annotations":[]}]}],"usage":{"input_tokens":2,"output_tokens":3,"total_tokens":5},"incomplete_details":null,"error":null})", {});
  CHECK(acc.outcome() && std::holds_alternative<Completion>(*acc.outcome()));
  auto m = std::get<Completion>(*acc.outcome()).messages.at(0);
  CHECK(m.native && m.native->complete());
  r.messages.push_back(m);
  r.messages.push_back(user("next"));
  auto expected = responses::encode(d, r, false);
  CHECK(std::holds_alternative<responses::EncodedRequest>(expected));
  auto ref = saved(a->save(r.messages, "response-call"));
  a.reset();
  a = admitted(NativeArchive::open(f.directory(), f.key(), "responses-owner", d));
  r.messages = loaded(a->load(ref, "response-call"));
  auto actual = responses::encode(d, r, false);
  CHECK(std::holds_alternative<responses::EncodedRequest>(actual));
  CHECK(std::get<responses::EncodedRequest>(actual).body == std::get<responses::EncodedRequest>(expected).body);
  same_document(m.wire_output, r.messages[1].wire_output);
  r.messages[1].wire_output=document(R"([])");CHECK(std::holds_alternative<Error>(responses::encode(d,r,false)));CHECK(std::holds_alternative<Error>(a->save(r.messages,"response-call")));
}
void chat_encrypted_legacy_to_canonical_restart() {
  Fixture f;auto d=desc("openai.chat","https://openrouter.ai");
  chat::Request initial;initial.model="fixture-model";initial.max_output_tokens=128;initial.messages.push_back({Role::User,"hello"});
  auto e=chat::encode(d,initial,false);CHECK(std::holds_alternative<chat::EncodedRequest>(e));
  Accumulator acc;chat::Codec codec(d,chat::Mode::Buffered,acc,{},std::get<chat::EncodedRequest>(e).context);
  CHECK(codec.buffered(R"({"id":"chat_archive","object":"chat.completion","created":1,"model":"fixture-model","choices":[{"index":0,"message":{"role":"assistant","content":"answer","reasoning":"consider","reasoning_details":[{"type":"reasoning.encrypted","data":"synthetic-encrypted","id":"rd_1","format":"provider-native","index":0}]},"finish_reason":"stop"}],"usage":{"prompt_tokens":2,"completion_tokens":3,"total_tokens":5}})",{}));
  CHECK(acc.outcome() && std::holds_alternative<Completion>(*acc.outcome()));const auto native=std::get<Completion>(*acc.outcome()).messages.at(0);CHECK(native.native && native.native->complete());
  auto follow=initial;follow.messages.clear();follow.canonical_messages={user("hello"),native,user("continue")};
  auto expected=chat::encode(d,follow,false);CHECK(std::holds_alternative<chat::EncodedRequest>(expected));
  auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"chat-owner",d));auto ref=saved(a->save(follow.canonical_messages,"chat-call"));a.reset();
  a=admitted(NativeArchive::open(f.directory(),f.key(),"chat-owner",d));follow.canonical_messages=loaded(a->load(ref,"chat-call"));
  auto actual=chat::encode(d,follow,false);CHECK(std::holds_alternative<chat::EncodedRequest>(actual));CHECK(std::get<chat::EncodedRequest>(actual).body==std::get<chat::EncodedRequest>(expected).body);
  follow.canonical_messages[1].native.reset();CHECK(std::holds_alternative<Error>(chat::encode(d,follow,false)));
  follow.canonical_messages=loaded(a->load(ref,"chat-call"));follow.max_output_tokens=256;
  const auto resized_chat=chat::encode(d,follow,false);CHECK(std::holds_alternative<chat::EncodedRequest>(resized_chat));
  const auto resized_body=document(std::get<chat::EncodedRequest>(resized_chat).body);
  CHECK(resized_body->root().get("max_tokens").as_uint()==256);
  CHECK(resized_body->root().get("messages").at(1).get("reasoning_details").at(0).get("data").as_string()=="synthetic-encrypted");
  follow.max_output_tokens=128;
  for(auto& part:follow.canonical_messages[1].parts)if(auto* opaque=std::get_if<Opaque>(&part))opaque->wire_metadata=document(R"({"type":"reasoning_details","details":[]})");
  CHECK(std::holds_alternative<Error>(chat::encode(d,follow,false)));CHECK(std::holds_alternative<Error>(a->save(follow.canonical_messages,"chat-call")));
}
// A model-routed Generate descriptor ({model} in both paths) restores its sealed history like a literal one.
std::string routed_paths(std::string json, bool routed) {
  if (!routed) return json;
  for (auto at = json.find("/fixture-model:"); at != std::string::npos; at = json.find("/fixture-model:")) json.replace(at + 1, 13, "{model}");
  return json;
}
void google_tool_loop_restart() {
  for (const bool routed : {false, true}) {
    Fixture f;
    auto admitted_descriptor=descriptor::load(routed_paths(R"({"descriptor_version":1,"revision":1,"id":"archive-gemini","family":"google.generate","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1beta/models/fixture-model:generateContent","streaming":"/v1beta/models/fixture-model:streamGenerateContent?alt=sse"}}})", routed));
    CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(admitted_descriptor));auto d=std::get<descriptor::ValidatedDescriptor>(std::move(admitted_descriptor));
    gemini::Request r;r.model="fixture-model";r.account_scope="fixture-account";r.max_output_tokens=2048;r.thinking_budget=1024;r.messages.push_back(user("question"));r.tools.push_back({"lookup","Find value",document(R"({"type":"object","properties":{"x":{"type":"integer"}}})")});
    auto e=gemini::encode(d,r,false);CHECK(std::holds_alternative<gemini::EncodedRequest>(e));Accumulator acc;gemini::Codec codec(d,gemini::Mode::Buffered,acc,std::get<gemini::EncodedRequest>(e).context);
    codec.buffered(R"({"modelVersion":"fixture-model","responseId":"generation","candidates":[{"index":0,"content":{"role":"model","parts":[{"text":"Consider","thought":true,"thoughtSignature":"THOUGHT_SIG"},{"functionCall":{"id":"call_owned","name":"lookup","args":{"x":1}},"thoughtSignature":"CALL_SIG"},{"thoughtSignature":"EMPTY_SIG"}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":10,"candidatesTokenCount":7,"thoughtsTokenCount":3,"totalTokenCount":20}})",{});
    CHECK(acc.outcome() && std::holds_alternative<Completion>(*acc.outcome()));r.messages.push_back(std::get<Completion>(*acc.outcome()).messages.at(0));r.messages.push_back(Message{"",Role::Tool,{ToolResult{"call_owned",R"({"result":1})"}}});
    auto expected=gemini::encode(d,r,false);CHECK(std::holds_alternative<gemini::EncodedRequest>(expected));auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"google-owner",d));auto ref=saved(a->save(r.messages,"gemini-tool-call"));a.reset();a=admitted(NativeArchive::open(f.directory(),f.key(),"google-owner",d));r.messages=loaded(a->load(ref,"gemini-tool-call"));auto actual=gemini::encode(d,r,false);CHECK(std::holds_alternative<gemini::EncodedRequest>(actual));CHECK(std::get<gemini::EncodedRequest>(actual).body==std::get<gemini::EncodedRequest>(expected).body);
    std::get<Thinking>(r.messages[1].parts[0]).signature="edited";CHECK(std::holds_alternative<Error>(gemini::encode(d,r,false)));CHECK(std::holds_alternative<Error>(a->save(r.messages,"gemini-tool-call")));
  }
  {
    Fixture f;
    auto admitted_descriptor=descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"archive-interactions","family":"google.interactions","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1beta/interactions","streaming":"/v1beta/interactions"}}})");
    CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(admitted_descriptor));auto d=std::get<descriptor::ValidatedDescriptor>(std::move(admitted_descriptor));
    interactions::Request r;r.model="fixture-model";r.account_scope="fixture-account";r.max_output_tokens=128;r.thinking_level="low";r.messages.push_back(user("question"));r.tools.push_back({"lookup","Find",document(R"({"type":"object","properties":{"x":{"type":"integer"}}})")});
    auto e=interactions::encode(d,r,false);CHECK(std::holds_alternative<interactions::EncodedRequest>(e));Accumulator acc;interactions::Codec codec(d,interactions::Mode::Buffered,acc,std::get<interactions::EncodedRequest>(e).context);
    codec.buffered(R"({"id":"i1","model":"fixture-model","status":"requires_action","steps":[{"type":"thought","signature":"FINAL_OPAQUE","summary":[{"type":"text","text":"first"},{"type":"text","text":"second"}],"extra":"retain"},{"type":"function_call","id":"call1","name":"lookup","arguments":{"x":1}}],"usage":{"total_input_tokens":100,"total_output_tokens":25,"total_thought_tokens":22,"total_tokens":147,"total_tool_use_tokens":50}})",{});
    CHECK(acc.outcome() && std::holds_alternative<Completion>(*acc.outcome()));r.messages.push_back(std::get<Completion>(*acc.outcome()).messages.at(0));r.messages.push_back(Message{"",Role::Tool,{ToolResult{"call1","one"}}});
    auto expected=interactions::encode(d,r,false);CHECK(std::holds_alternative<interactions::EncodedRequest>(expected));auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"google-owner",d));auto ref=saved(a->save(r.messages,"interactions-tool-call"));a.reset();a=admitted(NativeArchive::open(f.directory(),f.key(),"google-owner",d));r.messages=loaded(a->load(ref,"interactions-tool-call"));auto actual=interactions::encode(d,r,false);CHECK(std::holds_alternative<interactions::EncodedRequest>(actual));CHECK(std::get<interactions::EncodedRequest>(actual).body==std::get<interactions::EncodedRequest>(expected).body);
    std::get<Thought>(r.messages[1].parts[0]).signature="edited";CHECK(std::holds_alternative<Error>(interactions::encode(d,r,false)));CHECK(std::holds_alternative<Error>(a->save(r.messages,"interactions-tool-call")));
  }
}
void deprivileged_decode_preserves_result_without_issuing_seals() {
  auto admitted_descriptor=descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"decode-only-gemini","family":"google.generate","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1beta/models/fixture-model:generateContent","streaming":"/v1beta/models/fixture-model:streamGenerateContent?alt=sse"}}})");
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(admitted_descriptor));auto d=std::get<descriptor::ValidatedDescriptor>(std::move(admitted_descriptor));
  gemini::Request request;request.model="fixture-model";request.account_scope="fixture-account";request.max_output_tokens=2048;request.thinking_budget=1024;request.messages.push_back(user("question"));request.tools.push_back({"lookup","Find",document(R"({"type":"object","properties":{"x":{"type":"integer"}}})")});
  auto encoded=gemini::encode(d,request,false);CHECK(std::holds_alternative<gemini::EncodedRequest>(encoded));const auto original=std::get<gemini::EncodedRequest>(encoded).context;
  auto scope=original->decoding_only();CHECK(original->replay_eligible() && !scope->replay_eligible());CHECK(scope->matches_descriptor(d) && scope->model()=="fixture-model" && scope->client_tool_declared("lookup"));CHECK(!scope->decoding_only()->replay_eligible());
  const auto parts=document(R"([{"text":"Consider","thought":true,"thoughtSignature":"DECODE_ONLY_THOUGHT"},{"functionCall":{"id":"call_control","name":"lookup","args":{"x":1}},"thoughtSignature":"DECODE_ONLY_CALL"}])");
  Accumulator accumulator;gemini::Codec codec(d,gemini::Mode::Buffered,accumulator,scope);
  codec.buffered("{\"modelVersion\":\"fixture-model\",\"responseId\":\"control\",\"candidates\":[{\"index\":0,\"content\":{\"role\":\"model\",\"parts\":"+parts->root().dump()+"},\"finishReason\":\"STOP\"}],\"usageMetadata\":{\"promptTokenCount\":10,\"candidatesTokenCount\":7,\"thoughtsTokenCount\":3,\"totalTokenCount\":20}}",{});
  CHECK(accumulator.outcome() && std::holds_alternative<Completion>(*accumulator.outcome()));const auto& result=std::get<Completion>(*accumulator.outcome());const auto& message=result.messages.at(0);
  CHECK(!message.native && message.wire_output && json::equal(message.wire_output->root(),parts->root()));CHECK(std::get<Thinking>(message.parts.at(0)).signature=="DECODE_ONLY_THOUGHT");CHECK(std::get<ToolCall>(message.parts.at(1)).name=="lookup");
  CHECK(result.usage.input_total && result.usage.input_total->value==10 && result.usage.output_total && result.usage.output_total->value==10 && result.stop.kind==StopKind::ToolUse);
  Fixture fixture;auto archive=admitted(NativeArchive::provision(fixture.directory(),fixture.key(),"decode-control",d));auto reference=saved(archive->save({message},"nonissuing-result"));auto restored=loaded(archive->load(reference,"nonissuing-result"));CHECK(!restored.at(0).native);same_document(message.wire_output,restored.at(0).wire_output);
  request.messages.push_back(restored.at(0));request.messages.push_back(Message{"",Role::Tool,{ToolResult{"call_control","one"}}});CHECK(std::holds_alternative<Error>(gemini::encode(d,request,false)));
}
void diagnostic_documents_roundtrip_without_executable_upgrade() {
  Fixture fixture;auto d=desc();auto archive=admitted(NativeArchive::provision(fixture.directory(),fixture.key(),"diagnostic-owner",d));
  auto parsed=json::parse(R"({"x":1,"x":2})");CHECK(std::holds_alternative<json::ParseError>(parsed));
  const auto diagnostic=std::make_shared<const json::Document>(std::move(std::get<json::ParseError>(parsed).context));
  Message message{"diagnostic",Role::Assistant,{InvalidToolCall{"bad","lookup",ToolCallKind::ClientExecuted,R"({"x":1,"x":2})",InvalidReason::DuplicateKey,"tool_use",diagnostic},Opaque{"future",diagnostic}}, {},diagnostic};
  auto reference=saved(archive->save({message},"diagnostic-call"));archive.reset();
  archive=admitted(NativeArchive::open(fixture.directory(),fixture.key(),"diagnostic-owner",d));
  auto restored=loaded(archive->load(reference,"diagnostic-call"));CHECK(restored.size()==1 && !restored[0].native);
  CHECK(restored[0].wire_output->root().dump()==R"({"x":1,"x":2})");
  const auto& invalid=std::get<InvalidToolCall>(restored[0].parts[0]);
  CHECK(invalid.id=="bad" && invalid.name=="lookup" && invalid.kind==ToolCallKind::ClientExecuted && invalid.reason==InvalidReason::DuplicateKey);
  CHECK(invalid.raw_fragment==R"({"x":1,"x":2})" && invalid.wire_metadata->root().dump()==R"({"x":1,"x":2})");
  const auto& opaque=std::get<Opaque>(restored[0].parts[1]);
  CHECK(opaque.wire_type=="future" && opaque.wire_metadata->root().dump()==R"({"x":1,"x":2})");
  auto executable=message;executable.parts={ToolCall{"bad","lookup",ToolCallKind::ClientExecuted,diagnostic}};
  const auto invalid_reference=saved(archive->save({executable},"invalid-executable"));
  CHECK(std::holds_alternative<Error>(archive->load(invalid_reference,"invalid-executable")));
  CHECK(std::holds_alternative<Error>(archive->load("spna2:"+reference.substr(6),"diagnostic-call")));
}
std::string with_member(json::Value object,std::string_view key,std::string_view raw) {
  std::string out="{";for(auto member:object.members()){if(out.size()>1)out+=',';out+=json::quote(member.key)+':'+(member.key==key?std::string(raw):member.value.dump());}return out+'}';
}
// The embedded policy with another model catalogue (admission data) or with another Messages
// header version (a wire fact).
descriptor::PolicySnapshot edited_policy(bool wire_fact) {
  auto source=document(config_defaults::descriptor_policy_json);const auto root=source->root();std::string edited;
  if(!wire_fact){auto catalogue=descriptor::load_catalogue(R"({"version":1,"models":[{"id":"archive-added-model","output_limit":4096}]})");CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(catalogue));
    auto added=descriptor::builtin_policy()->with_catalogue(std::get<descriptor::CatalogueSnapshot>(std::move(catalogue)));CHECK(std::holds_alternative<descriptor::PolicySnapshot>(added));return std::get<descriptor::PolicySnapshot>(std::move(added));}
  else{std::string families="[";for(auto family:root.get("families").elements()){if(families.size()>1)families+=',';
    if(family.get("family").as_string()=="anthropic.messages"){auto versions=document(with_member(family,"header_versions",R"(["2023-06-01","2026-01-01"])"));families+=with_member(versions->root(),"header_version","\"2026-01-01\"");}
    else families+=family.dump();}
    edited=with_member(root,"families",families+"]");}
  auto loaded=descriptor::load_policy(edited,config_defaults::codec_defaults_json);CHECK(std::holds_alternative<descriptor::PolicySnapshot>(loaded));return std::get<descriptor::PolicySnapshot>(std::move(loaded));
}
void descriptor_semantics_are_archive_authority() {
  Fixture fixture;auto original=desc();auto archive=admitted(NativeArchive::provision(fixture.directory(),fixture.key(),"semantic-owner",original));
  const std::string prefix=R"({"descriptor_version":1,"revision":1,"id":"archive-fixture","family":"anthropic.messages","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1/messages","streaming":"/v1/messages"}})";
  for(const auto mutation:std::array<std::string_view,6>{
      R"(,"bindings":{"model":"other_model"}})",R"(,"bindings":{"messages":"other_messages"}})",
      R"(,"bindings":{"stream":"other_stream"}})",R"(,"bindings":{"max_output_tokens":"other_cap"}})",
      R"(,"bindings":{"usage":["other_usage"]}})",R"(,"stop_reasons":{"custom_stop":"EndTurn"}})"}) {
    auto loaded_descriptor=descriptor::load(prefix+std::string(mutation));CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded_descriptor));
    auto changed=std::get<descriptor::ValidatedDescriptor>(std::move(loaded_descriptor));
    CHECK(!archive->matches_descriptor(changed));
    CHECK(std::holds_alternative<Error>(NativeArchive::open(fixture.directory(),fixture.key(),"semantic-owner",changed)));
  }
  CHECK(archive->matches_descriptor(original));
}
// Editing admission data keeps the replay identity: the archive opens under the edited policy and
// its history encodes exactly as before. A changed wire fact is a different native origin.
void admission_policy_edit_keeps_archive_replayable() {
  Fixture fixture;auto original=desc();auto archive=admitted(NativeArchive::provision(fixture.directory(),fixture.key(),"policy-owner",original));
  auto r=request();r.messages.push_back(genuine(original,r));r.messages.push_back(user("continue"));
  const auto reference=saved(archive->save(r.messages,"policy-call"));const auto expected=encoded(original,r).body;archive.reset();
  const std::string source=R"({"descriptor_version":1,"revision":1,"id":"archive-fixture","family":"anthropic.messages","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1/messages","streaming":"/v1/messages"}}})";
  auto admission=descriptor::load(source,edited_policy(false));CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(admission));
  const auto& edited=std::get<descriptor::ValidatedDescriptor>(admission);
  CHECK(edited.policy()->identity()==original.policy()->identity() && edited.policy()->content_digest()!=original.policy()->content_digest());
  archive=admitted(NativeArchive::open(fixture.directory(),fixture.key(),"policy-owner",edited));
  auto replay=r;replay.messages=loaded(archive->load(reference,"policy-call"));CHECK(encoded(edited,replay).body==expected);archive.reset();
  auto wire=descriptor::load(source,edited_policy(true));CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(wire));
  const auto& changed=std::get<descriptor::ValidatedDescriptor>(wire);
  CHECK(changed.policy()->identity()!=original.policy()->identity());
  CHECK(std::holds_alternative<Error>(NativeArchive::open(fixture.directory(),fixture.key(),"policy-owner",changed)));
  auto stale=r;CHECK(std::holds_alternative<Error>(messages::encode(changed,stale,false)));
}
void extended_tool_result_archive_bounds() {
  Fixture fixture;auto d=desc();NativeArchiveLimits limits;limits.max_parts=3;
  auto archive=admitted(NativeArchive::provision(fixture.directory(),fixture.key(),"nested-bounds",d,limits));
  ToolResult result{"call",""};result.content_parts={Text{"archive-marker"},Text{"last"}};
  Message message{{},Role::User,{result}};
  const auto reference=saved(archive->save({message},"nested"));
  auto restored=loaded(archive->load(reference,"nested"));
  same_part(message.parts[0],restored[0].parts[0]);
  auto excessive=message;std::get<ToolResult>(excessive.parts[0]).content_parts.emplace_back(Text{"third"});
  CHECK(std::holds_alternative<Error>(archive->save({excessive},"nested")));
  auto exclusive=message;std::get<ToolResult>(exclusive.parts[0]).content="legacy";
  CHECK(std::holds_alternative<Error>(archive->save({exclusive},"nested")));
  for(unsigned mutation=0;mutation<3;++mutation) {
    auto invalid=message;auto media=Media::image("image/png",std::make_shared<const std::string>("AAEC"));
    if(mutation==0)media.kind=static_cast<MediaKind>(255);
    if(mutation==1)media.source=static_cast<MediaSource>(255);
    if(mutation==2)media.detail=static_cast<ImageDetail>(255);
    std::get<ToolResult>(invalid.parts[0]).content_parts={media};
    const auto invalid_reference=saved(archive->save({invalid},"invalid-enum"));
    CHECK(std::holds_alternative<Error>(archive->load(invalid_reference,"invalid-enum")));
  }
  // Even a portable typed result never bypasses the archive's keyed authority.
  const auto path=fixture.directory()+"/"+reference.substr(6);
  std::ifstream input(path,std::ios::binary);
  const std::string bytes((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
  const auto offset=bytes.find("archive-marker");CHECK(offset!=std::string::npos);input.close();
  CHECK(::chmod(path.c_str(),0600)==0);
  const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);CHECK(fd>=0);
  const char changed='X';CHECK(::pwrite(fd,&changed,1,static_cast<off_t>(offset))==1);
  CHECK(::fchmod(fd,0400)==0);::close(fd);
  CHECK(std::holds_alternative<Error>(archive->load(reference,"nested")));
}
void process_restart(const char* executable) {
  Fixture f;auto d=desc();auto r=request();r.messages.push_back(genuine(d,r));r.messages.push_back(user("next"));auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"restart-owner",d));const auto ref=saved(a->save(r.messages,"restart-call"));const auto expected=digest(encoded(d,r).body);a.reset();
  const auto child=::fork();CHECK(child>=0);if(child==0){::execl(executable,executable,"--restart",f.root.c_str(),ref.c_str(),expected.c_str(),static_cast<char*>(nullptr));::_exit(127);}int status=0;CHECK(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
}
// Gemini names a function call that arrives without an id locally. Ids saved by one process must not be minted
// again by the process that resumes the conversation, so each step below runs in a process of its own.
descriptor::ValidatedDescriptor gemini_descriptor() {
  auto loaded=descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"archive-gemini-local","family":"google.generate","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1beta/models/fixture-model:generateContent","streaming":"/v1beta/models/fixture-model:streamGenerateContent?alt=sse"}}})");
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
gemini::Request gemini_conversation() {
  gemini::Request r;r.model="fixture-model";r.account_scope="fixture-account";r.max_output_tokens=2048;r.messages.push_back(user("question"));
  r.tools.push_back({"lookup","Find value",document(R"({"type":"object","properties":{"x":{"type":"integer"}}})")});return r;
}
void gemini_reply_and_tool_result(const descriptor::ValidatedDescriptor& d, gemini::Request& r) {
  auto sent=gemini::encode(d,r,false);CHECK(std::holds_alternative<gemini::EncodedRequest>(sent));
  Accumulator acc;gemini::Codec codec(d,gemini::Mode::Buffered,acc,std::get<gemini::EncodedRequest>(sent).context);
  codec.buffered(R"({"modelVersion":"fixture-model","responseId":"generation","candidates":[{"index":0,"content":{"role":"model","parts":[{"functionCall":{"name":"lookup","args":{"x":1}}}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":10,"candidatesTokenCount":5,"totalTokenCount":15}})",{});
  CHECK(acc.outcome() && std::holds_alternative<Completion>(*acc.outcome()));
  r.messages.push_back(std::get<Completion>(*acc.outcome()).messages.at(0));
  r.messages.push_back(Message{"",Role::Tool,{ToolResult{std::get<ToolCall>(r.messages.back().parts.at(0)).id,R"({"result":1})"}}});
}
void gemini_save_history(const std::string& root) {
  auto d=gemini_descriptor();auto r=gemini_conversation();gemini_reply_and_tool_result(d,r);
  CHECK(std::holds_alternative<gemini::EncodedRequest>(gemini::encode(d,r,false)));
  auto a=admitted(NativeArchive::provision(root+"/records",root+"/activation","gemini-owner",d));
  std::ofstream(root+"/reference")<<saved(a->save(r.messages,"gemini-local-call"));
}
void gemini_resume_history(const std::string& root) {
  auto d=gemini_descriptor();auto r=gemini_conversation();
  auto a=admitted(NativeArchive::open(root+"/records",root+"/activation","gemini-owner",d));
  std::string reference;std::ifstream(root+"/reference")>>reference;CHECK(!reference.empty());
  r.messages=loaded(a->load(reference,"gemini-local-call"));
  const auto saved_id=std::get<ToolCall>(r.messages.at(1).parts.at(0)).id;
  CHECK(saved_id.starts_with("gemini-local-") && std::holds_alternative<gemini::EncodedRequest>(gemini::encode(d,r,false)));
  gemini_reply_and_tool_result(d,r);
  CHECK(std::get<ToolCall>(r.messages.at(3).parts.at(0)).id!=saved_id);
  CHECK(std::holds_alternative<gemini::EncodedRequest>(gemini::encode(d,r,false)));
}
void run_gemini_step(const char* executable, const char* step, const std::string& root) {
  const auto child=::fork();CHECK(child>=0);
  if(child==0){::execl(executable,executable,step,root.c_str(),static_cast<char*>(nullptr));::_exit(127);}
  int status=0;CHECK(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
}
void gemini_local_call_ids_across_processes(const char* executable) {
  Fixture f;
  run_gemini_step(executable,"--gemini-save",f.root);
  run_gemini_step(executable,"--gemini-resume",f.root);
}
void identity_tamper_permissions_and_bounds() {
  Fixture f;auto d=desc();auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"owner-a",d));const auto ref=saved(a->save({user("first")},"call-one"));const auto path=f.directory()+"/"+ref.substr(6);
  CHECK(a->matches_descriptor(d));CHECK(!a->matches_descriptor(desc("anthropic.messages","http://127.0.0.1:18081")));
  CHECK(std::holds_alternative<Error>(a->load(ref,"other-call")));CHECK(std::holds_alternative<Error>(a->load("spna3:"+std::string(64,'0'),"call-one")));CHECK(std::holds_alternative<Error>(NativeArchive::open(f.directory(),f.key(),"owner-b",d)));CHECK(std::holds_alternative<Error>(NativeArchive::open(f.directory(),f.key(),"owner-a",desc("anthropic.messages","http://127.0.0.1:18081"))));
  CHECK(::chmod(path.c_str(),0644)==0);CHECK(std::holds_alternative<Error>(a->load(ref,"call-one")));CHECK(::chmod(path.c_str(),0400)==0);
  const auto original=path+".original";CHECK(::rename(path.c_str(),original.c_str())==0);CHECK(::symlink(original.c_str(),path.c_str())==0);CHECK(std::holds_alternative<Error>(a->load(ref,"call-one")));CHECK(::unlink(path.c_str())==0 && ::rename(original.c_str(),path.c_str())==0);
  CHECK(::chmod(path.c_str(),0600)==0);int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);CHECK(fd>=0);char byte=0;CHECK(::pread(fd,&byte,1,16)==1);byte^=1;CHECK(::pwrite(fd,&byte,1,16)==1);CHECK(::fchmod(fd,0400)==0);::close(fd);CHECK(std::holds_alternative<Error>(a->load(ref,"call-one")));
  CHECK(::chmod(path.c_str(),0600)==0);CHECK(::truncate(path.c_str(),7)==0 && ::chmod(path.c_str(),0400)==0);CHECK(std::holds_alternative<Error>(a->load(ref,"call-one")));
  const auto old=f.directory()+"-old";CHECK(::rename(f.directory().c_str(),old.c_str())==0 && ::mkdir(f.directory().c_str(),0700)==0);CHECK(std::holds_alternative<Error>(a->load(ref,"call-one")));CHECK(std::holds_alternative<Error>(NativeArchive::open(f.directory(),f.key(),"owner-a",d)));
  CHECK(!a->matches_descriptor(d));
  Fixture limited;NativeArchiveLimits limits;limits.max_records=1;auto bounded=admitted(NativeArchive::provision(limited.directory(),limited.key(),"limited",d,limits));auto first=saved(bounded->save({user("one")}));CHECK(saved(bounded->save({user("one")}))==first);CHECK(std::holds_alternative<Error>(bounded->save({user("two")})));bounded.reset();bounded=admitted(NativeArchive::open(limited.directory(),limited.key(),"limited",d,limits));CHECK(std::holds_alternative<Error>(bounded->save({user("two")})));CHECK(std::get<Text>(loaded(bounded->load(first))[0].parts[0]).value=="one");
  CHECK(::chmod(limited.key().c_str(),0600)==0);CHECK(std::holds_alternative<Error>(bounded->load(first)));CHECK(::chmod(limited.key().c_str(),0400)==0);const auto moved_key=limited.key()+".old";CHECK(::rename(limited.key().c_str(),moved_key.c_str())==0);std::filesystem::copy_file(moved_key,limited.key());CHECK(::chmod(limited.key().c_str(),0400)==0);CHECK(std::holds_alternative<Error>(bounded->load(first)));
  CHECK(!bounded->matches_descriptor(d));
  CHECK(std::holds_alternative<Error>(NativeArchive::open(limited.directory(),limited.key(),"limited",d,limits)));
  Fixture weak;CHECK(::chmod(weak.root.c_str(),0755)==0);CHECK(std::holds_alternative<Error>(NativeArchive::provision(weak.directory(),weak.key(),"owner",d)));
}
void capacity_cache_invalidation_and_concurrency() {
  const auto d = desc();
  // Exact max_store_bytes boundary, external tamper/foreign/orphan/.pending invalidation, and dual handles.
  {
    Fixture f;
    NativeArchiveLimits probe_limits;
    auto probe = admitted(NativeArchive::provision(f.directory(), f.key(), "probe", d, probe_limits));
    const std::string p0 = "rec-0-" + std::string(2500, 'a');
    const std::string p1 = "rec-1-" + std::string(2500, 'b');
    const std::string p2 = "rec-2-" + std::string(2500, 'c');
    const auto r0 = saved(probe->save({user(p0)}));
    const auto rec_size = std::filesystem::file_size(f.directory() + "/" + r0.substr(6));
    probe.reset();

    Fixture lim;
    NativeArchiveLimits limits;
    limits.max_records = 5;
    limits.max_bytes = 4096;
    limits.max_store_bytes = static_cast<uint64_t>(rec_size * 2);
    auto a = admitted(NativeArchive::provision(lim.directory(), lim.key(), "owner", d, limits));
    const auto r1 = saved(a->save({user(p0)}));
    const auto r2 = saved(a->save({user(p1)}));
    // Re-saving an existing record succeeds even when full, while a new record refuses.
    CHECK(saved(a->save({user(p1)})) == r2);
    CHECK(std::holds_alternative<Error>(a->save({user(p2)})));
    (void)r1;
  }
  {
    Fixture f;
    NativeArchiveLimits limits;
    limits.max_records = 4;
    auto a = admitted(NativeArchive::provision(f.directory(), f.key(), "owner", d, limits));
    auto b = admitted(NativeArchive::open(f.directory(), f.key(), "owner", d, limits));
    const auto r1 = saved(a->save({user("m1")}));
    const auto p1 = f.directory() + "/" + r1.substr(6);
    // Warm a's cache with another save.
    const auto r2 = saved(a->save({user("m2")}));
    (void)r2;

    // External chmod 0644 on an existing sealed record forces rescan -> fail closed until restored.
    CHECK(::chmod(p1.c_str(), 0644) == 0);
    CHECK(std::holds_alternative<Error>(a->save({user("m3-fail")})));
    CHECK(::chmod(p1.c_str(), 0400) == 0);

    // Concurrent second handle writes rec #3 -> a's watch sees external change and accounts it.
    const auto r3 = saved(b->save({user("m3-ok")}));
    (void)r3;
    const auto r4 = saved(a->save({user("m4-ok")}));
    (void)r4;
    CHECK(std::holds_alternative<Error>(a->save({user("m5-over")})));
    CHECK(std::holds_alternative<Error>(b->save({user("m5-over-b")})));
  }
  {
    Fixture f;
    NativeArchiveLimits limits;
    limits.max_records = 3;
    auto a = admitted(NativeArchive::provision(f.directory(), f.key(), "owner", d, limits));
    const auto r1 = saved(a->save({user("x1")}));
    // Orphan .pending-* file consumes capacity on next save via rescan.
    const auto pending = f.directory() + "/.pending-test";
    const int pfd = ::open(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(pfd >= 0);
    CHECK(::close(pfd) == 0);
    const auto r2 = saved(a->save({user("x2")}));
    (void)r2;
    CHECK(std::holds_alternative<Error>(a->save({user("x3-blocked-by-pending")})));
    // Foreign 0644 file rejects capacity rescan even when watch was warm.
    CHECK(::unlink(pending.c_str()) == 0);
    const auto r3 = saved(a->save({user("x3-ok")}));
    (void)r3;
    // Unlink an existing sealed record -> watch sees deletion and allows saving a replacement within max_records.
    CHECK(::unlink((f.directory() + "/" + r1.substr(6)).c_str()) == 0);
    const auto r4 = saved(a->save({user("x4-after-unlink")}));
    (void)r4;
  }
  {
    Fixture f;
    NativeArchiveLimits limits;
    limits.max_records = 4;
    auto a = admitted(NativeArchive::provision(f.directory(), f.key(), "owner", d, limits));
    (void)saved(a->save({user("f1")}));
    const auto foreign = f.directory() + "/foreign-file";
    const int ffd = ::open(foreign.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    CHECK(ffd >= 0);
    CHECK(::close(ffd) == 0);
    CHECK(std::holds_alternative<Error>(a->save({user("f2-blocked-by-0644")})));
    CHECK(::unlink(foreign.c_str()) == 0);
    (void)saved(a->save({user("f2-ok")}));
  }
  // Cross-process tight loop: two forked processes sharing an archive must never exceed max_records.
  {
    Fixture f;
    NativeArchiveLimits limits;
    limits.max_records = 40;
    auto root_archive = admitted(NativeArchive::provision(f.directory(), f.key(), "fork-owner", d, limits));
    root_archive.reset();
    int pipe_fds[2]{-1, -1};
    CHECK(::pipe(pipe_fds) == 0);
    const auto run_worker = [&](const char* prefix) {
      size_t ok_count = 0;
      auto worker = admitted(NativeArchive::open(f.directory(), f.key(), "fork-owner", d, limits));
      for (size_t i = 0; i < 30; ++i) {
        auto res = worker->save({user(std::string(prefix) + std::to_string(i))});
        if (std::holds_alternative<std::string>(res)) ++ok_count;
      }
      return ok_count;
    };
    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
      ::close(pipe_fds[0]);
      size_t count = 0;
      try { count = run_worker("child-"); } catch (...) { ::_exit(2); }
      const auto wrote = ::write(pipe_fds[1], &count, sizeof(count));
      ::close(pipe_fds[1]);
      ::_exit(wrote == static_cast<ssize_t>(sizeof(count)) ? 0 : 3);
    }
    ::close(pipe_fds[1]);
    const size_t parent_count = run_worker("parent-");
    size_t child_count = 0;
    const auto nread = ::read(pipe_fds[0], &child_count, sizeof(child_count));
    ::close(pipe_fds[0]);
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(nread == static_cast<ssize_t>(sizeof(child_count)));
    CHECK(parent_count + child_count == 40);
  }
}
}
// A tool result that carries an input block (#53) keeps it through a save and a load.
void input_block_restart() {
  Fixture f;auto d=desc("anthropic.messages","https://api.anthropic.com");auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"block-owner",d));
  ToolResult result{"call_kb",""};result.content_parts={Text{"one result"},Opaque{"search_result",document(R"({"type":"search_result","source":"kb://1","title":"T","content":[{"type":"text","text":"x"}]})")}};
  const std::vector<Message> history{Message{{},Role::User,{Opaque{"search_result",document(R"({"type":"search_result","source":"kb://2","title":"U","content":[{"type":"text","text":"y"}]})")},Text{"q"}}},Message{{},Role::User,{result}}};
  const auto ref=saved(a->save(history,"block-call"));const auto restored=loaded(a->load(ref,"block-call"));
  CHECK(restored.size()==2);same_part(restored[0].parts[0],history[0].parts[0]);
  const auto& back=std::get<ToolResult>(restored[1].parts[0]);CHECK(back.content_parts.size()==2);
  const auto* block=std::get_if<Opaque>(&back.content_parts[1]);CHECK(block && block->wire_type=="search_result" && block->wire_metadata->root().get("source").as_string()=="kb://1");
}
// A compaction summary that begins a history (#53) survives a save and a load: the record keeps the configuration it
// was answered under, so the restored summary still replays in place of the messages it summarizes.
void compaction_root_restart() {
  Fixture f;auto d=desc("anthropic.messages","https://api.anthropic.com");auto a=admitted(NativeArchive::provision(f.directory(),f.key(),"compaction-owner",d));
  auto r=request();r.messages.push_back(genuine(d,r));r.messages.push_back(user("more"));auto summarize=r;summarize.extensions=document(R"({"compaction":{"type":"summarize"}})");
  auto e=encoded(d,summarize);Accumulator acc;messages::Codec c(d,messages::Mode::Buffered,acc,e.context);
  c.buffered(R"({"id":"msg_summary","type":"message","role":"assistant","model":"fixture-model","content":[{"type":"compaction","content":"Summary.","signature":"c2ln"}],"stop_reason":"compaction","stop_sequence":null,"usage":{"input_tokens":0,"output_tokens":0}})",{true,ErrorKind::Truncated});c.finish();
  CHECK(std::holds_alternative<Completion>(*acc.outcome()));auto next=r;next.messages={std::get<Completion>(*acc.outcome()).messages.at(0),user("go on")};
  const auto expected=encoded(d,next).body;const auto ref=saved(a->save(next.messages,"compaction-call"));a.reset();
  a=admitted(NativeArchive::open(f.directory(),f.key(),"compaction-owner",d));next.messages=loaded(a->load(ref,"compaction-call"));
  CHECK(next.messages[0].native && next.messages[0].native->complete());CHECK(encoded(d,next).body==expected);
  next.system="changed";CHECK(std::holds_alternative<Error>(messages::encode(d,next,false)));
}
int main(int argc,char** argv) {
  try {
    if(argc==3 && std::string_view(argv[1])=="--gemini-save") {gemini_save_history(argv[2]);return 0;}
    if(argc==3 && std::string_view(argv[1])=="--gemini-resume") {gemini_resume_history(argv[2]);return 0;}
    if(argc==5 && std::string_view(argv[1])=="--restart") {const std::string root=argv[2];auto d=desc();auto a=admitted(NativeArchive::open(root+"/records",root+"/activation","restart-owner",d));auto r=request();r.messages=loaded(a->load(argv[3],"restart-call"));CHECK(digest(encoded(d,r).body)==argv[4]);return 0;}
    extended_tool_result_archive_bounds();
    compaction_root_restart();
    input_block_restart();
    full_portable_and_native_roundtrip();responses_ordered_restart();chat_encrypted_legacy_to_canonical_restart();google_tool_loop_restart();deprivileged_decode_preserves_result_without_issuing_seals();diagnostic_documents_roundtrip_without_executable_upgrade();descriptor_semantics_are_archive_authority();admission_policy_edit_keeps_archive_replayable();process_restart(argv[0]);gemini_local_call_ids_across_processes(argv[0]);identity_tamper_permissions_and_bounds();capacity_cache_invalidation_and_concurrency();std::cout<<"native archive behavioral tests passed\n";return 0;
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
