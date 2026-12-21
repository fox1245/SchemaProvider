// Provider jobs (D6): an OpenRouter video submit, a poll of its handle and a download of its output, the request
// each takes and the typed state or content of a response, and the runtime's file sink for a download.
#include "codecs/interaction_jobs.h"
#include "codecs/response_jobs.h"
#include "codecs/jobs.h"
#include "codecs/reason.h"
#include "descriptor/presets.h"
#include "codecs/videos.h"
#include "crypto/crypto.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include "runtime/testing.h"
#include "support/endpoint_fakes.h"
#include "sp/config_defaults.h"
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <variant>

namespace {
using namespace sp;
using namespace sp::test;
using namespace std::chrono_literals;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); } while (false)
constexpr std::string_view local = "http://127.0.0.1:18080";
// The builtin policy, with the video endpoint fact at `origin` too.
descriptor::PolicySnapshot policy_at(std::string_view origin) {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  CHECK(std::holds_alternative<json::Document>(parsed));
  std::string text = "{";
  for (auto member : std::get<json::Document>(parsed).root().members()) {
    if (text.size() > 1) text += ',';
    if (member.key != "endpoints") { text += json::quote(member.key) + ":" + member.value.dump(); continue; }
    text += "\"endpoints\":[";
    for (auto fact : member.value.elements()) text += fact.dump() + ",";
    text += R"({"endpoint":"videos","shape":"openrouter","origins":[)" + json::quote(origin) +
            R"(],"paths":{"submit":"/api/v1/videos","poll":"/api/v1/videos/{id}","download":"/api/v1/videos/{id}/content"},"charge_on_accept":true}])";
  }
  auto policy = descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
  return std::get<descriptor::PolicySnapshot>(std::move(policy));
}
descriptor::ValidatedDescriptor at(std::string_view origin) {
  const std::string path = origin == "https://openrouter.ai" ? "/api/v1/chat/completions" : "/v1/chat/completions";
  auto loaded = descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"jobs-fixture","family":"openai.chat","connection":{"base_url":)" +
                                 json::quote(origin) + R"(,"paths":{"buffered":)" + json::quote(path) + R"(,"streaming":)" + json::quote(path) + "}}}",
                                 policy_at(local));
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
std::shared_ptr<const json::Document> document(std::string_view text) {
  auto parsed = json::parse(text);
  CHECK(std::holds_alternative<json::Document>(parsed));
  return std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
}
template <class Request, class Encode> endpoints::Encoded encoded(Encode encode, const descriptor::ValidatedDescriptor& d, const Request& r) {
  auto result = encode(d, r);
  if (const auto* error = std::get_if<Error>(&result)) throw std::runtime_error("encode refused: " + error->safe_message);
  return std::get<endpoints::Encoded>(std::move(result));
}
template <class Request, class Encode> ErrorKind refused(Encode encode, const descriptor::ValidatedDescriptor& d, const Request& r) {
  auto result = encode(d, r);
  CHECK(std::holds_alternative<Error>(result));
  return std::get<Error>(result).kind;
}
std::string hex(const crypto::Sha256Digest& digest) {
  std::string out;
  for (const auto byte : digest) { out += "0123456789abcdef"[byte >> 4]; out += "0123456789abcdef"[byte & 15]; }
  return out;
}
const char png[] = "iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAEklEQVR4nGO4ckUEK2IYlRIBAPzqLqpk9vWsAAAAAElFTkSuQmCC";

using VideoEncode = std::variant<videos::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const videos::Request&);
constexpr VideoEncode video_encode = videos::encode;
jobs::Outcome state_of(const descriptor::ValidatedDescriptor& d, std::string_view body);

void video_submit() {
  const auto router = at("https://openrouter.ai");
  videos::Request request{"x-ai/grok-imagine-video-1.5-lite", "A red fox runs through snow."};
  request.duration = 1; request.resolution = "480p"; request.aspect_ratio = "16:9"; request.audio = false;
  request.references = {Media::image("image/png", std::make_shared<const std::string>(png))};
  request.extensions = document(R"({"seed":7,"provider":{"order":["xai"]}})");
  const auto wire = encoded(video_encode, router, request);
  CHECK(wire.path == "/api/v1/videos" && wire.method == "POST" && wire.charge_on_accept && wire.sink.empty());
  {
    const auto body = document(wire.body);
    const auto root = body->root();
    CHECK(root.get("model").as_string() == "x-ai/grok-imagine-video-1.5-lite" && root.get("duration").as_uint() == 1 &&
          root.get("resolution").as_string() == "480p" && root.get("aspect_ratio").as_string() == "16:9" && !root.get("generate_audio").as_bool() &&
          root.get("input_references").at(0).get("image_url").get("url").as_string().starts_with("data:image/png;base64,") &&
          root.get("seed").as_uint() == 7 && root.get("provider").get("order").at(0).as_string() == "xai" && !root.get("size").valid());
  }
  // A data URL cannot carry the whitespace a MIME type may have around its parameters.
  for (const char* mime : {"image/png; q=1", "image/png ;q=1", "image/png;\tq=1", "image/png \t;\t q=1"}) {
    auto parameterized = request; parameterized.references = {Media::image(mime, std::make_shared<const std::string>(png))};
    const auto body = document(encoded(video_encode, router, parameterized).body);
    CHECK(body->root().get("input_references").at(0).get("image_url").get("url").as_string() == std::string("data:image/png;q=1;base64,") + png);
  }
  auto marked = request; marked.references = {Media::image("image/png;q=#", std::make_shared<const std::string>(png))};
  CHECK(refused(video_encode, router, marked) == ErrorKind::InvalidRequest);
  auto none = request; none.prompt.clear();
  CHECK(refused(video_encode, router, none) == ErrorKind::InvalidRequest);
  auto spaced = request; spaced.resolution = "480 p";
  CHECK(refused(video_encode, router, spaced) == ErrorKind::InvalidRequest);
  auto zero = request; zero.duration = 0;
  CHECK(refused(video_encode, router, zero) == ErrorKind::InvalidRequest);
  auto uploaded = request; uploaded.references = {Media::file(MediaKind::Image, "file-1", "image/png")};
  CHECK(refused(video_encode, router, uploaded) == ErrorKind::Unsupported);
  auto owned = request; owned.extensions = document(R"({"duration":5})");
  CHECK(refused(video_encode, router, owned) == ErrorKind::InvalidRequest);
  CHECK(refused(video_encode, at("https://generativelanguage.googleapis.com"), request) == ErrorKind::Unsupported);
}

