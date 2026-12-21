#include "codecs/skills.h"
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
      R"({"descriptor_version":1,"revision":1,"id":"skills-fixture","family":)" + json::quote(family) +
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
skills::Encoded enc_ok(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = skills::encode(d, r);
  CHECK(std::holds_alternative<skills::Encoded>(res));
  return std::get<skills::Encoded>(std::move(res));
}
template <class Req>
Error enc_err(const descriptor::ValidatedDescriptor& d, const Req& r) {
  auto res = skills::encode(d, r);
  CHECK(std::holds_alternative<Error>(res));
  return std::get<Error>(std::move(res));
}
void test_encode_and_validation() {
  const auto openai = at(openai_origin);
  const auto google = at(google_origin);

  // Single zip upload (in-memory) uses field "files".
  skills::Create zip_req{{{"skill.zip", "application/zip", bytes("PK\x03\x04"), {}}}};
  const auto zip_enc = enc_ok(openai, zip_req);
  CHECK(zip_enc.method == "POST" && zip_enc.path == "/v1/skills" && !zip_enc.charge_on_accept);
  CHECK(zip_enc.content_type.starts_with("multipart/form-data; boundary=sp-boundary-"));
  CHECK(zip_enc.body.find("name=\"files\"; filename=\"skill.zip\"") != std::string::npos);
  CHECK(zip_enc.body.find("Content-Type: application/zip") != std::string::npos);

  // Single zip upload (FileSlice) attaches file slice and suffix.
  skills::UploadFile sliced;
  sliced.filename = "bundle.zip";
  sliced.mime = "application/zip";
  sliced.file = {"/tmp/bundle.zip", 0, 128, std::string(64, 'a')};
  const auto slice_enc = enc_ok(openai, skills::Create{{sliced}});
  CHECK(slice_enc.file && slice_enc.file->path == "/tmp/bundle.zip" && slice_enc.file->size == 128u);
  CHECK(slice_enc.body_suffix.starts_with("\r\n--sp-boundary-") && slice_enc.body_suffix.ends_with("--\r\n"));

  // Multi-file directory upload uses field "files[]".
  skills::Create dir_req{{
      {"my_skill/SKILL.md", "text/markdown", bytes("---\nname: s\n---\n"), {}},
      {"my_skill/run.py", "text/plain", bytes("print(1)\n"), {}}}};
  const auto dir_enc = enc_ok(openai, dir_req);
  CHECK(dir_enc.body.find("name=\"files[]\"; filename=\"my_skill/SKILL.md\"") != std::string::npos);
  CHECK(dir_enc.body.find("name=\"files[]\"; filename=\"my_skill/run.py\"") != std::string::npos);

  // Non-OpenAI origin refused.
  CHECK(enc_err(google, zip_req).kind == ErrorKind::Unsupported);

  // Validation refusals.
  CHECK(enc_err(openai, skills::Create{{}}).reason == "request.skills.files_required");
  CHECK(enc_err(openai, skills::Create{{{"../escape.txt", "text/plain", bytes("x"), {}}}}).reason ==
        "request.skills.filename_invalid");
  CHECK(enc_err(openai, skills::Create{{{"bad\r\nname", "text/plain", bytes("x"), {}}}}).reason ==
        "request.skills.filename_invalid");
  CHECK(enc_err(openai, skills::Create{{{"a\"b", "text/plain", bytes("x"), {}}}}).reason ==
        "request.skills.filename_invalid");
  CHECK(enc_err(openai, skills::Create{{{"bad\xff.zip", "application/zip", bytes("x"), {}}}}).reason ==
        "request.skills.filename_invalid");
  CHECK(enc_err(openai, skills::List{{}, "cur\xff", {}}).reason == "request.skills.cursor_invalid");
  CHECK(enc_err(openai, skills::List{{}, "cur\n1", {}}).reason == "request.skills.cursor_invalid");
  CHECK(enc_err(openai, skills::Create{{{"a.txt", "text/plain\r\nX-Inject: 1", bytes("x"), {}}}}).reason ==
        "request.skills.mime_invalid");
  CHECK(enc_err(openai, skills::Create{{{"a.txt", "text/plain", bytes(""), {}}}}).reason ==
        "request.skills.source_invalid");
  // Multi-file upload rejects FileSlice.
  skills::UploadFile s2 = sliced;
  s2.filename = "dir/b.txt";
  CHECK(enc_err(openai, skills::Create{{sliced, s2}}).reason == "request.skills.source_invalid");

  // Update, Get, List, Delete, DownloadContent.
  const auto upd = enc_ok(openai, skills::Update{"sk_1", "2"});
  CHECK(upd.method == "POST" && upd.path == "/v1/skills/sk_1");
  const auto upd_doc = parse(upd.body);
  CHECK(upd_doc.root().get("default_version").as_string() == "2");
  CHECK(enc_err(openai, skills::Get{"../bad"}).reason == "request.skills.id_invalid");
  const auto lst = enc_ok(openai, skills::List{10, "sk_cur+1", "desc"});
  CHECK(lst.method == "GET" && lst.path == "/v1/skills?limit=10&after=sk_cur%2B1&order=desc");
  CHECK(enc_err(openai, skills::List{0, {}, {}}).reason == "request.skills.limit_invalid");
  CHECK(enc_err(openai, skills::List{{}, {}, "sideways"}).reason == "request.skills.order_invalid");
  const auto dl = enc_ok(openai, skills::DownloadContent{"sk_1", {}, 4096});
  CHECK(dl.method == "GET" && dl.path == "/v1/skills/sk_1/content" && dl.accept == "*/*" && dl.sink_limit == 4096u);
  CHECK(enc_err(openai, skills::DownloadContent{"sk_1", {}, 0}).reason == "request.skills.download_limit_invalid");

  // Version operations.
  skills::CreateVersion cv{"sk_1", {{"v2.zip", "application/zip", bytes("PK\x03\x04"), {}}}, true};
  const auto cv_enc = enc_ok(openai, cv);
  CHECK(cv_enc.path == "/v1/skills/sk_1/versions");
  const auto def_pos = cv_enc.body.find("name=\"default\"");
  const auto file_pos = cv_enc.body.find("name=\"files\"");
  CHECK(def_pos != std::string::npos && file_pos != std::string::npos && def_pos < file_pos);
  CHECK(cv_enc.body.find("\r\n\r\ntrue\r\n") != std::string::npos);

  CHECK(enc_ok(openai, skills::GetVersion{"sk_1", "2"}).path == "/v1/skills/sk_1/versions/2");
  CHECK(enc_err(openai, skills::GetVersion{"sk_1", ".."}).reason == "request.skills.version_invalid");
  CHECK(enc_ok(openai, skills::ListVersions{"sk_1", 5, "v1", "asc"}).path ==
        "/v1/skills/sk_1/versions?limit=5&after=v1&order=asc");
  CHECK(enc_ok(openai, skills::DeleteVersion{"sk_1", "2"}).path == "/v1/skills/sk_1/versions/2");
  const auto vdl = enc_ok(openai, skills::DownloadVersionContent{"sk_1", "2", "/tmp/v2.zip", 8192});
  CHECK(vdl.path == "/v1/skills/sk_1/versions/2/content" && vdl.sink == "/tmp/v2.zip" && vdl.sink_limit == 8192u);

  // Oversized in-memory upload hits ResourceLimit.
  const auto limit = openai.policy()->resources().request_bytes;
  auto huge = std::make_shared<std::string>(limit, 'z');
  CHECK(enc_err(openai, skills::Create{{{"big.zip", "application/zip", huge, {}}}}).kind == ErrorKind::ResourceLimit);
}
void test_codec_and_runtime() {
  const auto openai = at(openai_origin);
  {
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Skill, "sk_1");
    CHECK(codec.buffered(R"({"id":"sk_1","object":"skill","name":"math","description":"d","default_version":"1","latest_version":"2","created_at":1700000000})", {}));
    const auto out = skills::typed_skill(*acc.outcome());
    const auto& s = std::get<skills::Skill>(out);
    CHECK(s.id == "sk_1" && s.name == "math" && s.default_version == "1" && s.latest_version == "2" &&
          s.created_at == 1700000000u && s.raw != nullptr);
  }
  {
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Skill, "sk_1");
    CHECK(!codec.buffered("{bad", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "skills.response.json_invalid");
  }
  {
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Skills, {});
    CHECK(!codec.buffered(R"({"data":[],"has_more":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "skills.page.cursor_missing");
  }
  {
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Deleted, "sk_1");
    CHECK(!codec.buffered(R"({"id":"sk_1","deleted":false})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "skills.delete.unconfirmed");
  }
  // DeleteVersion preserves id & version from JSON subject even when response omits version.
  {
    const auto del_enc = enc_ok(openai, skills::DeleteVersion{"sk_1", "3"});
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Deleted, del_enc.model);
    CHECK(codec.buffered(R"({"deleted":true})", {}));
    const auto del = std::get<skills::Deleted>(skills::typed_deleted(*acc.outcome()));
    CHECK(del.id == "sk_1" && del.version == "3");
  }
  // Mismatched id/version on Delete / DeleteVersion fails unconfirmed.
  {
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Deleted, "sk_1");
    CHECK(!codec.buffered(R"({"id":"sk_other","deleted":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "skills.delete.unconfirmed");
  }
  {
    const auto del_enc = enc_ok(openai, skills::DeleteVersion{"sk_1", "3"});
    Accumulator acc;
    skills::Codec codec(openai, acc, skills::Codec::Kind::Deleted, del_enc.model);
    CHECK(!codec.buffered(R"({"id":"sk_1","version":"9","deleted":true})", {}));
    CHECK(std::get<Failure>(*acc.outcome()).error.reason == "skills.delete.unconfirmed");
  }
  // Raised SemanticLimits (>1 MiB description) preserves raw on Skill and Skills page.
  {
    SemanticLimits lim;
    lim.max_content_bytes = 2 * 1024 * 1024;
    const std::string big_desc(1100000, 'd');
    const std::string skill_json = R"({"id":"sk_big","name":"big","description":")" + big_desc + R"("})";
    {
      Accumulator acc(lim);
      skills::Codec codec(openai, acc, skills::Codec::Kind::Skill, "sk_big", lim);
      CHECK(codec.buffered(skill_json, {}));
      const auto s = std::get<skills::Skill>(skills::typed_skill(*acc.outcome()));
      CHECK(s.id == "sk_big" && s.description.size() == big_desc.size() && s.raw != nullptr);
    }
    {
      Accumulator acc(lim);
      skills::Codec codec(openai, acc, skills::Codec::Kind::Skills, {}, lim);
      CHECK(codec.buffered(R"({"data":[)" + skill_json + R"(],"has_more":false})", {}));
      const auto p = std::get<skills::Page>(skills::typed_page(*acc.outcome()));
      CHECK(p.skills.size() == 1 && p.skills[0].raw != nullptr);
    }
  }

  // Billing is None for all 11 operations.
  for (std::string_view op : {"create", "get", "list", "update", "delete", "content",
                              "version_create", "version_get", "version_list", "version_delete", "version_content"}) {
    CHECK(openai.policy()->endpoint_billing("skills", openai_origin, op) == descriptor::EndpointBilling::None);
  }

  // End-to-end scripted runtime::Client tests.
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

  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"id":"sk_live","object":"skill","name":"calc","description":"desc","default_version":"1","latest_version":"1","created_at":10})");
  };
  const auto created = complete(client.prepare(
      skills::Create{{{"calc.zip", "application/zip", bytes("PK\x03\x04"), {}}}}, run_for()));
  CHECK(std::get<skills::Skill>(created).id == "sk_live");
  CHECK(wire->exchanges.back()->request.url == "https://api.openai.com/v1/skills");

  wire->script = [](Exchange& e) {
    e.reply(200, "application/json",
            R"({"data":[{"id":"sv_1","skill_id":"sk_live","version":"1","name":"calc","description":"v1","created_at":11}],"has_more":true,"last_id":"sv_1"})");
  };
  const auto vpage = complete(client.prepare(skills::ListVersions{"sk_live", 10, {}, {}}, run_for()));
  CHECK(std::get<skills::Page>(vpage).versions.size() == 1 && std::get<skills::Page>(vpage).next == "sv_1");

  wire->script = [](Exchange& e) { e.reply(200, "application/zip", "ZIPDATA"); };
  const auto dl = complete(client.prepare(skills::DownloadContent{"sk_live", {}, 1024}, run_for()));
  CHECK(std::holds_alternative<jobs::Content>(dl) && std::get<jobs::Content>(dl).bytes == 7u &&
        std::get<jobs::Content>(dl).content_type == "application/zip");

  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"sk_live","deleted":true})"); };
  const auto del = complete(client.prepare(skills::Delete{"sk_live"}, run_for()));
  CHECK(std::get<skills::Deleted>(del).id == "sk_live");
}
}  // namespace

int main() {
  try {
    test_encode_and_validation();
    test_codec_and_runtime();
    std::cout << "Skills endpoint contracts passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
