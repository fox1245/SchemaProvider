// Realtime session properties (D8) against tests/support/ws_server.mjs, whose `/v1/realtime` path answers in the
// shape of OpenAI Realtime and records the order of what it received.
//
// Usage: sp_realtime_session_tests <node> <ws_server.mjs>
#include "transport/realtime_session.h"
#include "descriptor/policy.h"
#include "sp/config_defaults.h"
#include "json/json.h"
#include "support/runtime_peer.h"
#include <algorithm>
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using namespace sp;
using namespace std::chrono_literals;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition); } while (false)
runtime_test::Peer* g_peer = nullptr;

// The audio formats of OpenAI Realtime: 24 kHz PCM and G.711.
const char* openai_audio = R"("audio":{"input":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2},{"mime":"audio/pcmu","rate":8000,"sample_bytes":1}],)"
                           R"("output":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2},{"mime":"audio/pcma","rate":8000,"sample_bytes":1}]})";

const char* google_audio = R"("audio":{"input":[{"mime":"audio/pcm;rate=16000","rate":16000,"sample_bytes":2}],)"
                           R"("output":[{"mime":"audio/pcm;rate=24000","rate":24000,"sample_bytes":2}]})";

// A policy whose realtime fact is `connect` on the test peer, with `more` members (each led by a comma) after the
// audio formats. The shape is OpenAI Realtime's, or Google Live's when `google` is set.
descriptor::ValidatedDescriptor local(const std::string& connect = "/v1/realtime", const std::string& more = {}, bool google = false) {
  const std::string origin = "http://127.0.0.1:" + std::to_string(g_peer->port);
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  CHECK(std::holds_alternative<json::Document>(parsed));
  std::string text = "{";
  for (auto member : std::get<json::Document>(parsed).root().members()) {
    if (text.size() > 1) text += ',';
    text += json::quote(member.key) + ":" + (member.key == "endpoints"
        ? std::string(R"([{"endpoint":"realtime","shape":")") + (google ? "google" : "openai") + R"(","origins":[)" + json::quote(origin) +
              R"(],"paths":{"connect":)" + json::quote(connect) + "}," + (google ? google_audio : openai_audio) + more + "}]"
        : member.value.dump());
  }
  auto policy = descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
  auto loaded = descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"realtime-local","family":"openai.chat","connection":{"base_url":)" + json::quote(origin) +
                                 R"(,"paths":{"buffered":"/v1/chat/completions","streaming":"/v1/chat/completions"}}})",
                                 std::get<descriptor::PolicySnapshot>(policy));
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
std::vector<std::string> received() {
  const auto stats = g_peer->command("{\"stats\":true}");
  std::vector<std::string> out;
  for (auto item : stats.root().get("realtime").elements()) out.emplace_back(item.as_string());
  return out;
}
realtime::Setup setup() {
  realtime::Setup value;
  value.model = "gpt-realtime-2.1-mini";
  value.instructions = "Answer briefly.";
  return value;
}
realtime::Session opened(transport::Transport& transport, const descriptor::ValidatedDescriptor& d, realtime::Options options,
                         realtime::Setup with = setup()) {
  auto session = realtime::open(transport, d, "test-key", std::move(with), std::move(options));
  if (auto* error = std::get_if<Error>(&session)) throw std::runtime_error("open refused: " + error->reason);
  return std::get<realtime::Session>(std::move(session));
}
// The audio format types the peer received in session updates, in order (`input:audio/pcmu`).
std::vector<std::string> formats() {
  const auto stats = g_peer->command("{\"stats\":true}");
  std::vector<std::string> out;
  for (auto item : stats.root().get("formats").elements()) out.emplace_back(item.as_string());
  return out;
}
// The mock server records a client event when it reads it, which can be after the client has seen the next answer (or
// `Ready`), so a read of its record waits until `done` holds of it. After `limit` the last read is returned, and the
// check that follows fails.
template <class Read, class Done> auto recorded(Read read, Done done, std::chrono::seconds limit = 10s) {
  const auto until = std::chrono::steady_clock::now() + limit;
  for (;;) {
    auto value = read();
    if (done(value) || std::chrono::steady_clock::now() >= until) return value;
    std::this_thread::sleep_for(5ms);
  }
}
// The outcome of a session that must end by itself: a session that does not is cancelled and the test fails.
realtime::Outcome ended_within(realtime::Session& session, std::chrono::seconds limit = 10s) {
  auto outcome = std::async(std::launch::async, [&] { return session.join(); });
  if (outcome.wait_for(limit) != std::future_status::ready) {
    session.cancel();
    outcome.wait();
    throw std::runtime_error("the session did not end by itself");
  }
  return outcome.get();
}
// Pulls events until one of type T arrives or the session ends.
template <class T> std::optional<T> await(realtime::Session& session, std::chrono::seconds limit = 10s) {
  const auto until = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < until) {
    auto event = session.next_event(100ms);
    if (event && std::holds_alternative<T>(*event)) return std::get<T>(std::move(*event));
    if (!event && session.ended()) return std::nullopt;
  }
  return std::nullopt;
}
std::string pcm(std::size_t bytes) { return std::string(bytes, '\x01'); }