std::string multipart_field(std::string_view body, std::string_view name) {
  const std::string needle = "name=\"" + std::string(name) + "\"\r\n\r\n";
  const auto at = body.find(needle);
  if (at == std::string_view::npos) return {};
  const auto start = at + needle.size();
  const auto end = body.find("\r\n--", start);
  return std::string(body.substr(start, end == std::string_view::npos ? body.size() - start : end - start));
}
descriptor::PolicySnapshot policy_openai_at(std::string_view origin) {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  CHECK(std::holds_alternative<json::Document>(parsed));
  std::string text = "{";
  for (auto member : std::get<json::Document>(parsed).root().members()) {
    if (text.size() > 1) text += ',';
    if (member.key != "endpoints") { text += json::quote(member.key) + ":" + member.value.dump(); continue; }
    text += "\"endpoints\":[";
    for (auto fact : member.value.elements()) text += fact.dump() + ",";
    text += R"({"endpoint":"videos","shape":"openai","origins":[)" + json::quote(origin) +
            R"(],"paths":{"submit":"/v1/videos","poll":"/v1/videos/{id}","download":"/v1/videos/{id}/content","list":"/v1/videos","delete":"/v1/videos/{id}","remix":"/v1/videos/{id}/remix"},"billing":{"submit":"model","poll":"none","download":"none","list":"none","delete":"none","remix":"unpriced"},"charge_on_accept":true}])";
  }
  auto policy = descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
  return std::get<descriptor::PolicySnapshot>(std::move(policy));
}
void openai_videos() {
  const auto openai = at("https://api.openai.com");
  const auto router = at("https://openrouter.ai");
  videos::Request request{"sora-2", "A fox runs through snow."};
  request.duration = 4;
  request.size = "1280x720";
  request.references = {Media::image("image/png", std::make_shared<const std::string>(png))};
  const auto wire = encoded(video_encode, openai, request);
  CHECK(wire.path == "/v1/videos" && wire.method == "POST" && wire.charge_on_accept &&
        wire.content_type.starts_with("multipart/form-data; boundary=sp-boundary-"));
  CHECK(multipart_field(wire.body, "model") == "sora-2" &&
        multipart_field(wire.body, "prompt") == "A fox runs through snow." &&
        multipart_field(wire.body, "seconds") == "4" &&
        multipart_field(wire.body, "size") == "1280x720");
  CHECK(wire.body.find("name=\"input_reference\"; filename=\"reference.png\"\r\nContent-Type: image/png\r\n\r\n") != std::string::npos);

  // OpenRouter-only fields, >1 reference, and non-inline references are refused on OpenAI.
  { auto bad = request; bad.aspect_ratio = "16:9"; CHECK(refused(video_encode, openai, bad) == ErrorKind::Unsupported); }
  { auto bad = request; bad.resolution = "720p"; CHECK(refused(video_encode, openai, bad) == ErrorKind::Unsupported); }
  { auto bad = request; bad.audio = true; CHECK(refused(video_encode, openai, bad) == ErrorKind::Unsupported); }
  {
    auto bad = request;
    bad.references.push_back(Media::image("image/png", std::make_shared<const std::string>(png)));
    CHECK(refused(video_encode, openai, bad) == ErrorKind::InvalidRequest);
  }
  {
    auto bad = request;
    bad.references = {Media::url(MediaKind::Image, "https://example.com/a.png", "image/png")};
    CHECK(refused(video_encode, openai, bad) == ErrorKind::Unsupported);
  }
  {
    auto bad = request;
    bad.prompt = std::string("\xff\xfe");
    CHECK(refused(video_encode, openai, bad) == ErrorKind::InvalidRequest);
  }
  {
    auto bad = request;
    bad.model = "sora-2\r\ninjected";
    CHECK(refused(video_encode, openai, bad) == ErrorKind::InvalidRequest);
  }
  {
    auto bad = request;
    bad.references.clear();
    bad.prompt.assign(openai.policy()->resources().request_bytes + 16, 'x');
    CHECK(refused(video_encode, openai, bad) == ErrorKind::ResourceLimit);
  }

  // State decoding: outputs=1 on Completed without urls, plus OpenAI metadata fields.
  const auto oai_done = state_of(openai, R"({"id":"video_1","object":"video","model":"sora-2","status":"completed","progress":100,"seconds":"4","size":"1280x720","created_at":1750000000,"completed_at":1750000060,"expires_at":1750003600,"remixed_from_video_id":"video_0"})");
  const auto& s = std::get<jobs::State>(oai_done);
  CHECK(s.status == jobs::Status::Completed && s.outputs == 1 && s.progress == 100u && s.seconds == "4" &&
        s.size == "1280x720" && s.created_at == 1750000000u && s.completed_at == 1750000060u &&
        s.expires_at == 1750003600u && s.remixed_from_video_id == "video_0");
  const auto oai_queued = state_of(openai, R"({"id":"video_2","status":"queued","progress":0})");
  CHECK(std::get<jobs::State>(oai_queued).status == jobs::Status::Pending &&
        std::get<jobs::State>(oai_queued).outputs == 0 &&
        std::get<jobs::State>(oai_queued).progress == 0u);
  const auto bad_prog = state_of(openai, R"({"id":"video_3","status":"in_progress","progress":101})");
  CHECK(std::holds_alternative<Failure>(bad_prog) &&
        std::get<Failure>(bad_prog).error.reason == "jobs.state.progress_invalid");

  // OpenAI Download omits ?index= and supports ?variant=video|thumbnail|spritesheet.
  using DownloadEncode = std::variant<jobs::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const jobs::Download&);
  const jobs::Handle handle{"videos", "https://api.openai.com", "video_1", "sora-2"};
  CHECK(encoded(static_cast<DownloadEncode>(jobs::encode), openai, jobs::Download{handle}).path == "/v1/videos/video_1/content");
  for (const char* v : {"video", "thumbnail", "spritesheet"}) {
    jobs::Download dl{handle}; dl.variant = v;
    CHECK(encoded(static_cast<DownloadEncode>(jobs::encode), openai, dl).path == std::string("/v1/videos/video_1/content?variant=") + v);
  }
  CHECK(refused(static_cast<DownloadEncode>(jobs::encode), openai, jobs::Download{handle, 1}) == ErrorKind::InvalidRequest);
  { jobs::Download dl{handle}; dl.variant = "gif"; CHECK(refused(static_cast<DownloadEncode>(jobs::encode), openai, dl) == ErrorKind::InvalidRequest); }
  {
    const jobs::Handle or_handle{"videos", "https://openrouter.ai", "job-1", "m"};
    jobs::Download dl{or_handle}; dl.variant = "thumbnail";
    CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, dl) == ErrorKind::Unsupported);
  }

  // List, Delete, Remix encoding and decoding.
  using ListEncode = std::variant<videos::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const videos::List&);
  using DeleteEncode = std::variant<videos::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const videos::Delete&);
  using RemixEncode = std::variant<videos::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const videos::Remix&);
  videos::List list{10, "video 0", "desc"};
  const auto list_wire = encoded(static_cast<ListEncode>(videos::encode), openai, list);
  CHECK(list_wire.method == "GET" && list_wire.path == "/v1/videos?limit=10&after=video%200&order=desc" && !list_wire.charge_on_accept);
  CHECK(refused(static_cast<ListEncode>(videos::encode), openai, videos::List{0}) == ErrorKind::InvalidRequest);
  CHECK(refused(static_cast<ListEncode>(videos::encode), openai, videos::List{{}, {}, "sideways"}) == ErrorKind::InvalidRequest);
  const auto del_wire = encoded(static_cast<DeleteEncode>(videos::encode), openai, videos::Delete{"video_1"});
  CHECK(del_wire.method == "DELETE" && del_wire.path == "/v1/videos/video_1" && !del_wire.charge_on_accept);
  CHECK(refused(static_cast<DeleteEncode>(videos::encode), openai, videos::Delete{"../bad"}) == ErrorKind::InvalidRequest);
  const auto remix_wire = encoded(static_cast<RemixEncode>(videos::encode), openai, videos::Remix{"video_1", "Add snow."});
  CHECK(remix_wire.method == "POST" && remix_wire.path == "/v1/videos/video_1/remix" && remix_wire.charge_on_accept &&
        document(remix_wire.body)->root().get("prompt").as_string() == "Add snow.");
  CHECK(refused(static_cast<RemixEncode>(videos::encode), openai, videos::Remix{"video_1", ""}) == ErrorKind::InvalidRequest);

  // Page and Delete codec checks (including empty-200 failure and id mismatch).
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Page, {});
    codec.buffered(R"({"data":[{"id":"video_1","model":"sora-2","status":"completed","progress":100}],"first_id":"video_1","last_id":"video_1","has_more":true})", {});
    const auto page = std::get<videos::Page>(videos::typed_page(*acc.outcome()));
    CHECK(page.items.size() == 1 && page.items[0].handle.id == "video_1" && page.items[0].outputs == 1 &&
          page.has_more && page.first_id == "video_1" && page.last_id == "video_1");
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered("", {true, ErrorKind::Truncated, {}, {}, {}, 204});
    const auto del = std::get<videos::Deleted>(videos::typed_deleted(*acc.outcome()));
    CHECK(del.deleted && del.id == "video_1");
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered("", {true, ErrorKind::Truncated, {}, {}, {}, 200});
    const auto failed = videos::typed_deleted(*acc.outcome());
    CHECK(std::holds_alternative<Failure>(failed) && std::get<Failure>(failed).error.reason == "videos.delete.unconfirmed");
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered(R"({"id":"video_other","object":"video.deleted","deleted":true})", {true, ErrorKind::Truncated, {}, {}, {}, 200});
    const auto failed = videos::typed_deleted(*acc.outcome());
    CHECK(std::holds_alternative<Failure>(failed) && std::get<Failure>(failed).error.reason == "videos.delete.unconfirmed");
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered(R"({"deleted":true})", {true, ErrorKind::Truncated, {}, {}, {}, 200});
    const auto del = std::get<videos::Deleted>(videos::typed_deleted(*acc.outcome()));
    CHECK(del.deleted && del.id == "video_1");
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered(R"({"deleted":true})", {true, ErrorKind::Truncated, {}, {}, {}, 202});
    CHECK(std::holds_alternative<Failure>(videos::typed_deleted(*acc.outcome())));
  }
  {
    Accumulator acc;
    videos::Codec codec(openai, acc, videos::Codec::Kind::Deleted, "video_1");
    codec.buffered("unexpected", {true, ErrorKind::Truncated, {}, {}, {}, 204});
    CHECK(std::holds_alternative<Failure>(videos::typed_deleted(*acc.outcome())));
  }

  // Runtime ScriptTransport round-trip for OpenAI Videos submit/list/remix/download/delete.
  auto loaded = descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"oai-videos-rt","family":"openai.chat","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1/chat/completions","streaming":"/v1/chat/completions"}}})",
                                 policy_openai_at(local));
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  auto executor = std::make_shared<QueueExecutor>();
  auto transport = std::make_shared<ScriptTransport>();
  runtime::Options opts;
  opts.api_key = "synthetic-key";
  auto client = runtime::detail::ClientAccess::make(std::get<descriptor::ValidatedDescriptor>(std::move(loaded)), opts, executor, transport);
  auto run = [&] { runtime::RunOptions r; r.deadline = executor->now() + 10s; return r; };
  auto exec = [&](auto p) { auto c = client.start(std::move(p)); executor->drain(); return c.join(); };

  transport->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"video_rt","model":"sora-2","status":"completed","progress":100,"seconds":"4"})"); };
  const auto submitted = std::get<jobs::State>(exec(client.prepare(videos::Request{"sora-2", "A fox."}, run())));
  CHECK(submitted.handle.id == "video_rt" && submitted.outputs == 1 && submitted.progress == 100u);
  transport->script = [](Exchange& e) { e.reply(200, "application/json", R"({"data":[{"id":"video_rt","model":"sora-2","status":"completed"}],"first_id":"video_rt","last_id":"video_rt","has_more":false})"); };
  const auto listed = std::get<videos::Page>(exec(client.prepare(videos::List{5}, run())));
  CHECK(listed.items.size() == 1 && listed.items[0].handle.id == "video_rt");
  transport->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"video_rmx","model":"sora-2","status":"queued","remixed_from_video_id":"video_rt"})"); };
  const auto remixed = std::get<jobs::State>(exec(client.prepare(videos::Remix{"video_rt", "Night scene."}, run())));
  CHECK(remixed.handle.id == "video_rmx" && remixed.handle.model == "sora-2" && remixed.remixed_from_video_id == "video_rt" &&
        remixed.model.relation == ServedRelation::NotReported);
  transport->script = [](Exchange& e) { e.reply(200, "image/webp", "RIFFWEBP"); };
  jobs::Download thumb{submitted.handle}; thumb.variant = "thumbnail";
  const auto dl = std::get<jobs::Content>(exec(client.prepare(thumb, run())));
  CHECK(transport->exchanges.back()->request.url == "http://127.0.0.1:18080/v1/videos/video_rt/content?variant=thumbnail" &&
        dl.content_type == "image/webp");
  transport->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"video_rt","object":"video.deleted","deleted":true})"); };
  const auto deleted = std::get<videos::Deleted>(exec(client.prepare(videos::Delete{"video_rt"}, run())));
  CHECK(deleted.deleted && deleted.id == "video_rt");
}

