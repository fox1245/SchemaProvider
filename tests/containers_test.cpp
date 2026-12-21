#include "codecs/containers.h"
#include "core/endpoint_pricing.h"
#include "core/enum_names.h"
#include "descriptor/descriptor.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include "runtime/client.h"
#include "runtime/cost.h"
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
      R"({"descriptor_version":1,"revision":1,"id":"containers-fixture","family":)" + json::quote(family) +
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
containers::Encoded enc_ok(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = containers::encode(d, r);
  CHECK(std::holds_alternative<containers::Encoded>(res));
  return std::get<containers::Encoded>(std::move(res));
}
template <class Req>
Error enc_err(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = containers::encode(d, r);
  CHECK(std::holds_alternative<Error>(res));
  return std::get<Error>(std::move(res));
}
void test_encode_and_validation() {
  const auto openai = at(openai_origin);
  const auto google = at(google_origin);

  containers::Create create;
  create.name = "sandbox";
  create.file_ids = {"file-1", "file-2"};
  create.expires_after = containers::ExpiresAfter{"last_active_at", 20};
  create.memory_limit = "4g";
  create.network_policy = containers::NetworkPolicy{
      false, {"api.example.com"}, {{"api.example.com", "X-Token", "secret-1"}}};
  create.skills = {{"sk_1", std::string("2")}};
  create.inline_skills = {{"inl", "helper", "UEs=", "application/zip"}};
  const auto c_enc = enc_ok(openai, create);
  CHECK(c_enc.method == "POST" && c_enc.path == "/v1/containers" && c_enc.charge_on_accept);
  const auto c_doc = parse(c_enc.body);
  CHECK(c_doc.root().get("name").as_string() == "sandbox" &&
        c_doc.root().get("file_ids").size() == 2 &&
        c_doc.root().get("expires_after").get("anchor").as_string() == "last_active_at" &&
        c_doc.root().get("expires_after").get("minutes").as_uint() == 20u &&
        c_doc.root().get("memory_limit").as_string() == "4g" &&
        c_doc.root().get("network_policy").get("type").as_string() == "allowlist" &&
        c_doc.root().get("network_policy").get("domain_secrets").at(0).get("name").as_string() == "X-Token" &&
        c_doc.root().get("skills").size() == 2 &&
        c_doc.root().get("skills").at(0).get("version").as_string() == "2" &&
        c_doc.root().get("skills").at(1).get("type").as_string() == "inline");

  // Non-OpenAI origin refused.
  CHECK(enc_err(google, create).kind == ErrorKind::Unsupported);

  // Validation refusals.
  {
    auto bad = create;
    bad.expires_after->minutes = 0;
    CHECK(enc_err(openai, bad).reason == "request.containers.expires_after_invalid");
  }
  {
    auto bad = create;
    bad.expires_after->anchor = "created_at";
    CHECK(enc_err(openai, bad).reason == "request.containers.expires_after_invalid");
  }
  {
    auto bad = create;
    bad.memory_limit = "4G";
    CHECK(enc_err(openai, bad).reason == "request.containers.memory_limit_invalid");
  }
  {
    auto bad = create;
    bad.network_policy = containers::NetworkPolicy{true, {"a.com"}, {}};
    CHECK(enc_err(openai, bad).reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    bad.network_policy = containers::NetworkPolicy{false, {"a.com"}, {{"other.com", "X-Key", "v"}}};
    CHECK(enc_err(openai, bad).reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    bad.inline_skills[0].data = "not-base64!";
    CHECK(enc_err(openai, bad).reason == "request.containers.skills_invalid");
  }
  {
    auto bad = create;
    bad.file_ids = {"file-1", "file-1"};
    CHECK(enc_err(openai, bad).reason == "request.containers.file_ids_invalid");
  }
  {
    auto bad = create;
    bad.name = "bad\xff";
    const auto err = enc_err(openai, bad);
    CHECK(err.kind == ErrorKind::InvalidRequest && err.reason == "request.containers.name_invalid");
  }
  {
    auto bad = create;
    bad.network_policy = containers::NetworkPolicy{false, {"bad\xff.com"}, {}};
    const auto err = enc_err(openai, bad);
    CHECK(err.kind == ErrorKind::InvalidRequest && err.reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    bad.network_policy = containers::NetworkPolicy{false, {"a.com"}, {{"a.com", "X-Key", "val\xff"}}};
    const auto err = enc_err(openai, bad);
    CHECK(err.kind == ErrorKind::InvalidRequest && err.reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    bad.network_policy = containers::NetworkPolicy{
        false, {"a.com"}, {{"a.com", "Authorization", "v1"}, {"a.com", "authorization", "v2"}}};
    CHECK(enc_err(openai, bad).reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    const auto max_parts = openai.policy()->resources().request_parts;
    containers::NetworkPolicy np;
    np.allowed_domains = {"a.com"};
    for (std::size_t i = 0; i <= max_parts; ++i)
      np.domain_secrets.push_back({"a.com", "X-K-" + std::to_string(i), "v"});
    bad.network_policy = np;
    CHECK(enc_err(openai, bad).reason == "request.containers.network_policy_invalid");
  }
  {
    auto bad = create;
    bad.skills = {{"../bad", std::nullopt}};
    CHECK(enc_err(openai, bad).reason == "request.containers.skills_invalid");
  }
  {
    auto bad = create;
    bad.inline_skills[0].data.assign(openai.policy()->resources().request_bytes + 4, 'A');
    const auto err = enc_err(openai, bad);
    CHECK(err.kind == ErrorKind::ResourceLimit && err.reason == "request.containers.size_limit");
  }

  // Get, List (with name/order/after/limit), Delete are not charge_on_accept.
  const auto g_enc = enc_ok(openai, containers::Get{"cntr_1"});
  CHECK(g_enc.method == "GET" && g_enc.path == "/v1/containers/cntr_1" && !g_enc.charge_on_accept);
  CHECK(enc_err(openai, containers::Get{"../bad"}).reason == "request.containers.id_invalid");
  const auto l_enc = enc_ok(openai, containers::List{20, "cntr_0", "desc", "my box"});
  CHECK(l_enc.path == "/v1/containers?limit=20&after=cntr_0&order=desc&name=my%20box");
  CHECK(enc_err(openai, containers::List{0, {}, {}, {}}).reason == "request.containers.limit_invalid");
  CHECK(enc_err(openai, containers::List{{}, {}, "bad", {}}).reason == "request.containers.order_invalid");
  const auto d_enc = enc_ok(openai, containers::Delete{"cntr_1"});
  CHECK(d_enc.method == "DELETE" && !d_enc.charge_on_accept);

  // CreateFile JSON mode (file_id).
  containers::CreateFile by_id;
  by_id.container_id = "cntr_1";
  by_id.file_id = "file-abc";
  const auto bid_enc = enc_ok(openai, by_id);
  CHECK(bid_enc.content_type == "application/json" && !bid_enc.charge_on_accept);
  const auto bid_doc = parse(bid_enc.body);
  CHECK(bid_doc.root().get("file_id").as_string() == "file-abc");

  // CreateFile multipart mode (in-memory & FileSlice).
  containers::CreateFile up_mem;
  up_mem.container_id = "cntr_1";
  up_mem.source.bytes = bytes("hello");
  up_mem.filename = "hello.txt";
  up_mem.mime = "text/plain";
  const auto mem_enc = enc_ok(openai, up_mem);
  CHECK(mem_enc.content_type.starts_with("multipart/form-data; boundary=sp-boundary-"));
  CHECK(mem_enc.body.find("name=\"file\"; filename=\"hello.txt\"") != std::string::npos);

  containers::CreateFile up_slice;
  up_slice.container_id = "cntr_1";
  up_slice.source.file = {"/tmp/data.bin", 0, 64, std::string(64, 'b')};
  up_slice.filename = "data.bin";
  up_slice.mime = "application/octet-stream";
  const auto sl_enc = enc_ok(openai, up_slice);
  CHECK(sl_enc.file && sl_enc.file->size == 64u && sl_enc.body_suffix.ends_with("--\r\n"));

  // Mutual exclusion & filename validation.
  containers::CreateFile both = by_id;
  both.source.bytes = bytes("hello");
  CHECK(enc_err(openai, both).reason == "request.containers.source_invalid");
  containers::CreateFile bad_fn = up_mem;
  bad_fn.filename = "sub/hello.txt";
  CHECK(enc_err(openai, bad_fn).reason == "request.containers.filename_invalid");
  for (const char* bad_name : {".", "..", "bad\xff.txt"}) {
    bad_fn.filename = bad_name;
    CHECK(enc_err(openai, bad_fn).reason == "request.containers.filename_invalid");
  }
  containers::CreateFile id_with_fn = by_id;
  id_with_fn.filename = "x.txt";
  CHECK(enc_err(openai, id_with_fn).reason == "request.containers.filename_invalid");

  CHECK(enc_ok(openai, containers::GetFile{"cntr_1", "cfile_1"}).path == "/v1/containers/cntr_1/files/cfile_1");
  CHECK(enc_ok(openai, containers::ListFiles{"cntr_1", 5, "cf_0", "asc"}).path ==
        "/v1/containers/cntr_1/files?limit=5&after=cf_0&order=asc");
  CHECK(enc_ok(openai, containers::DeleteFile{"cntr_1", "cfile_1"}).method == "DELETE");
  const auto dl = enc_ok(openai, containers::DownloadFileContent{"cntr_1", "cfile_1", {}, 2048});
  CHECK(dl.path == "/v1/containers/cntr_1/files/cfile_1/content" && dl.accept == "*/*" && dl.sink_limit == 2048u);
  CHECK(enc_err(openai, containers::DownloadFileContent{"cntr_1", "cfile_1", {}, 0}).reason ==
        "request.containers.download_limit_invalid");
}
void test_codec_billing_and_runtime() {
  const auto openai = at(openai_origin);
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Container, {});
    CHECK(codec.buffered(R"({"id":"cntr_1","object":"container","name":"sandbox","status":"running","created_at":100,"last_active_at":105,"memory_limit":"4g","expires_after":{"anchor":"last_active_at","minutes":20},"network_policy":{"type":"disabled"}})", {}));
    const auto c = std::get<containers::Container>(containers::typed_container(*acc.outcome()));
    CHECK(c.id == "cntr_1" && c.status == containers::Status::Running && c.memory_limit == "4g" &&
          c.expires_after && c.expires_after->minutes == 20u && c.network_policy != nullptr);
  }
  // Delete accepts HTTP 204 empty body AND JSON deleted:true, rejects deleted:false and empty 200.
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Deleted, "cntr_1");
    endpoints::Close close;
    close.status = 204;
    CHECK(codec.buffered("", close));
    CHECK(std::get<containers::Deleted>(containers::typed_deleted(*acc.outcome())).id == "cntr_1");
  }
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Deleted, "cntr_1");
    endpoints::Close close;
    close.status = 200;
    CHECK(!codec.buffered("", close));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "containers.delete.unconfirmed");
  }
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Deleted, "cntr_1");
    CHECK(!codec.buffered(R"({"id":"cntr_1","deleted":false})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "containers.delete.unconfirmed");
  }
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Files, "cntr_1");
    CHECK(!codec.buffered(R"({"data":[],"has_more":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "containers.page.cursor_missing");
  }
  // expires_after.minutes > UINT32_MAX rejected.
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Container, {});
    CHECK(!codec.buffered(R"({"id":"cntr_1","expires_after":{"anchor":"last_active_at","minutes":4294967296}})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "containers.container.invalid");
  }
  // Mismatched id on Delete / DeleteFile fails unconfirmed.
  {
    Accumulator acc;
    containers::Codec codec(openai, acc, containers::Codec::Kind::Deleted, "cntr_1");
    CHECK(!codec.buffered(R"({"id":"cntr_other","deleted":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "containers.delete.unconfirmed");
  }
  // Raised SemanticLimits (>1 MiB container + network_policy) preserves raw & network_policy.
  {
    SemanticLimits lim;
    lim.max_content_bytes = 2 * 1024 * 1024;
    const std::string big_name(1100000, 'n');
    const std::string body = R"({"id":"cntr_big","name":")" + big_name +
                             R"(","status":"running","network_policy":{"type":"disabled"}})";
    Accumulator acc(lim);
    containers::Codec codec(openai, acc, containers::Codec::Kind::Container, {}, lim);
    CHECK(codec.buffered(body, {}));
    const auto c = std::get<containers::Container>(containers::typed_container(*acc.outcome()));
    CHECK(c.id == "cntr_big" && c.raw != nullptr && c.network_policy != nullptr);
  }

  // Billing: create is Unpriced; all others are None.
  CHECK(openai.policy()->endpoint_billing("containers", openai_origin, "create") == descriptor::EndpointBilling::Unpriced);
  for (std::string_view op : {"get", "list", "delete", "file_create", "file_get", "file_list", "file_delete", "file_content"}) {
    CHECK(openai.policy()->endpoint_billing("containers", openai_origin, op) == descriptor::EndpointBilling::None);
  }

  // Scripted runtime::Client + worst_case_cost check.
  auto executor = std::make_shared<QueueExecutor>();
  auto wire = std::make_shared<ScriptTransport>();
  runtime::Options options;
  options.api_key = "synthetic-key";
  auto client = runtime::detail::ClientAccess::make(openai, options, executor, wire);
  const auto run_for = [&] {
    runtime::RunOptions run;
    run.deadline = executor->now() + 10s;
    return run;
  };
  const auto complete = [&](auto prepared) {
    auto call = client.start(std::move(prepared));
    executor->drain();
    return call.join();
  };

  auto prep_create = client.prepare(containers::Create{"sandbox"}, run_for());
  const auto& create_facts = prep_create.prepared().endpoint_facts();
  const auto worst = runtime::worst_case_cost(prep_create.prepared());
  const auto ep_bound = runtime::endpoint_worst_case_cost(prep_create.prepared());
  CHECK(create_facts.billing == descriptor::EndpointBilling::Unpriced &&
        !worst.total && worst.unbounded.size() == 1 &&
        worst.unbounded[0].by == pricing::UnboundedBy::Unmodeled &&
        worst.unbounded[0].subject == "containers/create" &&
        !ep_bound.total && ep_bound.unbounded.size() == 1);

  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"id":"cntr_live","object":"container","name":"sandbox","status":"running","created_at":1,"last_active_at":1})");
  };
  const auto made = complete(std::move(prep_create));
  CHECK(std::get<containers::Container>(made).id == "cntr_live");

  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"id":"cfile_1","container_id":"cntr_live","path":"/mnt/data/a.txt","source":"user","bytes":5,"created_at":2})");
  };
  containers::CreateFile cf;
  cf.container_id = "cntr_live";
  cf.file_id = "file-1";
  const auto file_res = complete(client.prepare(cf, run_for()));
  CHECK(std::get<containers::ContainerFile>(file_res).id == "cfile_1");

  wire->script = [](Exchange& e) { e.reply(200, "application/octet-stream", "BYTES"); };
  const auto dl = complete(client.prepare(containers::DownloadFileContent{"cntr_live", "cfile_1", {}, 1024}, run_for()));
  CHECK(std::holds_alternative<jobs::Content>(dl) && std::get<jobs::Content>(dl).bytes == 5u &&
        std::get<jobs::Content>(dl).content_type == "application/octet-stream");

  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"cntr_live","deleted":true})"); };
  const auto del = complete(client.prepare(containers::Delete{"cntr_live"}, run_for()));
  CHECK(std::get<containers::Deleted>(del).id == "cntr_live");
}
}  // namespace

int main() {
  try {
    test_encode_and_validation();
    test_codec_billing_and_runtime();
    std::cout << "Containers endpoint contracts passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