// A tool result goes ahead of queued audio; the end of the audio, a text turn and a request to answer wait for it.
void lanes_and_fences(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  const auto before = received().size();
  realtime::Options options;
  options.lead = 0ms;
  auto session = opened(transport, d, options);
  CHECK(await<realtime::Ready>(session));
  for (int i = 0; i < 5; ++i) CHECK(session.send(realtime::Audio{pcm(4800)}));  // 0.5 s at 24 kHz
  CHECK(session.send(realtime::EndAudio{}));
  CHECK(session.send(realtime::Text{"And in Seoul?"}));
  CHECK(session.send(realtime::ToolResult{"call-1", "get_weather", nullptr}));
  CHECK(session.send(realtime::Respond{}));
  const auto turn = await<realtime::TurnCommitted>(session);
  CHECK(turn && turn->turn.usage.input_total->value == 10 && turn->turn.usage.output_total->value == 5);
  const auto all = recorded(received, [](const auto& seen) { return std::count(seen.begin(), seen.end(), "response.create") > 0; });
  const std::vector<std::string> mine(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
  const auto first = [&](std::string_view type) { return std::find(mine.begin(), mine.end(), type) - mine.begin(); };
  const auto last = [&](std::string_view type) { return std::find(mine.rbegin(), mine.rend(), type).base() - mine.begin() - 1; };
  CHECK(mine.front() == "session.update");
  CHECK(std::count(mine.begin(), mine.end(), "input_audio_buffer.append") == 5);
  // The tool result (the first item) overtook the audio still queued; the commit, the text and the answer did not.
  CHECK(first("conversation.item.create") < last("input_audio_buffer.append"));
  CHECK(first("input_audio_buffer.commit") > last("input_audio_buffer.append"));
  CHECK(last("conversation.item.create") > first("input_audio_buffer.commit") && first("response.create") > last("conversation.item.create"));
  session.close();
  const auto outcome = session.join();
  CHECK(!outcome.error && outcome.clean && outcome.media_dropped == 0);
}

// The host's budget refuses to renew the lease after a turn: the session closes with that reason.
void lease_refused(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  realtime::Options options;
  std::atomic<int> renewals{0};
  options.renew = [&](const Usage& usage) { ++renewals; return usage.total && usage.total->value < 10; };
  auto session = opened(transport, d, options);
  CHECK(session.send(realtime::Respond{}));
  CHECK(await<realtime::TurnCommitted>(session));
  const auto outcome = session.join();
  CHECK(renewals == 1 && outcome.error && outcome.error->reason == "runtime.realtime.lease_refused" && outcome.close_code == 1000);
  CHECK(!session.send(realtime::Respond{}));
}

// Model audio the host does not read is bounded: past the bound the session ends rather than drop it. So is every other
// event: a session that answers in text only is bounded too.
void inbound_overflow(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  realtime::Options options;
  options.inbound_media_bytes = 200000;
  auto session = opened(transport, d, options);
  CHECK(session.send(realtime::Text{"flood"}));
  const auto outcome = ended_within(session);
  CHECK(outcome.error && outcome.error->reason == "runtime.realtime.inbound_overflow" && outcome.error->kind == ErrorKind::ResourceLimit);
  realtime::Options text;
  text.inbound_event_bytes = 200000;
  auto talkative = opened(transport, d, text);
  CHECK(talkative.send(realtime::Text{"flood-text"}));
  const auto text_outcome = ended_within(talkative);
  CHECK(text_outcome.error && text_outcome.error->reason == "runtime.realtime.inbound_overflow" && text_outcome.error->kind == ErrorKind::ResourceLimit);
  // Events the host reads leave the bound: a host that keeps up is not cut off. Each flood is four 64 KiB deltas, within
  // the bound, and the next is asked for only after the host has read the one before; together they are not.
  realtime::Options generous;
  generous.inbound_event_bytes = 300000;
  auto reading = opened(transport, d, generous);
  for (int flood = 0; flood < 2; ++flood) {
    CHECK(reading.send(realtime::Text{"flood-text:4"}));
    int deltas = 0;
    while (deltas < 4) {
      auto event = reading.next_event(5s);
      CHECK(event);
      deltas += std::holds_alternative<realtime::TextDelta>(*event) ? 1 : 0;
    }
  }
  reading.close();
  CHECK(!reading.join().error);
}

// The session's end is `max_duration` after `open`, not after the `Options` were made, and an explicit deadline wins.
void deadline_counts_from_open(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  realtime::Options options;
  options.max_duration = 600ms;
  std::this_thread::sleep_for(700ms);
  const auto begun = std::chrono::steady_clock::now();
  auto session = opened(transport, d, options);
  CHECK(await<realtime::Ready>(session));
  const auto outcome = ended_within(session);
  CHECK(outcome.error && outcome.error->kind == ErrorKind::DeadlineExceeded);
  CHECK(std::chrono::steady_clock::now() - begun >= 500ms);
  options.max_duration = 1h;
  options.deadline = std::chrono::steady_clock::now() + 300ms;
  auto bounded = opened(transport, d, options);
  const auto early = ended_within(bounded);
  CHECK(early.error && early.error->kind == ErrorKind::DeadlineExceeded);
}

// A tool-call turn waits for the message that ends it and carries its usage. When the session ends first, the turn
// settles at the end, and the host's budget sees it.
void tool_turn_settles_at_the_end(transport::Transport& transport) {
  realtime::Options options;
  std::atomic<int> renewals{0};
  options.renew = [&](const Usage&) { ++renewals; return true; };
  auto settled = setup();
  settled.model = "tool-then-close";
  auto session = opened(transport, local("/realtime/google", {}, true), options, settled);
  const auto call = await<realtime::ToolCallEvent>(session);
  CHECK(call && call->name == "get_weather");
  const auto turn = await<realtime::TurnCommitted>(session);
  CHECK(turn && turn->turn.stop.kind == StopKind::ToolUse);
  const auto outcome = session.join();
  CHECK(!outcome.error && renewals == 1);
}

// A provider that ends the session itself over a failure says so with a close code of its own. The fact names the codes
// that are failures and the status each stands for, and the runtime error policy classifies that status.
void provider_close(transport::Transport& transport) {
  const std::string codes = R"(,"close_codes":[{"code":3000,"status":401},{"code":1007,"reason":"API key not valid","status":400},{"code":4003,"status":503}])";
  const auto closed_with = [&](int code, const std::string& reason) {
    auto session = opened(transport, local("/realtime/close/" + std::to_string(code) + "/" + reason, codes), {});
    return ended_within(session);
  };
  const auto wrong_key = closed_with(3000, "invalid_request_error.invalid_api_key");
  CHECK(wrong_key.clean && wrong_key.close_code == 3000 && wrong_key.error);
  CHECK(wrong_key.error->kind == ErrorKind::Authentication && wrong_key.error->retry_class == RetryClass::Never);
  CHECK(wrong_key.error->reason == "runtime.realtime.provider_closed" && wrong_key.error->vendor_code == "3000" && wrong_key.error->http_status == 0);
  // 1007 is invalid frame payload data, sent for a wrong key and for other refusals alike. The code decides: the close
  // reason is the provider's free text, so both are the same invalid request (the fact's 400), never retried, and the
  // raw reason stays in close_reason for a host that looks further. A code the fact does not list is an ordinary close.
  const auto google_key = closed_with(1007, "API%20key%20not%20valid.%20Please%20pass%20a%20valid%20API%20key.");
  const auto other_reason = closed_with(1007, "bad%20payload");
  for (const auto* closed : {&google_key, &other_reason}) {
    CHECK(closed->error && closed->error->kind == ErrorKind::InvalidRequest && closed->error->retry_class == RetryClass::Never);
    CHECK(closed->error->reason == "runtime.realtime.provider_closed" && closed->error->vendor_code == "1007" && closed->error->http_status == 0);
  }
  CHECK(google_key.close_reason.starts_with("API key not valid") && other_reason.close_reason == "bad payload");
  CHECK(!closed_with(4001, "bye").error);
  // The status is the policy's to classify.
  const auto busy = closed_with(4003, "busy");
  CHECK(busy.error && busy.error->kind == ErrorKind::Overloaded && busy.error->retry_class == RetryClass::Transient);
}

// A full audio ring drops its oldest audio, or refuses new audio, by policy.
void media_ring(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  realtime::Options options;
  options.lead = 0ms;
  options.media_bytes = 9600;
  auto session = opened(transport, d, options);
  for (int i = 0; i < 6; ++i) CHECK(session.send(realtime::Audio{pcm(4800)}));
  session.close();
  CHECK(session.join().media_dropped >= 4800);
  options.media_policy = realtime::MediaPolicy::Refuse;
  auto strict = opened(transport, d, options);
  int refused = 0;
  for (int i = 0; i < 6; ++i) refused += strict.send(realtime::Audio{pcm(4800)}) ? 0 : 1;
  CHECK(refused >= 1);
  strict.close();
  CHECK(strict.join().media_dropped == 0);
}

// Control goes ahead of audio even when the ring is full: a tool result reaches the socket while the ring still holds
// the audio queued before it.
void control_preempts_full_ring(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  const auto before = received().size();
  realtime::Options options;
  options.lead = 0ms;
  options.media_bytes = 9600;
  options.media_policy = realtime::MediaPolicy::Refuse;
  auto session = opened(transport, d, options);
  CHECK(await<realtime::Ready>(session));
  // The first chunk leaves at once and holds the rest back for 0.1 s; the ring takes two more and refuses the fourth.
  CHECK(session.send(realtime::Audio{pcm(4800)}));
  CHECK(session.send(realtime::Audio{pcm(4800)}));
  CHECK(session.send(realtime::Audio{pcm(4800)}));
  CHECK(!session.send(realtime::Audio{pcm(4800)}));
  CHECK(session.send(realtime::ToolResult{"call-1", "get_weather", nullptr}));
  // Queued audio moves only when the host calls the session, so what has arrived is what overtook it.
  const auto all = recorded(received, [&](const auto& seen) { return std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "conversation.item.create") > 0; });
  const std::vector<std::string> mine(all.begin() + static_cast<std::ptrdiff_t>(before), all.end());
  CHECK(std::count(mine.begin(), mine.end(), "conversation.item.create") == 1);
  CHECK(std::count(mine.begin(), mine.end(), "input_audio_buffer.append") == 1);
  session.cancel();
  session.join();
}