void job_requests() {
  const auto router = at("https://openrouter.ai");
  const jobs::Handle handle{"videos", "https://openrouter.ai", "job-7f3a", "x-ai/grok-imagine-video-1.5-lite"};
  const auto poll = encoded(static_cast<std::variant<jobs::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const jobs::Poll&)>(jobs::encode),
                            router, jobs::Poll{handle});
  CHECK(poll.path == "/api/v1/videos/job-7f3a" && poll.method == "GET" && poll.body.empty() && poll.content_type.empty() && !poll.charge_on_accept);
  using DownloadEncode = std::variant<jobs::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const jobs::Download&);
  jobs::Download download{handle, 2, "/tmp/out.mp4", 1u << 20};
  const auto fetch = encoded(static_cast<DownloadEncode>(jobs::encode), router, download);
  CHECK(fetch.path == "/api/v1/videos/job-7f3a/content?index=2" && fetch.method == "GET" && fetch.accept == "*/*" &&
        fetch.sink == "/tmp/out.mp4" && fetch.sink_limit == (1u << 20) && !fetch.charge_on_accept);
  // A handle reaches only the origin that started its job, by an id that is a path token.
  auto elsewhere = download; elsewhere.handle.origin = "https://api.openai.com";
  CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, elsewhere) == ErrorKind::InvalidRequest);
  auto traversal = download; traversal.handle.id = "../keys";
  CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, traversal) == ErrorKind::InvalidRequest);
  // `.` and `..` are made of token characters, but a request for them leaves the job's path.
  for (const char* id : {".", ".."}) {
    auto dotted = download; dotted.handle.id = id;
    CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, dotted) == ErrorKind::InvalidRequest);
    using PollEncode = std::variant<jobs::Encoded, Error> (*)(const descriptor::ValidatedDescriptor&, const jobs::Poll&);
    CHECK(refused(static_cast<PollEncode>(jobs::encode), router, jobs::Poll{dotted.handle}) == ErrorKind::InvalidRequest);
  }
  auto dotted_name = download; dotted_name.handle.id = "job..7";
  CHECK(encoded(static_cast<DownloadEncode>(jobs::encode), router, dotted_name).path == "/api/v1/videos/job..7/content?index=2");
  auto unknown = download; unknown.handle.endpoint = "images";
  CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, unknown) == ErrorKind::Unsupported);
  auto unbounded = download; unbounded.max_bytes = 0;
  CHECK(refused(static_cast<DownloadEncode>(jobs::encode), router, unbounded) == ErrorKind::InvalidRequest);
}

