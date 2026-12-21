#include "codecs/conversations.h"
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
      R"({"descriptor_version":1,"revision":1,"id":"conversations-fixture","family":)" + json::quote(family) +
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
std::shared_ptr<const json::Document> doc_ptr(std::string_view text) {
  return std::make_shared<const json::Document>(parse(text));
}
template <class Req>
conversations::Encoded enc_ok(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = conversations::encode(d, r);
  CHECK(std::holds_alternative<conversations::Encoded>(res));
  return std::get<conversations::Encoded>(std::move(res));
}
template <class Req>
Error enc_err(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = conversations::encode(d, r);
  CHECK(std::holds_alternative<Error>(res));
  return std::get<Error>(std::move(res));
}

void test_encode_and_validation() {
  const auto openai = at(openai_origin);
  const auto google = at(google_origin);

  conversations::Create create;
  create.metadata = {{"env", "test"}, {"owner", "alice"}};
  create.items = {doc_ptr(R"({"type":"message","role":"user","content":"hello"})")};
  const auto c_enc = enc_ok(openai, create);
  CHECK(c_enc.method == "POST" && c_enc.path == "/v1/conversations" && !c_enc.charge_on_accept);
  CHECK(c_enc.model.empty());
  const auto c_doc = parse(c_enc.body);
  CHECK(c_doc.root().get("metadata").get("env").as_string() == "test" &&
        c_doc.root().get("items").size() == 1 &&
        c_doc.root().get("items").at(0).get("role").as_string() == "user");

  // Non-OpenAI origin refused.
  CHECK(enc_err(google, create).kind == ErrorKind::Unsupported);
  CHECK(enc_err(google, create).reason == "request.conversations.endpoint_not_admitted");

  // Empty create sends {}.
  const auto empty_c = enc_ok(openai, conversations::Create{});
  CHECK(empty_c.body == "{}");

  // Metadata validation.
  {
    conversations::Create bad;
    for (int i = 0; i < 17; ++i) bad.metadata.emplace_back("k" + std::to_string(i), "v");
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{"dup", "a"}, {"dup", "b"}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{"", "v"}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{"k", std::string(513, 'x')}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{std::string("\x01", 1) + "bad", "v"}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{"k", std::string("\xFF", 1)}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }

  // Items validation.
  {
    conversations::Create bad;
    bad.items = {doc_ptr(R"(["not-object"])")};
    CHECK(enc_err(openai, bad).reason == "request.conversations.items_invalid");
  }
  {
    conversations::CreateItems bad;
    bad.conversation_id = "conv_1";
    CHECK(enc_err(openai, bad).reason == "request.conversations.items_invalid");
  }

  // Path token validation.
  CHECK(enc_err(openai, conversations::Get{"../x"}).reason == "request.conversations.id_invalid");
  CHECK(enc_err(openai, conversations::Get{"."}).reason == "request.conversations.id_invalid");
  CHECK(enc_err(openai, conversations::Get{".."}).reason == "request.conversations.id_invalid");
  CHECK(enc_err(openai, conversations::GetItem{"conv_1", "bad/item"}).reason == "request.conversations.item_id_invalid");
  CHECK(enc_err(openai, conversations::DeleteItem{"bad/id", "item_1"}).reason == "request.conversations.id_invalid");

  // Update & Delete.
  const auto u_enc = enc_ok(openai, conversations::Update{"conv_1", {}});
  CHECK(u_enc.method == "POST" && u_enc.path == "/v1/conversations/conv_1" && u_enc.body == "{\"metadata\":{}}");
  CHECK(u_enc.model == "conv_1");
  const auto d_enc = enc_ok(openai, conversations::Delete{"conv_1"});
  CHECK(d_enc.method == "DELETE" && d_enc.path == "/v1/conversations/conv_1" && d_enc.content_type.empty());

  // CreateItems with repeated include.
  conversations::CreateItems ci;
  ci.conversation_id = "conv_1";
  ci.items = {doc_ptr(R"({"type":"message","role":"user","content":"yo"})")};
  ci.include = {"reasoning.encrypted_content", "file_search_call.results"};
  const auto ci_enc = enc_ok(openai, ci);
  CHECK(ci_enc.method == "POST" &&
        ci_enc.path == "/v1/conversations/conv_1/items?include[]=reasoning.encrypted_content&include[]=file_search_call.results");
  CHECK(ci_enc.model == "conv_1");

  // Duplicate/invalid include refused.
  {
    auto bad = ci;
    bad.include = {"a", "a"};
    CHECK(enc_err(openai, bad).reason == "request.conversations.include_invalid");
  }
  {
    auto bad = ci;
    bad.include = {"a&b=1"};
    CHECK(enc_err(openai, bad).reason == "request.conversations.include_invalid");
  }

  // GetItem context is conversation_id/item_id.
  const auto gi_enc = enc_ok(openai, conversations::GetItem{"conv_1", "item_2", {"message.output_text.logprobs"}});
  CHECK(gi_enc.method == "GET" &&
        gi_enc.path == "/v1/conversations/conv_1/items/item_2?include[]=message.output_text.logprobs" &&
        gi_enc.model == "conv_1/item_2");

  // ListItems query params and validation.
  conversations::ListItems li;
  li.conversation_id = "conv_1";
  li.limit = 10;
  li.after = "item_a+b";
  li.order = "asc";
  li.include = {"code_interpreter_call.outputs"};
  const auto li_enc = enc_ok(openai, li);
  CHECK(li_enc.method == "GET" &&
        li_enc.path == "/v1/conversations/conv_1/items?limit=10&after=item_a%2Bb&order=asc&include[]=code_interpreter_call.outputs");
  {
    auto bad = li;
    bad.limit = 0;
    CHECK(enc_err(openai, bad).reason == "request.conversations.limit_invalid");
  }
  {
    auto bad = li;
    bad.after = std::string(4097, 'a');
    CHECK(enc_err(openai, bad).reason == "request.conversations.cursor_invalid");
  }
  {
    auto bad = li;
    bad.order = "sideways";
    CHECK(enc_err(openai, bad).reason == "request.conversations.order_invalid");
  }

  // DeleteItem context is conversation_id (returns Conversation).
  const auto di_enc = enc_ok(openai, conversations::DeleteItem{"conv_1", "item_2"});
  CHECK(di_enc.method == "DELETE" && di_enc.path == "/v1/conversations/conv_1/items/item_2" &&
        di_enc.model == "conv_1");

  // Null document, key > 64 bytes, Update bad metadata, ListItems bad UTF-8/ctrl cursor, nested depth check.
  {
    conversations::Create bad;
    bad.items = {nullptr};
    CHECK(enc_err(openai, bad).reason == "request.conversations.items_invalid");
  }
  {
    conversations::Create bad;
    bad.metadata = {{std::string(65, 'k'), "v"}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::Update bad{"conv_1", {{"", "v"}}};
    CHECK(enc_err(openai, bad).reason == "request.conversations.metadata_invalid");
  }
  {
    conversations::ListItems bad;
    bad.conversation_id = "conv_1";
    bad.after = std::string("\xFF", 1);
    CHECK(enc_err(openai, bad).reason == "request.conversations.cursor_invalid");
    bad.after = std::string("a\nb");
    CHECK(enc_err(openai, bad).reason == "request.conversations.cursor_invalid");
  }
  {
    // Depth limit check: enclosing {"items":[...]} accounts for 2 levels.
    auto loaded_tight = descriptor::load_policy(
        std::string(config_defaults::descriptor_policy_json),
        [] {
          std::string s(config_defaults::codec_defaults_json);
          const auto p = s.find(R"("json_depth":)");
          const auto e = s.find(',', p);
          if (p != std::string::npos && e != std::string::npos) s.replace(p, e - p, R"("json_depth":4)");
          const auto rp = s.find(R"("request_bytes":)");
          const auto re = s.find(',', rp);
          if (rp != std::string::npos && re != std::string::npos) s.replace(rp, re - rp, R"("request_bytes":128)");
          return s;
        }());
    if (const auto* pol = std::get_if<descriptor::PolicySnapshot>(&loaded_tight)) {
      auto d_tight = descriptor::load(
          R"({"descriptor_version":1,"revision":1,"id":"tight","family":"openai.chat","connection":{"base_url":"https://api.openai.com","paths":{"buffered":"/v1/chat/completions","streaming":"/v1/chat/completions"}}})",
          *pol);
      CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(d_tight));
      conversations::CreateItems deep;
      deep.conversation_id = "conv_1";
      deep.items = {doc_ptr(R"({"a":{"b":{"c":1}}})")};  // item depth 3 + enclosing 2 = 5 > 4
      CHECK(enc_err(std::get<descriptor::ValidatedDescriptor>(d_tight), deep).reason == "request.conversations.size_limit");
      conversations::Create big;
      big.metadata = {{"k", std::string(200, 'v')}};
      CHECK(enc_err(std::get<descriptor::ValidatedDescriptor>(d_tight), big).reason == "request.conversations.size_limit");
    }
  }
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

  // Billing is None for all 8 operations.
  for (std::string_view op : {"create", "get", "update", "delete", "item_create", "item_get", "item_list", "item_delete"})
    CHECK(openai.policy()->endpoint_billing("conversations", openai_origin, op) == descriptor::EndpointBilling::None);

  // Create conversation + inspect outgoing Exchange::request.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"id":"conv_123","object":"conversation","created_at":1700000001,"metadata":{"env":"test"}})");
  };
  {
    auto out = call_sync(conversations::Create{{{"env", "test"}}, {}});
    CHECK(std::holds_alternative<conversations::Conversation>(out));
    const auto& c = std::get<conversations::Conversation>(out);
    CHECK(c.id == "conv_123" && c.origin == openai_origin && c.created_at == 1700000001ULL);
    CHECK(c.metadata && c.metadata->root().get("env").as_string() == "test");
    CHECK(c.raw && c.raw->root().get("object").as_string() == "conversation");
    CHECK(!wire->exchanges.empty());
    const auto& req = wire->exchanges.back()->request;
    CHECK(req.method == "POST" && req.url == "https://api.openai.com/v1/conversations" &&
          header(req, "Content-Type") == "application/json" &&
          header(req, "Authorization") == "Bearer synthetic-key");
  }

  // Get with mismatched id fails.
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"conv_other","object":"conversation"})"); };
  {
    auto out = call_sync(conversations::Get{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.conversation.id_mismatch");
  }

  // Update conversation.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"conv_123","object":"conversation","metadata":{"k":"v"}})");
  };
  {
    auto out = call_sync(conversations::Update{"conv_123", {{"k", "v"}}});
    CHECK(std::holds_alternative<conversations::Conversation>(out));
    CHECK(std::get<conversations::Conversation>(out).metadata->root().get("k").as_string() == "v");
  }

  // Remote error in 200 payload.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"error":{"message":"boom","type":"server_error"}})");
  };
  {
    auto out = call_sync(conversations::Get{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.kind == ErrorKind::RemoteFailure);
    CHECK(std::get<Failure>(out).error.reason == "conversations.response.remote_error");
  }

  // Delete: 200 JSON, 200 omitted id, 204 empty, 204 non-empty rejected, 200 empty rejected, 200 mismatch rejected.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"conv_123","object":"conversation.deleted","deleted":true})");
  };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<conversations::Deleted>(out));
    CHECK(std::get<conversations::Deleted>(out).id == "conv_123" && std::get<conversations::Deleted>(out).deleted);
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"deleted":true,"extra":"kept"})"); };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<conversations::Deleted>(out));
    const auto& del = std::get<conversations::Deleted>(out);
    CHECK(del.id == "conv_123" && del.deleted);
    bool kept_extra = false;
    for (const auto& ev : del.raw_events)
      if (ev.type == "conversations.response" && ev.payload &&
          ev.payload->root().get("extra").as_string() == "kept")
        kept_extra = true;
    CHECK(kept_extra);
  }
  wire->script = [](Exchange& e) { e.reply(204, "application/json", ""); };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<conversations::Deleted>(out));
    CHECK(std::get<conversations::Deleted>(out).id == "conv_123");
  }
  wire->script = [](Exchange& e) { e.reply(204, "application/json", R"({"deleted":true})"); };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.delete.unconfirmed");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", ""); };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.delete.unconfirmed");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"conv_other","deleted":true})"); };
  {
    auto out = call_sync(conversations::Delete{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.delete.unconfirmed");
  }

  // CreateItems and ListItems.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"object":"list","data":[{"id":"item_1","type":"message","role":"user","status":"completed"}],"first_id":"item_1","last_id":"item_1","has_more":true})");
  };
  {
    conversations::CreateItems ci;
    ci.conversation_id = "conv_123";
    ci.items = {doc_ptr(R"({"type":"message","role":"user","content":"hi"})")};
    auto out = call_sync(ci);
    CHECK(std::holds_alternative<conversations::Page>(out));
    const auto& p = std::get<conversations::Page>(out);
    CHECK(p.items.size() == 1 && p.items[0].id == "item_1" && p.items[0].role == "user" &&
          p.items[0].status == "completed" && p.items[0].raw && p.has_more && p.next == "item_1");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"object":"list","data":[],"has_more":true})"); };
  {
    auto out = call_sync(conversations::ListItems{"conv_123"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.page.cursor_missing");
  }

  // GetItem and mismatch.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"item_1","type":"message","role":"assistant","status":"completed"})");
  };
  {
    auto out = call_sync(conversations::GetItem{"conv_123", "item_1"});
    CHECK(std::holds_alternative<conversations::Item>(out));
    const auto& item = std::get<conversations::Item>(out);
    CHECK(item.id == "item_1" && item.type == "message" && item.role == "assistant");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"item_wrong","type":"message"})"); };
  {
    auto out = call_sync(conversations::GetItem{"conv_123", "item_1"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.item.id_mismatch");
  }

  // DeleteItem returns Conversation and checks conversation id.
  wire->script = [](Exchange& e) {
    e.reply(200, "application/json", R"({"id":"conv_123","object":"conversation","created_at":1700000001})");
  };
  {
    auto out = call_sync(conversations::DeleteItem{"conv_123", "item_1"});
    CHECK(std::holds_alternative<conversations::Conversation>(out));
    CHECK(std::get<conversations::Conversation>(out).id == "conv_123");
  }
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"conv_wrong","object":"conversation"})"); };
  {
    auto out = call_sync(conversations::DeleteItem{"conv_123", "item_1"});
    CHECK(std::holds_alternative<Failure>(out));
    CHECK(std::get<Failure>(out).error.reason == "conversations.conversation.id_mismatch");
  }

  // Direct codec checks: status 202 rejected for Deleted, non-object JSON rejected, abnormal close rejected.
  {
    Accumulator acc;
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Deleted, "conv_1");
    endpoints::Close close;
    close.status = 202;
    CHECK(!codec.buffered(R"({"id":"conv_1","deleted":true})", close));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "conversations.delete.unconfirmed");
  }
  {
    Accumulator acc;
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Conversation, "");
    CHECK(!codec.buffered("[]", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "conversations.response.not_object");
  }
  {
    Accumulator acc;
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Conversation, "");
    endpoints::Close close;
    close.normal = false;
    close.error = ErrorKind::Truncated;
    CHECK(!codec.buffered("{}", close));
    CHECK(std::get<Failure>(*acc.outcome()).error.kind == ErrorKind::Truncated);
  }
  // Delete deleted:false, id:123, max_parts overflow, small response budget, fail-closed typed_*.
  {
    Accumulator acc;
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Deleted, "conv_1");
    CHECK(!codec.buffered(R"({"id":"conv_1","deleted":false})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "conversations.delete.unconfirmed");
  }
  {
    Accumulator acc;
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Deleted, "conv_1");
    CHECK(!codec.buffered(R"({"id":123,"deleted":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "conversations.delete.unconfirmed");
  }
  {
    SemanticLimits lim;
    lim.max_parts = 1;
    Accumulator acc(lim);
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Items, "conv_1", lim);
    CHECK(!codec.buffered(R"({"data":[{"id":"i1"},{"id":"i2"}]})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "conversations.page.limit");
  }
  {
    SemanticLimits lim;
    lim.max_content_bytes = 64;
    lim.max_json_depth = 2;
    Accumulator acc(lim);
    conversations::Codec codec(openai, acc, conversations::Codec::Kind::Conversation, "");
    CHECK(codec.buffered(R"({"id":"c1"})", {}));
    CHECK(std::holds_alternative<conversations::Conversation>(conversations::typed_conversation(*acc.outcome())));
  }
  {
    sp::Completion empty{};
    CHECK(std::holds_alternative<Failure>(conversations::typed_conversation(empty)));
    CHECK(std::holds_alternative<Failure>(conversations::typed_item(empty)));
    CHECK(std::holds_alternative<Failure>(conversations::typed_page(empty)));
    CHECK(std::holds_alternative<Failure>(conversations::typed_deleted(empty)));
    conversations::Deleted d{};
    CHECK(!d.deleted);
  }
}
}  // namespace

int main() {
  try {
    test_encode_and_validation();
    test_codec_and_client();
    std::cout << "conversations_properties passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