// A session may choose another audio format of the fact's: G.711 is sent as such, and the input paces at its rate.
void audio_formats(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  const auto before = formats().size();
  auto chosen = setup();
  chosen.input_audio = "audio/pcmu";
  chosen.output_audio = "audio/pcma";
  realtime::Options options;
  options.lead = 0ms;
  const auto begun = received().size();
  auto session = opened(transport, d, options, chosen);
  CHECK(await<realtime::Ready>(session));
  const auto seen = recorded(formats, [&](const auto& list) { return list.size() >= before + 2; });
  CHECK(seen.size() == before + 2 && seen[before] == "input:audio/pcmu" && seen[before + 1] == "output:audio/pcma");
  // 8000 bytes of G.711 are a second (a sixth of a second at the 24 kHz PCM rate): the second chunk waits for the first.
  CHECK(session.send(realtime::Audio{pcm(8000)}));
  CHECK(session.send(realtime::Audio{pcm(8000)}));
  const auto appended = [&] {
    const auto all = received();
    return std::count(all.begin() + static_cast<std::ptrdiff_t>(begun), all.end(), "input_audio_buffer.append");
  };
  // Pulling events moves queued audio, so the waits keep the session going.
  const auto pulled = [&](std::chrono::steady_clock::duration limit, auto done) {
    for (const auto until = std::chrono::steady_clock::now() + limit; std::chrono::steady_clock::now() < until && !done();) session.next_event(25ms);
  };
  pulled(5s, [&] { return appended() >= 1; });
  pulled(400ms, [] { return false; });
  CHECK(appended() == 1);
  pulled(5s, [&] { return appended() >= 2; });
  CHECK(appended() == 2);
  session.close();
  CHECK(!session.join().error);
  // A format the fact does not list is refused before any connection.
  const auto handshakes = g_peer->command("{\"stats\":true}").root().get("handshakes").as_uint();
  auto foreign = setup();
  foreign.input_audio = "audio/pcm;rate=16000";
  const auto refused = realtime::open(transport, d, "test-key", foreign, {});
  CHECK(std::holds_alternative<Error>(refused) && std::get<Error>(refused).reason == "request.realtime.audio_format_invalid");
  CHECK(g_peer->command("{\"stats\":true}").root().get("handshakes").as_uint() == handshakes);
}