// A background interaction read as a job: its handle, its poll request, and its state.
void interaction_jobs() {
  const auto d = descriptor::presets::google_interactions();
  Completion pending;
  Message message;
  message.id = "v1_ChdkMzRiNmY";
  pending.messages.push_back(message);
  pending.stop = StopReason{StopKind::Pending, "in_progress"};
  pending.model = {"gemini-3.5-flash-lite", {}, ServedRelation::NotReported};
  const auto handle = jobs::from_interaction(d, pending);
  CHECK(handle && handle->endpoint == "interactions" && handle->origin == "https://generativelanguage.googleapis.com" &&
        handle->id == "v1_ChdkMzRiNmY" && handle->model == "gemini-3.5-flash-lite");
  CHECK(!jobs::from_interaction(descriptor::presets::google_generate(), pending));
  const auto poll = jobs::interaction_poll(*handle);
  CHECK(poll.lifecycle == interactions::Lifecycle::Get && poll.interaction_id == handle->id && poll.model == handle->model && poll.messages.empty());
  const auto state = [&](sp::Outcome outcome) { return jobs::interaction_state(d, outcome); };
  CHECK(std::get<jobs::State>(state(pending)).status == jobs::Status::Running && std::get<jobs::State>(state(pending)).handle.id == handle->id);
  auto queued = pending; queued.stop.raw = "queued";
  CHECK(std::get<jobs::State>(state(queued)).status == jobs::Status::Pending);
  auto done = pending; done.stop = StopReason{StopKind::EndTurn, "completed"};
  CHECK(std::get<jobs::State>(state(done)).status == jobs::Status::Completed);
  auto cancelled = pending; cancelled.stop = StopReason{StopKind::Unknown, "cancelled"};
  CHECK(std::get<jobs::State>(state(cancelled)).status == jobs::Status::Cancelled);
  // A delete is answered with the codec's `deleted` stop: the job is done.
  Completion deleted; deleted.stop = StopReason{StopKind::Unknown, "deleted"};
  CHECK(std::get<jobs::State>(state(deleted)).status == jobs::Status::Completed && std::get<jobs::State>(state(deleted)).raw_status == "deleted");
  // A status the SDK does not know is not a finished job; the status word is kept.
  auto unknown = pending; unknown.stop = StopReason{StopKind::Unknown, "paused_for_review"};
  CHECK(std::get<jobs::State>(state(unknown)).status == jobs::Status::Unknown && std::get<jobs::State>(state(unknown)).raw_status == "paused_for_review");
  // The failure the Interactions codec raises for a failed interaction: its text and its code, from the constant.
  const Error failed = reason::error(ErrorKind::RemoteFailure, reason::interactions::remote_failed);
  CHECK(failed.safe_message == "interaction failed" && failed.reason == "interactions.remote.failed");
  CHECK(std::get<jobs::State>(state(Failure{failed, {pending.messages}})).status == jobs::Status::Failed);
  Error lost{ErrorKind::Transport, "transport failure"};
  CHECK(std::holds_alternative<Failure>(state(Failure{lost, {}})));
}