// The audio and turn markers the server received since `before`, in order: 'a' for audio, 'c' for the end of it. Pulling
// events moves queued audio, so the wait keeps the session going.
std::string audio_order(realtime::Session& session, std::size_t before, std::size_t count) {
  std::string order;
  for (const auto until = std::chrono::steady_clock::now() + 5s; std::chrono::steady_clock::now() < until && order.size() < count;) {
    session.next_event(25ms);
    order.clear();
    const auto all = received();
    for (auto i = before; i < all.size(); ++i) {
      if (all[i] == "input_audio_buffer.append") order += 'a';
      else if (all[i] == "input_audio_buffer.commit") order += 'c';
    }
  }
  return order;
}

// Audio ahead of a turn marker still in the ring is never dropped: when the ring holds nothing else, the new audio is
// refused. Audio after the last marker goes first.
void media_ring_fence(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  realtime::Options options;
  options.lead = 0ms;
  options.media_bytes = 24000;
  // The first chunk leaves at once and holds the rest back for 0.25 s at 24 kHz.
  const auto chunk = [] { return realtime::Audio{pcm(12000)}; };
  {
    const auto before = received().size();
    auto session = opened(transport, d, options);
    CHECK(await<realtime::Ready>(session));
    for (int i = 0; i < 3; ++i) CHECK(session.send(chunk()));
    CHECK(session.send(realtime::EndAudio{}));
    CHECK(!session.send(chunk()));  // the two chunks in the ring are fenced by the marker
    CHECK(audio_order(session, before, 4) == "aaac");
    session.close();
    const auto outcome = session.join();
    CHECK(!outcome.error && outcome.media_dropped == 0);
  }
  {
    const auto before = received().size();
    auto session = opened(transport, d, options);
    CHECK(await<realtime::Ready>(session));
    CHECK(session.send(chunk()));
    CHECK(session.send(chunk()));
    CHECK(session.send(realtime::EndAudio{}));
    CHECK(session.send(chunk()));
    CHECK(session.send(chunk()));  // the audio after the marker makes room; the one before it stays
    CHECK(audio_order(session, before, 4) == "aaca");
    session.close();
    const auto outcome = session.join();
    CHECK(!outcome.error && outcome.media_dropped == 12000);
  }
}

// A session that does not close cleanly says why: a cancel is `Cancelled`, and a refused handshake is classified by the
// runtime error policy as an HTTP answer is, with the server's status. Neither is a transport fault.
void ends_by_cause(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  auto session = opened(transport, d, {});
  CHECK(await<realtime::Ready>(session));
  session.cancel();
  const auto cancelled = session.join();
  CHECK(cancelled.error && cancelled.error->kind == ErrorKind::Cancelled && cancelled.error->reason == "runtime.realtime.cancelled");
  CHECK(!cancelled.clean);
  struct Refusal { int status; ErrorKind kind; RetryClass retry; };
  const Refusal refusals[]{{401, ErrorKind::Authentication, RetryClass::Never}, {403, ErrorKind::Permission, RetryClass::Never},
                           {429, ErrorKind::LimitUnknown, RetryClass::Unknown}, {503, ErrorKind::Overloaded, RetryClass::Transient},
                           {418, ErrorKind::RemoteFailure, RetryClass::Unknown}};
  const auto refused_by = [&](const Refusal& refusal, realtime::Options options) {
    const auto refusing = local("/reject/" + std::to_string(refusal.status));
    auto refused = opened(transport, refusing, std::move(options));
    const auto outcome = refused.join();
    CHECK(!outcome.clean && outcome.error && outcome.error->reason == "runtime.realtime.refused" && outcome.error->http_status == refusal.status);
    return outcome.error;
  };
  for (const auto& refusal : refusals) {
    const auto error = refused_by(refusal, {});
    CHECK(error->kind == refusal.kind && error->retry_class == refusal.retry);
  }
  // The policy is the host's to choose: here it rates 429 as a rate limit.
  std::string text(config_defaults::error_policy_json);
  const std::string listed = R"({"kind":"LimitUnknown","retry":"Unknown","status":429})";
  const auto at = text.find(listed);
  CHECK(at != std::string::npos);
  text.replace(at, listed.size(), R"({"kind":"RateLimited","retry":"Transient","status":429})");
  auto policy = configuration::load_runtime_policy(config_defaults::runtime_defaults_json, text);
  CHECK(std::holds_alternative<configuration::PolicySnapshot>(policy));
  realtime::Options options;
  options.runtime_policy = std::get<configuration::PolicySnapshot>(policy);
  const auto limited = refused_by({429, ErrorKind::RateLimited, RetryClass::Transient}, options);
  CHECK(limited->kind == ErrorKind::RateLimited && limited->retry_class == RetryClass::Transient);
}

// A setup outside the fact is refused before any connection.
void refused_setup(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  const auto handshakes = g_peer->command("{\"stats\":true}").root().get("handshakes").as_uint();
  auto bad = setup();
  auto parsed = json::parse(R"({"temperature":0.5})");
  bad.extensions = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  auto session = realtime::open(transport, d, "test-key", bad, {});
  CHECK(std::holds_alternative<Error>(session) && std::get<Error>(session).reason == "request.realtime.options_not_admitted");
  CHECK(g_peer->command("{\"stats\":true}").root().get("handshakes").as_uint() == handshakes);
}

// The executor of a host that calls the session: it runs nothing, and says whether the host pumps it on the calling
// thread (`pumped`) and whether a task of it is running (`running`).
class TestHost final : public runtime::Executor {
 public:
  void post(Task) override {}
  Timer schedule(runtime::SteadyTime, Task) override { return 0; }
  void cancel(Timer) noexcept override {}
  runtime::SteadyTime now() const noexcept override { return std::chrono::steady_clock::now(); }
  runtime::WallTime wall_now() const noexcept override { return std::chrono::system_clock::now(); }
  bool in_thread() const noexcept override { return running; }
  void shutdown() noexcept override {}
  bool host_pumped() const noexcept override { return pumped; }
  bool pumped = false, running = false;
};
void expect_blocking_refusal(const std::optional<Error>& error, std::string_view reason) {
  CHECK(error && error->kind == ErrorKind::Misuse && error->reason == reason);
}

// A wait for events needs another thread. It is refused at once, without waiting, when the host's executor is pumped by
// the calling thread, when called from a task of that executor, and from an I/O thread; the session is untouched, and
// waits again once the call is allowed.
void blocking_calls_refuse(transport::Transport& transport, const descriptor::ValidatedDescriptor& d) {
  const auto quick = [](auto&& call) {
    const auto begun = std::chrono::steady_clock::now();
    auto result = call();
    CHECK(std::chrono::steady_clock::now() - begun < 2s);
    return result;
  };
  const auto before = received().size();
  auto host = std::make_shared<TestHost>();
  realtime::Options options;
  options.executor = host;
  auto session = opened(transport, d, options);
  // The host is pumped by the calling thread: the pull API cannot be used, whatever the timeout.
  host->pumped = true;
  CHECK(!quick([&] { return session.next_event(10s); }));
  expect_blocking_refusal(session.last_error(), runtime::blocking_host_pumped_reason);
  const auto joined = quick([&] { return session.join(); });
  expect_blocking_refusal(joined.error, runtime::blocking_host_pumped_reason);
  CHECK(!joined.clean && !session.ended());
  // The session itself is alive: it connected and what is sent reaches the server.
  CHECK(session.send(realtime::Text{"still here"}));
  std::vector<std::string> seen;
  for (const auto until = std::chrono::steady_clock::now() + 10s; std::chrono::steady_clock::now() < until;) {
    seen = received();
    if (std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "conversation.item.create")) break;
    std::this_thread::sleep_for(5ms);
  }
  CHECK(std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "session.update") == 1);
  CHECK(std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "conversation.item.create") == 1);
  host->pumped = false;
  // A task of the host's executor is running on this thread.
  host->running = true;
  CHECK(!quick([&] { return session.next_event(10s); }));
  expect_blocking_refusal(session.last_error(), runtime::blocking_in_thread_reason);
  expect_blocking_refusal(quick([&] { return session.join(); }).error, runtime::blocking_in_thread_reason);
  host->running = false;
  // Allowed again, the waits are the waits they were.
  CHECK(await<realtime::Ready>(session));
  session.cancel();
  const auto outcome = session.join();
  CHECK(outcome.error && outcome.error->kind == ErrorKind::Cancelled);

  // From an I/O thread, with no executor at all: the callback that renews the lease runs there.
  realtime::Options callback;
  realtime::Session* self = nullptr;
  bool pulled = true;
  std::optional<Error> pull_error, join_error;
  std::atomic<bool> called{false};
  callback.renew = [&](const Usage&) {
    pulled = self->next_event(10s).has_value();
    pull_error = self->last_error();
    join_error = self->join().error;
    called = true;
    return true;
  };
  auto inside = opened(transport, d, callback);
  self = &inside;
  CHECK(inside.send(realtime::Respond{}));
  CHECK(await<realtime::TurnCommitted>(inside));
  for (const auto until = std::chrono::steady_clock::now() + 5s; !called && std::chrono::steady_clock::now() < until;) std::this_thread::sleep_for(5ms);
  CHECK(called && !pulled);
  expect_blocking_refusal(pull_error, runtime::blocking_in_thread_reason);
  expect_blocking_refusal(join_error, runtime::blocking_in_thread_reason);
  inside.close();
  CHECK(!inside.join().error);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) { std::cerr << "usage: sp_realtime_session_tests <node> <ws_server.mjs>\n"; return 2; }
  try {
    runtime_test::Peer peer(argv[1], argv[2]);
    g_peer = &peer;
    transport::Transport transport;
    const auto d = local();
    lanes_and_fences(transport, d);
    lease_refused(transport, d);
    inbound_overflow(transport, d);
    deadline_counts_from_open(transport, d);
    provider_close(transport);
    tool_turn_settles_at_the_end(transport);
    control_preempts_full_ring(transport, d);
    blocking_calls_refuse(transport, d);
    audio_formats(transport, d);
    media_ring(transport, d);
    media_ring_fence(transport, d);
    ends_by_cause(transport, d);
    refused_setup(transport, d);

    // Live Interactions (D8-rev2) session tests: 3-lane pacing, idle keepalive, StatusUpdate renew, and clean reconnect handoff.
    {
      const auto live_descriptor = [&](const std::string& connect_path = "/v1beta/interactions/live") {
        const std::string origin = "http://127.0.0.1:" + std::to_string(g_peer->port);
        auto parsed = json::parse(config_defaults::descriptor_policy_json);
        CHECK(std::holds_alternative<json::Document>(parsed));
        std::string text = "{";
        for (auto member : std::get<json::Document>(parsed).root().members()) {
          if (text.size() > 1) text += ',';
          text += json::quote(member.key) + ":" +
                  (member.key == "endpoints"
                       ? std::string(R"([{"endpoint":"live_interactions","shape":"google","origins":[)") + json::quote(origin) +
                             R"(],"paths":{"connect":)" + json::quote(connect_path) + R"(,"create_auth_token":"/t","delete_auth_token":"/t/{id}"},"auth":"x-goog-api-key",)" +
                             google_audio + R"(,"close_codes":[{"code":1007,"status":400}]}])"
                       : member.value.dump());
        }
        auto policy = descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
        CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
        auto loaded = descriptor::load(
            R"({"descriptor_version":1,"revision":1,"id":"live-local","family":"google.interactions","connection":{"base_url":)" +
                json::quote(origin) + R"(,"paths":{"buffered":"/v1beta/interactions","streaming":"/v1beta/interactions"}}})",
            std::get<descriptor::PolicySnapshot>(policy));
        CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
        return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
      };

      const auto dl = live_descriptor();
      realtime::Setup s;
      s.model = "gemini-live-duplex-1";
      realtime::Options opts;
      opts.video_min_interval = 400ms;
      opts.idle_keepalive_interval = 60ms;
      opts.idle_keepalive_chunk = 20ms;
      std::atomic<int> renew_calls{0};
      opts.renew = [&](const Usage& u) {
        ++renew_calls;
        // Refuse on the second cumulative renewal (`total_audio_seconds: 6`).
        if (const auto it = u.extra.find("total_audio_seconds"); it != u.extra.end() && it->second.value >= 6) return false;
        return true;
      };
      const auto before = received().size();
      auto session = opened(transport, dl, opts, s);
      // 1. Burst 5 VideoFrames on "camera" -> 1st flushes immediately, next 3 dropped (coalesced), 5th waits for video_min_interval.
      const std::string jpeg_b64 = base64_encode(std::string("\xff\xd8\xff\xd9", 4));
      for (int i = 0; i < 5; ++i) CHECK(session.send(realtime::video(jpeg_b64, "camera")));
      // Control still goes immediately.
      CHECK(session.send(realtime::ActivityStart{}));
      CHECK(session.send(realtime::Text{"bill"}));
      // Expect Ready, AudioDelta, Transcripts, StatusUpdate (5s triggers renew -> true).
      bool saw_status = false, saw_audio = false;
      for (int i = 0; i < 20; ++i) {
        auto ev = session.next_event(2s);
        if (!ev) break;
        if (std::holds_alternative<realtime::AudioDelta>(*ev)) saw_audio = true;
        if (const auto* st = std::get_if<realtime::StatusUpdate>(&*ev); st && !st->terminal) {
          saw_status = true;
          break;
        }
      }
      CHECK(saw_audio && saw_status && renew_calls.load() == 1);
      // Wait past keepalive interval via next_event so zero-PCM keepalive fires at least once, and final pending video frame flushes.
      CHECK(!session.next_event(150ms));
      // Trigger terminal StatusUpdate (6s -> renew returns false -> lease_refused).
      CHECK(session.send(realtime::Complete{}));
      CHECK(!session.send(realtime::video(jpeg_b64, "camera")));
      const auto out = ended_within(session);
      CHECK(out.error && out.error->reason == "runtime.realtime.lease_refused");
      CHECK(renew_calls.load() == 2 && out.video_dropped >= 3);
      const auto seen = recorded(received, [&](const std::vector<std::string>& events) {
        return std::count(events.begin() + static_cast<std::ptrdiff_t>(before), events.end(), "input.audio.append") >= 1;
      });
      CHECK(std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "input.video.append") <= 2);
      CHECK(std::count(seen.begin() + static_cast<std::ptrdiff_t>(before), seen.end(), "input.audio.append") >= 1);

      // 2. Clean WS close 1000 after `interaction.requires_reconnection` is not an error.
      const auto dl_rec = live_descriptor("/realtime/live-reconnect");
      auto rec_sess = opened(transport, dl_rec, realtime::Options{}, s);
      const auto drain = await<realtime::DrainNotice>(rec_sess);
      CHECK(drain && drain->reconnect_required && drain->continuation_token == "cont-local-1");
      const auto rec_out = ended_within(rec_sess);
      CHECK(rec_out.reconnect_required && !rec_out.error && rec_out.clean && rec_out.close_code == 1000);

      // 3. Concurrent send(VideoFrame) wakes blocked next_event() so throttled video flushes promptly without stalling.
      realtime::Options wake_opts;
      wake_opts.video_min_interval = 60ms;
      auto wake_sess = opened(transport, dl, wake_opts, s);
      CHECK(await<realtime::Ready>(wake_sess).has_value());
      const auto init_before = received().size();
      CHECK(wake_sess.send(realtime::video(jpeg_b64, "wake_cam")));
      (void)recorded(received, [&](const std::vector<std::string>& events) {
        return std::count(events.begin() + static_cast<std::ptrdiff_t>(init_before), events.end(), "input.video.append") >= 1;
      });
      const auto wake_before = received().size();
      std::thread waiter([&] { (void)wake_sess.next_event(4s); });
      std::this_thread::sleep_for(20ms);
      const auto t_wake_send = std::chrono::steady_clock::now();
      CHECK(wake_sess.send(realtime::video(jpeg_b64, "wake_cam")));
      (void)recorded(received, [&](const std::vector<std::string>& events) {
        return std::count(events.begin() + static_cast<std::ptrdiff_t>(wake_before), events.end(), "input.video.append") >= 1;
      });
      CHECK(std::chrono::steady_clock::now() - t_wake_send < 1500ms);
      wake_sess.close();
      waiter.join();
      (void)wake_sess.join();

      // 4. OpenAI Realtime Cancel{} sends response.cancel and leaves idle keepalive enabled; close() with active keepalive finishes cleanly without spinning.
      realtime::Options oai_opts;
      oai_opts.idle_keepalive_interval = 40ms;
      oai_opts.idle_keepalive_chunk = 20ms;
      realtime::Setup oai_s;
      oai_s.model = "gpt-realtime";
      const auto oai_before = received().size();
      auto oai_sess = opened(transport, local(), oai_opts, oai_s);
      CHECK(await<realtime::Ready>(oai_sess).has_value());
      CHECK(oai_sess.send(realtime::Cancel{}));
      CHECK(!oai_sess.next_event(100ms).has_value());
      const auto oai_seen = recorded(received, [&](const std::vector<std::string>& events) {
        return std::count(events.begin() + static_cast<std::ptrdiff_t>(oai_before), events.end(), "input_audio_buffer.append") >= 1;
      });
      CHECK(std::count(oai_seen.begin() + static_cast<std::ptrdiff_t>(oai_before), oai_seen.end(), "input_audio_buffer.append") >= 1);
      oai_sess.close();
      CHECK(!oai_sess.next_event(200ms).has_value());
      (void)oai_sess.join();

      // 5. Genie 4 interactive world streaming: 2-step connect, WorldSetup, VideoDelta + 48 kHz stereo AudioDelta,
      // cumulative usage renewal on step.stop and step.delta.metadata.total_usage, UserAction, post-Complete guard,
      // and inbound VideoDelta overflow protection.
      {
        const auto genie_before = received().size();
        realtime::Setup gs;
        gs.interaction_id = "int_genie_local";
        auto genie_renews = std::make_shared<std::atomic<int>>(0);
        auto wait_renews = [&](int want) {
          for (const auto until = std::chrono::steady_clock::now() + 2s;
               genie_renews->load() < want && std::chrono::steady_clock::now() < until;)
            std::this_thread::sleep_for(5ms);
          return genie_renews->load();
        };
        realtime::Options g_opts;
        g_opts.renew = [genie_renews](const Usage& u) {
          if (u.extra.contains("output_tokens_by_modality.video")) ++(*genie_renews);
          return true;
        };
        auto gsess = opened(transport, dl, g_opts, gs);
        CHECK(await<realtime::Ready>(gsess).has_value());
        CHECK(gsess.send(realtime::world_setup("Starry canal bridge")));
        bool saw_video1 = false, saw_audio48 = false, saw_step_stop_usage = false;
        for (int i = 0; i < 20 && !(saw_video1 && saw_audio48 && saw_step_stop_usage); ++i) {
          auto ev = gsess.next_event(2s);
          if (!ev) break;
          if (const auto* v = std::get_if<realtime::VideoDelta>(&*ev)) {
            CHECK(v->mime == "image/jpeg" && v->resolution == "medium" && v->data.size() == 4);
            saw_video1 = true;
          } else if (const auto* a = std::get_if<realtime::AudioDelta>(&*ev)) {
            CHECK(a->mime == "audio/l16" && a->sample_rate == 48000u && a->channels == 2u);
            saw_audio48 = true;
          } else if (const auto* st = std::get_if<realtime::StatusUpdate>(&*ev);
                     st && !st->terminal && st->usage && st->usage->output_total && st->usage->output_total->value == 960u) {
            saw_step_stop_usage = true;
          }
        }
        CHECK(saw_video1 && saw_audio48 && saw_step_stop_usage && wait_renews(1) == 1);
        CHECK(gsess.send(realtime::user_action(realtime::UserActionKind::KeyDown, realtime::UserActionKey::KeyW)));
        CHECK(gsess.send(realtime::user_action(realtime::UserActionKind::KeyUp, realtime::UserActionKey::KeyW)));
        CHECK(gsess.send(realtime::Text{"Gentle rain begins"}));
        bool saw_video2 = false, saw_delta_usage = false;
        for (int i = 0; i < 20 && !(saw_video2 && saw_delta_usage); ++i) {
          auto ev = gsess.next_event(2s);
          if (!ev) break;
          if (const auto* v = std::get_if<realtime::VideoDelta>(&*ev); v && v->event_id == "gv2") saw_video2 = true;
          else if (const auto* st = std::get_if<realtime::StatusUpdate>(&*ev);
                   st && !st->terminal && st->usage && st->usage->output_total && st->usage->output_total->value == 1920u) {
            saw_delta_usage = true;
          }
        }
        CHECK(saw_video2 && saw_delta_usage && wait_renews(2) == 2);
        CHECK(gsess.send(realtime::Complete{}));
        CHECK(!gsess.send(realtime::world_setup("Blocked after complete")));
        CHECK(!gsess.send(realtime::user_action(realtime::UserActionKind::KeyClick, realtime::UserActionKey::Space)));
        const auto gout = ended_within(gsess);
        CHECK(!gout.error && gout.clean && gout.close_code == 1000);
        const auto genie_seen = recorded(received, [&](const std::vector<std::string>& events) {
          return std::count(events.begin() + static_cast<std::ptrdiff_t>(genie_before), events.end(), "interaction.complete") >= 1;
        });
        CHECK(std::count(genie_seen.begin() + static_cast<std::ptrdiff_t>(genie_before), genie_seen.end(), "world_setup") == 1);
        CHECK(std::count(genie_seen.begin() + static_cast<std::ptrdiff_t>(genie_before), genie_seen.end(), "user_action") == 2);
        CHECK(std::count(genie_seen.begin() + static_cast<std::ptrdiff_t>(genie_before), genie_seen.end(), "input") == 1);

        realtime::Options vf_opts;
        vf_opts.inbound_media_bytes = 200000;
        auto vflood = opened(transport, dl, vf_opts, gs);
        CHECK(vflood.send(realtime::world_setup("flood-video")));
        const auto vout = ended_within(vflood);
        CHECK(vout.error && vout.error->reason == "runtime.realtime.inbound_overflow" &&
              vout.error->kind == ErrorKind::ResourceLimit);
      }
    }

    // OpenAI GPT-Live (D8-rev3): Primary (usage renew + lease refusal), Sideband (no session.start, pause/resume, DTMF, no keepalive), and Fork.
    {
      const auto openai_live_descriptor = [&]() {
        const std::string origin = "http://127.0.0.1:" + std::to_string(g_peer->port);
        auto parsed = json::parse(config_defaults::descriptor_policy_json);
        CHECK(std::holds_alternative<json::Document>(parsed));
        std::string text = "{";
        for (auto member : std::get<json::Document>(parsed).root().members()) {
          if (text.size() > 1) text += ',';
          text += json::quote(member.key) + ":" +
                  (member.key == "endpoints"
                       ? std::string(R"([{"endpoint":"live_sessions","shape":"openai","origins":[)") + json::quote(origin) +
                             R"(],"paths":{"connect":"/v1/live/sessions","attach":"/v1/live/sessions/{id}/attach","fork_ws":"/v1/live/sessions/{id}/fork",)" +
                             R"("create":"/v1/live/sessions","fork":"/v1/live/sessions/{id}/fork","content":"/v1/live/sessions/{id}/content",)" +
                             R"("accept":"/v1/live/sessions/{id}/accept","reject":"/v1/live/sessions/{id}/reject",)" +
                             R"("hangup":"/v1/live/sessions/{id}/hangup","refer":"/v1/live/sessions/{id}/refer"},)" +
                             R"("billing":{"connect":"model","attach":"none","fork_ws":"unpriced","create":"unpriced","fork":"unpriced",)" +
                             R"("content":"none","accept":"unpriced","reject":"none","hangup":"none","refer":"none"},"charge_on_accept":true,)" +
                             openai_audio + R"(,"close_codes":[{"code":3000,"status":401}]}])"
                       : member.value.dump());
        }
        auto policy = descriptor::load_policy(text + "}", config_defaults::codec_defaults_json);
        CHECK(std::holds_alternative<descriptor::PolicySnapshot>(policy));
        auto loaded = descriptor::load(
            R"({"descriptor_version":1,"revision":1,"id":"openai-live-local","family":"openai.responses","connection":{"base_url":)" +
                json::quote(origin) + R"(,"paths":{"buffered":"/v1/responses","streaming":"/v1/responses"}}})",
            std::get<descriptor::PolicySnapshot>(policy));
        CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(loaded));
        return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
      };
      const auto dl = openai_live_descriptor();

      // 1. Primary session: start, audio, commentary, usage renewal (5s ok, 6s lease_refused).
      realtime::Setup p;
      p.endpoint = realtime::Endpoint::OpenAILive;
      p.live_role = realtime::LiveRole::Primary;
      p.model = "gpt-live-1.2";
      std::atomic<int> renewals{0};
      realtime::Options p_opts;
      p_opts.renew = [&](const Usage& u) {
        ++renewals;
        if (const auto it = u.extra.find("total_audio_seconds"); it != u.extra.end() && it->second.value >= 6) return false;
        return true;
      };
      auto psess = opened(transport, dl, p_opts, p);
      const auto ready = await<realtime::Ready>(psess);
      CHECK(ready && ready->session_id == "live_local_1");
      CHECK(psess.send(realtime::Audio{std::string(480, '\0')}));
      CHECK(psess.send(realtime::AppendContext{realtime::ContextKind::Commentary, "note", std::nullopt, "cm1"}));
      bool saw_in_tr = false, saw_out_aud = false, saw_out_tr = false, saw_notice = false, saw_usage = false;
      for (int i = 0; i < 20 && !(saw_in_tr && saw_out_aud && saw_out_tr && saw_notice && saw_usage); ++i) {
        auto ev = psess.next_event(2s);
        if (!ev) break;
        if (const auto* t = std::get_if<realtime::Transcript>(&*ev)) { if (t->input) saw_in_tr = true; else saw_out_tr = true; }
        else if (std::holds_alternative<realtime::AudioDelta>(*ev)) saw_out_aud = true;
        else if (std::holds_alternative<realtime::LiveNotice>(*ev)) saw_notice = true;
        else if (const auto* st = std::get_if<realtime::StatusUpdate>(&*ev); st && !st->terminal && st->usage) saw_usage = true;
      }
      CHECK(saw_in_tr && saw_out_aud && saw_out_tr && saw_notice && saw_usage && renewals.load() == 1);
      CHECK(psess.send(realtime::Complete{}));
      const auto p_out = ended_within(psess);
      CHECK(p_out.error && p_out.error->reason == "runtime.realtime.lease_refused" && renewals.load() == 2);

      // 2. Sideband session: no session.start, receives paused/resumed/reflected input audio, sends DTMF, no keepalive audio.
      realtime::Setup sb;
      sb.endpoint = realtime::Endpoint::OpenAILive;
      sb.live_role = realtime::LiveRole::Sideband;
      sb.session_id = "ls_sb_1";
      sb.graceful_close = true;
      realtime::Options sb_opts;
      sb_opts.idle_keepalive_interval = 40ms;
      sb_opts.idle_keepalive_chunk = 20ms;
      const auto sb_before = received().size();
      auto sbsess = opened(transport, dl, sb_opts, sb);
      bool saw_pause = false, saw_resume = false, saw_reflected = false, saw_dtmf = false;
      CHECK(sbsess.send(realtime::SendDtmf{"#", "d1"}));
      for (int i = 0; i < 20 && !(saw_pause && saw_resume && saw_reflected && saw_dtmf); ++i) {
        auto ev = sbsess.next_event(2s);
        if (!ev) break;
        if (const auto* ms = std::get_if<realtime::MediaState>(&*ev)) { if (ms->standby) saw_pause = true; else saw_resume = true; }
        else if (const auto* a = std::get_if<realtime::AudioDelta>(&*ev); a && a->input) saw_reflected = true;
        else if (const auto* te = std::get_if<realtime::TransportEvent>(&*ev); te && te->type == "transport.dtmf.sent") saw_dtmf = true;
      }
      CHECK(saw_pause && saw_resume && saw_reflected && saw_dtmf);
      CHECK(!sbsess.next_event(120ms));
      const auto sb_seen = received();
      CHECK(std::count(sb_seen.begin() + static_cast<std::ptrdiff_t>(sb_before), sb_seen.end(), "session.start") == 0);
      CHECK(std::count(sb_seen.begin() + static_cast<std::ptrdiff_t>(sb_before), sb_seen.end(), "session.input_audio.append") == 0);
      sbsess.close();
      (void)ended_within(sbsess);

      // 3. Fork session: connects to /v1/live/sessions/{id}/fork and receives session.started.
      realtime::Setup fk;
      fk.endpoint = realtime::Endpoint::OpenAILive;
      fk.live_role = realtime::LiveRole::Fork;
      fk.session_id = "ls_fk_1";
      auto fksess = opened(transport, dl, realtime::Options{}, fk);
      CHECK(await<realtime::Ready>(fksess).has_value());
      CHECK(fksess.send(realtime::Complete{}));
      const auto fk_out = ended_within(fksess);
      CHECK(!fk_out.error && fk_out.clean && fk_out.close_code == 1000);
    }

    g_peer = nullptr;
    std::cout << "realtime session properties passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "realtime session test failed: " << error.what() << '\n';
    return 1;
  }
}