void response_jobs() {
  const auto d = descriptor::presets::openai_responses();
  Completion pending;
  Message message;
  message.id = "resp_abc123";
  pending.messages.push_back(message);
  pending.stop = StopReason{StopKind::Pending, "in_progress"};
  pending.model = {"fixture-model", {}, ServedRelation::NotReported};
  const auto handle = jobs::from_response(d, pending);
  CHECK(handle && handle->endpoint == "responses" && handle->origin == "https://api.openai.com" &&
        handle->id == "resp_abc123" && handle->model == "fixture-model");
  CHECK(!jobs::from_response(descriptor::presets::openai_chat(), pending));
  const auto poll = jobs::response_poll(*handle);
  CHECK(poll.lifecycle == responses::Lifecycle::Get && poll.response_id == handle->id && poll.model == handle->model &&
        poll.messages.empty());
  const auto cancel = jobs::response_cancel(*handle);
  CHECK(cancel.lifecycle == responses::Lifecycle::Cancel && cancel.response_id == handle->id);
  const auto erase = jobs::response_delete(*handle);
  CHECK(erase.lifecycle == responses::Lifecycle::Delete && erase.response_id == handle->id);
  const auto state = [&](sp::Outcome outcome) { return jobs::response_state(d, outcome); };
  CHECK(std::get<jobs::State>(state(pending)).status == jobs::Status::Running && std::get<jobs::State>(state(pending)).handle.id == handle->id);
  auto queued = pending; queued.stop.raw = "queued";
  CHECK(std::get<jobs::State>(state(queued)).status == jobs::Status::Pending);
  auto done = pending; done.stop = StopReason{StopKind::EndTurn, "completed"};
  CHECK(std::get<jobs::State>(state(done)).status == jobs::Status::Completed);
  auto cancelled = pending; cancelled.stop = StopReason{StopKind::Unknown, "cancelled"};
  CHECK(std::get<jobs::State>(state(cancelled)).status == jobs::Status::Cancelled);
  Completion deleted; deleted.stop = StopReason{StopKind::Unknown, "deleted"};
  CHECK(std::get<jobs::State>(state(deleted)).status == jobs::Status::Completed && std::get<jobs::State>(state(deleted)).raw_status == "deleted");
  auto unknown = pending; unknown.stop = StopReason{StopKind::Unknown, "reasoning_deadline_exceeded"};
  CHECK(std::get<jobs::State>(state(unknown)).status == jobs::Status::Unknown &&
        std::get<jobs::State>(state(unknown)).raw_status == "reasoning_deadline_exceeded");
  const Error failed = reason::error(ErrorKind::RemoteFailure, reason::responses::remote_failure_status);
  CHECK(std::get<jobs::State>(state(Failure{failed, {pending.messages}})).status == jobs::Status::Failed);
  const Error cancelled_err = reason::error(ErrorKind::Cancelled, reason::responses::remote_failure);
  CHECK(std::get<jobs::State>(state(Failure{cancelled_err, {pending.messages}})).status == jobs::Status::Cancelled);
  Error lost{ErrorKind::Transport, "transport failure"};
  CHECK(std::holds_alternative<Failure>(state(Failure{lost, {}})));
}

jobs::Outcome state_of(const descriptor::ValidatedDescriptor& d, std::string_view body) {
  Accumulator accumulator;
  jobs::StateCodec codec(d, accumulator, "x-ai/grok-imagine-video-1.5-lite", "videos");
  codec.buffered(body, {});
  CHECK(accumulator.outcome());
  return jobs::typed(*accumulator.outcome());
}
void job_states() {
  const auto router = at("https://openrouter.ai");
  const auto pending = state_of(router, R"({"id":"job-7f3a","polling_url":"https://openrouter.ai/api/v1/videos/job-7f3a","status":"pending"})");
  const auto& started = std::get<jobs::State>(pending);
  CHECK(started.status == jobs::Status::Pending && started.handle.id == "job-7f3a" && started.handle.endpoint == "videos" &&
        started.handle.origin == "https://openrouter.ai" && started.handle.model == "x-ai/grok-imagine-video-1.5-lite" && started.outputs == 0);
  const auto done = state_of(router, R"({"id":"job-7f3a","generation_id":"gen-1","status":"completed","urls":["https://cdn.example/a"],"unsigned_urls":["https://openrouter.ai/api/v1/videos/job-7f3a/content?index=0"],"expires_at":1790000000,"usage":{"cost":0.02,"is_byok":false},"error":null})");
  const auto& finished = std::get<jobs::State>(done);
  CHECK(finished.status == jobs::Status::Completed && finished.outputs == 1 && finished.generation == "gen-1" && finished.expires_at == 1790000000u &&
        finished.usage.provider_cost.total && finished.usage.provider_cost.total->nano_usd == 20'000'000u && finished.raw_status == "completed");
  CHECK(std::get<jobs::State>(state_of(router, R"({"id":"j","status":"failed","error":"moderated"})")).status == jobs::Status::Failed);
  CHECK(std::get<jobs::State>(state_of(router, R"({"id":"j","status":"in_progress"})")).status == jobs::Status::Running);
  CHECK(std::get<jobs::State>(state_of(router, R"({"id":"j","status":"rendering"})")).status == jobs::Status::Unknown);
  // A poll names the job it asks about; the answer must name the same one. A submit asks about none.
  {
    const auto polled = [&](std::string_view body) {
      Accumulator accumulator;
      jobs::StateCodec codec(router, accumulator, "x-ai/grok-imagine-video-1.5-lite", "videos", {}, "job-7f3a");
      codec.buffered(body, {});
      CHECK(accumulator.outcome());
      return jobs::typed(*accumulator.outcome());
    };
    CHECK(std::get<jobs::State>(polled(R"({"id":"job-7f3a","status":"pending"})")).handle.id == "job-7f3a");
    const auto other = polled(R"({"id":"job-9999","status":"pending"})");
    CHECK(std::holds_alternative<Failure>(other) && std::get<Failure>(other).error.kind == ErrorKind::ProtocolCorrupt &&
          std::get<Failure>(other).error.reason == "jobs.state.id_mismatch");
  }
  for (const auto* body : {R"({"status":"pending"})", R"({"id":"j"})", R"({"id":"j","status":"completed","urls":"x"})", R"([1])"}) {
    const auto failed = state_of(router, body);
    CHECK(std::holds_alternative<Failure>(failed) && std::get<Failure>(failed).error.kind == ErrorKind::ProtocolCorrupt &&
          std::get<Failure>(failed).error.reason.starts_with("jobs."));
  }
}

jobs::DownloadOutcome content_of(std::string_view body, std::string type, std::optional<endpoints::Sink> sink = {}) {
  Accumulator accumulator;
  jobs::ContentCodec codec(accumulator);
  codec.buffered(body, {true, ErrorKind::Truncated, {{"content-type", std::move(type)}}, std::move(sink)});
  CHECK(accumulator.outcome());
  return jobs::typed_content(*accumulator.outcome());
}
void job_content() {
  const std::string mp4("\x00\x00\x00\x18" "ftypmp42synthetic", 21);
  const auto held = content_of(mp4, "video/mp4");
  const auto& memory = std::get<jobs::Content>(held);
  CHECK(memory.media && memory.media->kind == MediaKind::Video && memory.media->mime == "video/mp4" && memory.media->data &&
        *memory.media->data == base64_encode(mp4) && memory.bytes == mp4.size() && memory.sha256 == hex(crypto::sha256(mp4)) && memory.path.empty());
  const auto written = content_of({}, "video/mp4; codecs=avc1", endpoints::Sink{"/tmp/v.mp4", 4096, std::string(64, 'a')});
  const auto& file = std::get<jobs::Content>(written);
  CHECK(!file.media && file.path == "/tmp/v.mp4" && file.bytes == 4096 && file.sha256 == std::string(64, 'a') && file.content_type == "video/mp4");
  // A document where a download belongs is an error the status did not report.
  for (const auto& [body, type] : std::initializer_list<std::pair<std::string_view, std::string>>{{R"({"error":"x"})", "application/json"}, {"", "video/mp4"}}) {
    const auto failed = content_of(body, type);
    CHECK(std::holds_alternative<Failure>(failed) && std::get<Failure>(failed).error.kind == ErrorKind::ProtocolCorrupt);
  }
  CHECK(std::holds_alternative<Failure>(content_of({}, "video/mp4", endpoints::Sink{"/tmp/v.mp4", 0, {}})));
}

std::string read_file(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void runtime_job() {
  auto loaded = descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"jobs-runtime","family":"openai.chat","connection":{"base_url":"http://127.0.0.1:18080","paths":{"buffered":"/v1/chat/completions","streaming":"/v1/chat/completions"}}})",
                                 policy_at(local));
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  auto executor = std::make_shared<QueueExecutor>();
  auto wire = std::make_shared<ScriptTransport>();
  runtime::Options options;
  options.api_key = "synthetic-key";
  // Far below the video: a download bound for a file is held to its own limit.
  options.limits.max_response_bytes = 1u << 20;
  auto client = runtime::detail::ClientAccess::make(std::get<descriptor::ValidatedDescriptor>(std::move(loaded)), options, executor, wire);
  runtime::RunOptions run;
  // No duplicate billing risk accepted: only reads and calls that never reached the provider are retried.
  run.retry = runtime::RetryPolicy{true, false, 3, 0ms, 0ms};
  const auto run_for = [&] { auto value = run; value.deadline = executor->now() + 10s; return value; };
  const auto complete = [&](auto prepared) { auto call = client.start(std::move(prepared)); executor->drain(); return call.join(); };

  wire->script = [](Exchange& e) { e.reply(202, "application/json", R"({"id":"job-1","polling_url":"http://127.0.0.1:18080/api/v1/videos/job-1","status":"pending"})"); };
  const auto submitted = complete(client.prepare(videos::Request{"x-ai/grok-imagine-video-1.5-lite", "A fox."}, run_for()));
  const auto handle = std::get<jobs::State>(submitted).handle;
  const auto& submit = wire->exchanges.back()->request;
  CHECK(submit.method == "POST" && submit.url == "http://127.0.0.1:18080/api/v1/videos" && header(submit, "Content-Type") == "application/json" &&
        header(submit, "Authorization") == "Bearer synthetic-key" && document(submit.body)->root().get("prompt").as_string() == "A fox.");
  CHECK(handle.id == "job-1" && handle.origin == "http://127.0.0.1:18080" && handle.endpoint == "videos" && std::get<jobs::State>(submitted).status == jobs::Status::Pending);

  // Released, the same call runs as an untyped one, and the endpoint's typed() reads its Result.
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"job-1","status":"in_progress"})"); };
  auto released = client.prepare(jobs::Poll{handle}, run_for());
  auto untyped = std::move(released).release();
  CHECK(!released.valid() && untyped.valid() && !untyped.error() && untyped.endpoint() == "videos");
  CHECK(untyped.method() == "GET" && untyped.url() == "http://127.0.0.1:18080/api/v1/videos/job-1" && untyped.encoded_body().empty());
  auto operation = client.start(std::move(untyped));
  executor->drain();
  const auto raw = operation.join();
  CHECK(raw && std::holds_alternative<Completion>(*raw));
  const auto typed = jobs::typed(*raw);
  CHECK(std::holds_alternative<jobs::State>(typed) && std::get<jobs::State>(typed).status == jobs::Status::Running &&
        std::get<jobs::State>(typed).handle.id == "job-1" && std::get<jobs::State>(typed).handle.endpoint == "videos");

  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"job-1","status":"completed","unsigned_urls":["u"],"usage":{"cost":0.02}})"); };
  const auto polled = complete(client.prepare(jobs::Poll{handle}, run_for()));
  const auto& poll = wire->exchanges.back()->request;
  CHECK(poll.method == "GET" && poll.url == "http://127.0.0.1:18080/api/v1/videos/job-1" && header(poll, "Content-Type").empty() && poll.body.empty());
  CHECK(std::get<jobs::State>(polled).status == jobs::Status::Completed && std::get<jobs::State>(polled).outputs == 1);
  // An answer about another job is not the state of this one, and its id does not replace the handle's.
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"id":"job-2","status":"completed","unsigned_urls":["u"]})"); };
  const auto other = complete(client.prepare(jobs::Poll{handle}, run_for()));
  CHECK(std::holds_alternative<Failure>(other) && std::get<Failure>(other).error.kind == ErrorKind::ProtocolCorrupt &&
        std::get<Failure>(other).error.reason == "jobs.state.id_mismatch");

  const auto directory = std::filesystem::temp_directory_path() / ("sp-jobs-test-" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  const auto target = directory / "out.mp4";
  std::string video("\x00\x00\x00\x18" "ftypmp42", 12);
  while (video.size() < (3u << 20)) video += static_cast<char>('a' + video.size() % 23);
  wire->script = [&](Exchange& e) { e.reply(200, "video/mp4", video); };
  const auto fetched = complete(client.prepare(jobs::Download{handle, 0, target.string(), 8u << 20}, run_for()));
  const auto& download = wire->exchanges.back()->request;
  CHECK(download.url == "http://127.0.0.1:18080/api/v1/videos/job-1/content?index=0" && header(download, "Accept") == "*/*");
  const auto& content = std::get<jobs::Content>(fetched);
  CHECK(!content.media && content.path == target.string() && content.bytes == video.size() && content.sha256 == hex(crypto::sha256(video)) &&
        content.content_type == "video/mp4");
  CHECK(read_file(target) == video && !std::filesystem::exists(target.string() + ".part"));

  // Past the download's limit, or a document in its place: no file is left behind.
  std::filesystem::remove(target);
  const auto limited = complete(client.prepare(jobs::Download{handle, 0, target.string(), 1u << 20}, run_for()));
  CHECK(std::holds_alternative<Failure>(limited) && std::get<Failure>(limited).error.kind == ErrorKind::ResourceLimit && std::get<Failure>(limited).error.reason == "runtime.sink.limit");
  CHECK(!std::filesystem::exists(target) && !std::filesystem::exists(target.string() + ".part"));
  wire->script = [](Exchange& e) { e.reply(200, "application/json", R"({"error":"not ready"})"); };
  const auto mislabeled = complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()));
  CHECK(std::holds_alternative<Failure>(mislabeled) && !std::filesystem::exists(target) && !std::filesystem::exists(target.string() + ".part"));
  // A file already at the path survives a download that was refused, and is replaced by one that was accepted.
  { std::ofstream(target, std::ios::binary) << "previous video"; }
  const auto refused_again = complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()));
  CHECK(std::holds_alternative<Failure>(refused_again) && std::get<Failure>(refused_again).error.reason == "jobs.download.is_document" &&
        read_file(target) == "previous video" && !std::filesystem::exists(target.string() + ".part"));
  wire->script = [](Exchange& e) { e.reply(202, "video/mp4", "not yet"); };
  const auto not_ready = complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()));
  CHECK(std::holds_alternative<Failure>(not_ready) && std::get<Failure>(not_ready).error.reason == "jobs.download.status" &&
        read_file(target) == "previous video" && !std::filesystem::exists(target.string() + ".part"));
  wire->script = [&](Exchange& e) { e.reply(200, "video/mp4", video.substr(0, 3000)); };
  CHECK(std::holds_alternative<jobs::Content>(complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()))) &&
        read_file(target) == video.substr(0, 3000) && !std::filesystem::exists(target.string() + ".part"));
  std::filesystem::remove(target);
  // A failed status is no file either: the error body is read as an error.
  wire->script = [](Exchange& e) { e.reply(404, "application/json", R"({"error":{"code":404,"message":"not found"}})"); };
  const auto missing = complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()));
  CHECK(std::holds_alternative<Failure>(missing) && std::get<Failure>(missing).error.http_status == 404 && !std::filesystem::exists(target));

  // A connection lost mid-body is retried, and the file holds the retry's body alone.
  std::size_t attempts = 0;
  wire->script = [&](Exchange& e) {
    if (++attempts == 1) {
      e.head(200, {{"content-type", "video/mp4"}});
      e.callbacks.on_body(std::string_view(video).substr(0, 4096));
      e.finish(transport::Status::Failed, transport::FailureKind::Receive);
    } else e.reply(200, "video/mp4", video.substr(0, 100000));
  };
  const auto retried = complete(client.prepare(jobs::Download{handle, 0, target.string()}, run_for()));
  CHECK(std::holds_alternative<jobs::Content>(retried) && attempts == 2 && read_file(target) == video.substr(0, 100000) &&
        std::get<jobs::Content>(retried).attempt.attempts == 2);

  // Without a path the output is held in memory, under the response limit.
  wire->script = [&](Exchange& e) { e.reply(200, "video/mp4", video.substr(0, 5000)); };
  const auto held = complete(client.prepare(jobs::Download{handle, 0}, run_for()));
  CHECK(std::get<jobs::Content>(held).media && *std::get<jobs::Content>(held).media->data == base64_encode(video.substr(0, 5000)));
  wire->script = [&](Exchange& e) { e.reply(200, "video/mp4", video); };
  CHECK(std::holds_alternative<Failure>(complete(client.prepare(jobs::Download{handle, 0}, run_for()))));
  std::filesystem::remove_all(directory);
}
}  // namespace

int main() {
  try { video_submit(); openai_videos(); job_requests(); job_states(); job_content(); interaction_jobs(); response_jobs(); runtime_job(); std::cout << "job properties passed\n"; return 0; }
  catch (const std::exception& error) { std::cerr << "job test failed: " << error.what() << '\n'; return 1; }
}
