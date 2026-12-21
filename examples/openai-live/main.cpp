#include <codecs/realtime.h>
#include <codecs/speech.h>
#include <core/media.h>
#include <core/pricing.h>
#include <cppdotenv/dotenv.hpp>
#include <descriptor/catalogue.h>
#include <descriptor/presets.h>
#include <runtime/client.h>
#include <transport/realtime_session.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;

class ExampleError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct CliArgs {
  std::string mode;
  std::string dotenv_path;
  std::string openai_key_name;
  std::string model = "gpt-live-1.2";
  std::string voice = "marin";
  std::string prompt;
  std::string wav_path;
};

struct TurnResult {
  std::string user_prompt;
  std::string user_pcm24;
  std::string user_asr;
  std::string model_pcm24;
  std::string model_transcript;
  bool completed_cleanly = false;
};

void print_usage_banner() {
  std::cerr << "Usage: sp_openai_live <mode> <dotenv-path> <openai-key-name> "
               "[--model <name>] [--voice <name>] [--prompt <text>] [--wav <out.wav>]\n"
               "Modes: commentary | duplex\n";
}

CliArgs parse_args(int argc, char** argv) {
  if (argc < 4) {
    print_usage_banner();
    throw ExampleError("missing required positional arguments");
  }
  for (int i = 1; i < argc; ++i) {
    if (!argv[i] || !*argv[i]) {
      throw ExampleError("CLI arguments must not be empty");
    }
  }
  CliArgs args;
  args.mode = argv[1];
  args.dotenv_path = argv[2];
  args.openai_key_name = argv[3];
  if (args.mode != "commentary" && args.mode != "duplex") {
    throw ExampleError("unknown mode; expected commentary or duplex");
  }

  for (int i = 4; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    auto next_val = [&](const char* name) -> std::string {
      if (i + 1 >= argc || !argv[i + 1] || !*argv[i + 1]) {
        throw ExampleError(std::string("missing value for ") + name);
      }
      return argv[++i];
    };
    if (flag == "--model") {
      args.model = next_val("--model");
    } else if (flag == "--voice") {
      args.voice = next_val("--voice");
    } else if (flag == "--prompt") {
      args.prompt = next_val("--prompt");
    } else if (flag == "--wav") {
      args.wav_path = next_val("--wav");
    } else {
      throw ExampleError("unknown flag");
    }
  }
  return args;
}

std::string load_api_key(const std::string& dotenv_path, const std::string& key_name) {
  auto values = cppdotenv::dotenv_values(dotenv_path.c_str(), false);
  const auto found = values.find(key_name);
  if (found == values.end() || found->second.empty()) {
    throw ExampleError("named API key is missing or empty in dotenv");
  }
  return std::move(found->second);
}

void wipe_string(std::string& secret) noexcept {
  std::fill(secret.begin(), secret.end(), '\0');
  secret.clear();
}

sp::runtime::RunOptions default_run_options() {
  sp::runtime::RunOptions run;
  run.streaming = false;
  run.deadline = std::chrono::steady_clock::now() + 30s;
  sp::runtime::RetryPolicy retry;
  retry.enabled = false;
  retry.max_attempts = 1;
  run.retry = retry;
  return run;
}

double pcm16_rms(std::string_view pcm) {
  const std::size_t n = pcm.size() / 2;
  if (n == 0) return 0.0;
  double sum = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const auto b0 = static_cast<std::uint8_t>(pcm[2 * i]);
    const auto b1 = static_cast<std::uint8_t>(pcm[2 * i + 1]);
    const double s = static_cast<double>(
        static_cast<std::int16_t>(static_cast<std::uint16_t>(b0) | (static_cast<std::uint16_t>(b1) << 8)));
    sum += s * s;
  }
  return std::sqrt(sum / static_cast<double>(n));
}

std::string trim_pcm24_silence(std::string_view pcm24) {
  const std::size_t aligned = pcm24.size() & ~std::size_t{1};
  constexpr std::size_t kWin = 960; // 20 ms @ 24 kHz 16-bit mono
  std::optional<std::size_t> first_active;
  std::size_t last_active_end = 0;
  for (std::size_t off = 0; off < aligned; off += kWin) {
    const std::size_t len = (std::min)(kWin, aligned - off);
    if (pcm16_rms(pcm24.substr(off, len)) > 120.0) {
      if (!first_active) first_active = off;
      last_active_end = off + len;
    }
  }
  if (!first_active) return std::string(pcm24.substr(0, aligned));
  const std::size_t lead = 4u * kWin; // 80 ms leading pad
  const std::size_t tail = 5u * kWin; // 100 ms trailing pad
  const std::size_t start = (*first_active > lead) ? (*first_active - lead) : 0u;
  const std::size_t end = (std::min)(aligned, last_active_end + tail);
  return std::string(pcm24.substr(start & ~std::size_t{1}, (end - start) & ~std::size_t{1}));
}

std::string synthesize_pcm24(sp::runtime::Client& tts_client, const std::string& text) {
  sp::speech::Request sreq{"gpt-4o-mini-tts", text, "alloy"};
  sreq.format = "pcm";
  auto res = tts_client.complete(sreq, default_run_options());
  if (const auto* fail = std::get_if<sp::Failure>(&res)) {
    throw ExampleError("OpenAI speech synthesis failed (kind=" +
                       std::to_string(static_cast<int>(fail->error.kind)) +
                       ", http=" + std::to_string(fail->error.http_status) + ")");
  }
  const auto& audio = std::get<sp::speech::Result>(res).audio;
  std::string pcm24;
  if (!audio.data || !sp::base64_decode(*audio.data, pcm24) || pcm24.empty()) {
    throw ExampleError("synthesized speech payload is empty or invalid base64");
  }
  return trim_pcm24_silence(pcm24);
}

void write_le16(std::vector<char>& buf, std::size_t offset, std::uint16_t value) {
  buf[offset] = static_cast<char>(value & 0xffu);
  buf[offset + 1] = static_cast<char>((value >> 8) & 0xffu);
}

void write_le32(std::vector<char>& buf, std::size_t offset, std::uint32_t value) {
  buf[offset] = static_cast<char>(value & 0xffu);
  buf[offset + 1] = static_cast<char>((value >> 8) & 0xffu);
  buf[offset + 2] = static_cast<char>((value >> 16) & 0xffu);
  buf[offset + 3] = static_cast<char>((value >> 24) & 0xffu);
}

void write_wav_24k_mono(const std::string& path, std::string_view pcm24) {
  const std::size_t aligned = pcm24.size() & ~std::size_t{1};
  if (aligned > static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)() - 36u)) {
    throw ExampleError("audio buffer exceeds WAV size limit");
  }
  const auto data_bytes = static_cast<std::uint32_t>(aligned);
  std::vector<char> header(44, 0);
  const char riff_tag[] = {'R', 'I', 'F', 'F'};
  const char wave_tag[] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
  const char data_tag[] = {'d', 'a', 't', 'a'};
  std::copy(std::begin(riff_tag), std::end(riff_tag), header.begin());
  write_le32(header, 4, 36u + data_bytes);
  std::copy(std::begin(wave_tag), std::end(wave_tag), header.begin() + 8);
  write_le32(header, 16, 16u);
  write_le16(header, 20, 1u);
  write_le16(header, 22, 1u);
  write_le32(header, 24, 24000u);
  write_le32(header, 28, 24000u * 2u);
  write_le16(header, 32, 2u);
  write_le16(header, 34, 16u);
  std::copy(std::begin(data_tag), std::end(data_tag), header.begin() + 36);
  write_le32(header, 40, data_bytes);

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    throw ExampleError("failed to open output WAV file");
  }
  out.write(header.data(), static_cast<std::streamsize>(header.size()));
  out.write(pcm24.data(), static_cast<std::streamsize>(data_bytes));
  if (!out) {
    throw ExampleError("failed writing WAV audio samples");
  }
}

std::string build_wav_pcm(const std::vector<TurnResult>& turns) {
  std::string out;
  constexpr std::size_t kTurnGapBytes = 350u * 48u;     // 350 ms @ 24 kHz 16-bit mono
  constexpr std::size_t kBetweenTurnBytes = 450u * 48u; // 450 ms @ 24 kHz 16-bit mono
  for (std::size_t i = 0; i < turns.size(); ++i) {
    if (i > 0 && !out.empty()) {
      out.append(kBetweenTurnBytes, '\0');
    }
    if (!turns[i].user_pcm24.empty()) {
      out.append(turns[i].user_pcm24);
      if (!turns[i].model_pcm24.empty()) {
        out.append(kTurnGapBytes, '\0');
      }
    }
    out.append(turns[i].model_pcm24);
  }
  return out;
}

struct TurnTracker {
  bool saw_speech = false;
  int silent_chunks_after_speech = 0;
  std::size_t last_speech_end_bytes = 0;
  std::chrono::steady_clock::time_point last_speech_at{};
};

void handle_live_event(const sp::realtime::Event& ev, TurnResult& turn, TurnTracker& tracker,
                       bool& saw_terminal, bool& muted_ack, bool& unmuted_ack, bool& commentary_ack,
                       std::optional<sp::Usage>& latest_usage) {
  if (const auto* aud = std::get_if<sp::realtime::AudioDelta>(&ev)) {
    if (aud->input) return;
    const double rms = pcm16_rms(aud->pcm);
    if (!tracker.saw_speech) {
      if (rms > 25.0) {
        tracker.saw_speech = true;
      } else {
        return;
      }
    }
    turn.model_pcm24.append(aud->pcm);
    if (rms > 25.0) {
      tracker.silent_chunks_after_speech = 0;
      tracker.last_speech_at = std::chrono::steady_clock::now();
      tracker.last_speech_end_bytes = turn.model_pcm24.size();
    } else {
      ++tracker.silent_chunks_after_speech;
    }
  } else if (const auto* tr = std::get_if<sp::realtime::Transcript>(&ev)) {
    if (tr->input) {
      if (!tr->retract) turn.user_asr += tr->text;
    } else if (!tr->retract) {
      turn.model_transcript += tr->text;
    }
  } else if (const auto* notice = std::get_if<sp::realtime::LiveNotice>(&ev)) {
    if (notice->type == "session.input_audio.muted") muted_ack = true;
    else if (notice->type == "session.input_audio.unmuted") unmuted_ack = true;
    else if (notice->type == "session.commentary.appended") commentary_ack = true;
  } else if (const auto* st = std::get_if<sp::realtime::StatusUpdate>(&ev)) {
    if (st->usage) latest_usage = *st->usage;
    if (st->terminal) saw_terminal = true;
  } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&ev)) {
    throw ExampleError("provider error (vendor_code=" + perr->error.vendor_code +
                       ", type=" + perr->error_type + ")");
  }
}

void print_usage_and_cost(const std::string& requested_model, const std::string& served_model,
                          const sp::Usage& usage) {
  std::cout << "Usage (stage=" << static_cast<int>(usage.stage)
            << ", quality=" << static_cast<int>(usage.quality) << "):";
  for (const auto& [k, v] : usage.extra) {
    std::cout << ' ' << k << '=' << v.value;
  }
  std::cout << '\n';

  const auto catalogue = sp::descriptor::builtin_catalogue();
  const auto relation = (served_model.empty() || served_model == requested_model)
                            ? sp::ServedRelation::Exact
                            : sp::ServedRelation::Listed;
  const auto est = sp::pricing::estimate(
      *catalogue, "openai.chat", "https://api.openai.com",
      sp::ServedModel{requested_model, served_model.empty() ? requested_model : served_model, relation},
      usage);
  if (est.total) {
    const double usd = static_cast<double>(est.total->nano_usd) / 1'000'000'000.0;
    std::cout << "Estimated cost: entry=" << est.entry << ' ' << est.total->nano_usd
              << " nanoUSD ($" << std::fixed << std::setprecision(6) << usd << ")\n";
  } else {
    std::cout << "Estimated cost: unavailable\n";
  }
}

void close_and_wait_terminal(sp::realtime::Session& sess, bool& saw_terminal, bool& muted_ack,
                             bool& unmuted_ack, bool& commentary_ack,
                             std::optional<sp::Usage>& latest_usage) {
  if (saw_terminal || sess.ended()) return;
  (void)sess.send(sp::realtime::Complete{"close_1"});
  TurnResult sink;
  TurnTracker tracker;
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline && !saw_terminal && !sess.ended()) {
    auto ev = sess.next_event(100ms);
    if (!ev) continue;
    handle_live_event(*ev, sink, tracker, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
  }
}

sp::realtime::Setup make_live_setup(const CliArgs& args) {
  sp::realtime::Setup setup;
  setup.endpoint = sp::realtime::Endpoint::OpenAILive;
  setup.live_role = sp::realtime::LiveRole::Primary;
  setup.model = args.model;
  setup.voice = args.voice;
  setup.instructions = "Respond briefly and naturally in one short sentence.";
  setup.input_audio = "audio/pcm;rate=24000";
  setup.output_audio = "audio/pcm;rate=24000";
  return setup;
}

int run_commentary(const CliArgs& args, std::string api_key) {
  const auto descriptor = sp::descriptor::presets::openai_chat();
  sp::transport::Transport tp;
  sp::realtime::Options opts;
  opts.max_duration = 30s;
  opts.idle_keepalive_interval = 100ms;
  opts.idle_keepalive_chunk = 100ms;

  auto opened = sp::realtime::open(tp, descriptor, api_key, make_live_setup(args), opts);
  wipe_string(api_key);
  if (const auto* err = std::get_if<sp::Error>(&opened)) {
    throw ExampleError("realtime::open failed (" + err->reason + ")");
  }
  auto& sess = std::get<sp::realtime::Session>(opened);

  const std::string prompt = args.prompt.empty() ? "Say hello in one short sentence." : args.prompt;
  TurnResult turn;
  turn.user_prompt = prompt;
  TurnTracker tracker;
  bool ready = false;
  bool muted_ack = false;
  bool unmuted_ack = false;
  bool commentary_ack = false;
  bool saw_terminal = false;
  std::string served_model = args.model;
  std::optional<sp::Usage> latest_usage;
  auto deadline = std::chrono::steady_clock::now() + 20s;
  std::optional<std::chrono::steady_clock::time_point> fallback_at;

  while (std::chrono::steady_clock::now() < deadline && !sess.ended() && !saw_terminal) {
    const auto now = std::chrono::steady_clock::now();
    if (tracker.saw_speech && tracker.silent_chunks_after_speech >= 5 &&
        now - tracker.last_speech_at >= 800ms) {
      turn.completed_cleanly = true;
      break;
    }
    if (fallback_at && now >= *fallback_at) {
      break;
    }
    auto ev = sess.next_event(100ms);
    if (!ev) continue;
    if (const auto* r = std::get_if<sp::realtime::Ready>(&*ev)) {
      ready = true;
      if (r->session && r->session->root().get("model").is_string()) {
        served_model = std::string(r->session->root().get("model").as_string());
      }
      if (!sess.send(sp::realtime::InputAudioMute{true, "mute_1"}) ||
          !sess.send(sp::realtime::InputAudioMute{false, "unmute_1"}) ||
          !sess.send(sp::realtime::AppendContext{
              sp::realtime::ContextKind::Commentary, prompt, std::nullopt, "ctx_1"})) {
        const auto err = sess.last_error();
        throw ExampleError("failed sending initial GPT-Live commands" +
                           (err ? " (" + err->reason + ")" : ""));
      }
      fallback_at = std::chrono::steady_clock::now() + 12s;
      continue;
    }
    const bool ack_before = commentary_ack;
    handle_live_event(*ev, turn, tracker, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
    if (!ack_before && commentary_ack) {
      fallback_at = std::chrono::steady_clock::now() + 8s;
    }
  }

  constexpr std::size_t kTailPadBytes = 120u * 48u;
  if (tracker.last_speech_end_bytes > 0) {
    const std::size_t keep = (std::min)(turn.model_pcm24.size(), tracker.last_speech_end_bytes + kTailPadBytes);
    turn.model_pcm24.resize(keep & ~std::size_t{1});
  }

  close_and_wait_terminal(sess, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
  sess.close();
  const auto out = sess.join();

  if (!args.wav_path.empty() && !turn.model_pcm24.empty()) {
    write_wav_24k_mono(args.wav_path, turn.model_pcm24);
  }

  std::cout << "Mode: commentary (model=" << served_model << ")\n";
  std::cout << "Acks: ready=" << ready << " muted=" << muted_ack << " unmuted=" << unmuted_ack
            << " commentary=" << commentary_ack << " closed=" << saw_terminal << '\n';
  std::cout << "Prompt:     " << turn.user_prompt << '\n';
  std::cout << "Transcript: " << turn.model_transcript << '\n';
  std::cout << "Audio:      model24k=" << turn.model_pcm24.size() << " bytes\n";
  if (!args.wav_path.empty() && !turn.model_pcm24.empty()) {
    const double sec = static_cast<double>(turn.model_pcm24.size()) / 48000.0;
    std::cout << "WAV saved:  " << args.wav_path << " (" << (44u + turn.model_pcm24.size())
              << " bytes, " << std::fixed << std::setprecision(2) << sec << " s, 24 kHz 16-bit mono)\n";
  }
  std::cout << "Outcome:    clean=" << out.clean << " close_code=" << out.close_code
            << " media_dropped=" << out.media_dropped << '\n';
  if (out.error) {
    std::cout << "Error:      " << out.error->reason << '\n';
  }
  if (latest_usage) {
    print_usage_and_cost(args.model, served_model, *latest_usage);
  }
  return (!ready || !saw_terminal || out.error.has_value() || out.media_dropped != 0) ? 1 : 0;
}

TurnResult run_duplex_turn(sp::realtime::Session& sess, const std::string& prompt,
                           const std::string& pcm24, bool& saw_terminal, bool& muted_ack,
                           bool& unmuted_ack, bool& commentary_ack,
                           std::optional<sp::Usage>& latest_usage) {
  TurnResult turn;
  turn.user_prompt = prompt;
  turn.user_pcm24 = pcm24;
  TurnTracker tracker;

  constexpr std::size_t kChunkBytes = 4800; // 100 ms @ 24 kHz 16-bit mono
  constexpr auto kChunkPace = 100ms;

  auto pace_and_drain = [&](std::chrono::steady_clock::time_point until) {
    while (std::chrono::steady_clock::now() < until && !sess.ended() && !saw_terminal) {
      const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
          until - std::chrono::steady_clock::now());
      auto ev = sess.next_event(remain > 0ms ? remain : 1ms);
      if (ev) {
        handle_live_event(*ev, turn, tracker, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
      }
    }
  };

  for (std::size_t off = 0; off < pcm24.size(); off += kChunkBytes) {
    if (sess.ended() || saw_terminal) break;
    const auto chunk_until = std::chrono::steady_clock::now() + kChunkPace;
    auto chunk = pcm24.substr(off, (std::min)(kChunkBytes, pcm24.size() - off));
    if (!sess.send(sp::realtime::Audio{std::move(chunk)})) {
      throw ExampleError("failed sending 24 kHz audio chunk to GPT-Live session");
    }
    pace_and_drain(chunk_until);
  }

  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (std::chrono::steady_clock::now() < deadline && !sess.ended() && !saw_terminal) {
    const auto now = std::chrono::steady_clock::now();
    if (tracker.saw_speech &&
        ((tracker.silent_chunks_after_speech >= 5 && now - tracker.last_speech_at >= 800ms) ||
         (now - tracker.last_speech_at >= 7s))) {
      turn.completed_cleanly = true;
      break;
    }
    auto ev = sess.next_event(50ms);
    if (ev) {
      handle_live_event(*ev, turn, tracker, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
    }
  }

  constexpr std::size_t kTailPadBytes = 120u * 48u;
  if (tracker.last_speech_end_bytes > 0) {
    const std::size_t keep = (std::min)(turn.model_pcm24.size(), tracker.last_speech_end_bytes + kTailPadBytes);
    turn.model_pcm24.resize(keep & ~std::size_t{1});
  }
  return turn;
}

int run_duplex(const CliArgs& args, std::string api_key) {
  const auto descriptor = sp::descriptor::presets::openai_chat();
  std::vector<std::string> prompts;
  if (!args.prompt.empty()) {
    prompts.push_back(args.prompt);
  } else {
    prompts = {"What is the capital of Japan?", "What is one famous dish to try in Tokyo?"};
  }

  std::vector<std::pair<std::string, std::string>> prepared;
  {
    sp::runtime::Client tts_client(descriptor, api_key);
    for (const auto& p : prompts) {
      prepared.emplace_back(p, synthesize_pcm24(tts_client, p));
    }
  }

  sp::transport::Transport tp;
  sp::realtime::Options opts;
  opts.max_duration = 60s;
  opts.idle_keepalive_interval = 100ms;
  opts.idle_keepalive_chunk = 100ms;

  auto opened = sp::realtime::open(tp, descriptor, api_key, make_live_setup(args), opts);
  wipe_string(api_key);
  if (const auto* err = std::get_if<sp::Error>(&opened)) {
    throw ExampleError("realtime::open failed (" + err->reason + ")");
  }
  auto& sess = std::get<sp::realtime::Session>(opened);

  bool ready = false;
  bool muted_ack = false;
  bool unmuted_ack = false;
  bool commentary_ack = false;
  bool saw_terminal = false;
  std::string served_model = args.model;
  std::optional<sp::Usage> latest_usage;

  const auto ready_deadline = std::chrono::steady_clock::now() + 15s;
  while (std::chrono::steady_clock::now() < ready_deadline && !ready && !sess.ended()) {
    auto ev = sess.next_event(200ms);
    if (!ev) continue;
    if (const auto* r = std::get_if<sp::realtime::Ready>(&*ev)) {
      ready = true;
      if (r->session && r->session->root().get("model").is_string()) {
        served_model = std::string(r->session->root().get("model").as_string());
      }
    } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&*ev)) {
      throw ExampleError("provider error before Ready (vendor_code=" + perr->error.vendor_code + ")");
    }
  }
  if (!ready) {
    sess.cancel();
    (void)sess.join();
    throw ExampleError("timed out waiting for session.started");
  }

  std::vector<TurnResult> turns;
  for (std::size_t i = 0; i < prepared.size() && !sess.ended() && !saw_terminal; ++i) {
    if (i > 0) {
      TurnResult sink;
      TurnTracker tracker;
      const auto drain_until = std::chrono::steady_clock::now() + 600ms;
      while (std::chrono::steady_clock::now() < drain_until && !sess.ended() && !saw_terminal) {
        auto ev = sess.next_event(30ms);
        if (ev) {
          handle_live_event(*ev, sink, tracker, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
        }
      }
    }
    turns.push_back(run_duplex_turn(sess, prepared[i].first, prepared[i].second,
                                    saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage));
  }

  close_and_wait_terminal(sess, saw_terminal, muted_ack, unmuted_ack, commentary_ack, latest_usage);
  sess.close();
  const auto out = sess.join();

  std::string wav_pcm;
  if (!args.wav_path.empty()) {
    wav_pcm = build_wav_pcm(turns);
    if (!wav_pcm.empty()) {
      write_wav_24k_mono(args.wav_path, wav_pcm);
    }
  }

  std::cout << "Mode: duplex (model=" << served_model << ")\n";
  for (std::size_t i = 0; i < turns.size(); ++i) {
    std::cout << "\n[Turn " << (i + 1) << "]\n";
    std::cout << "  User prompt: " << turns[i].user_prompt << '\n';
    if (!turns[i].user_asr.empty()) {
      std::cout << "  User ASR:    " << turns[i].user_asr << '\n';
    }
    std::cout << "  GPT-Live:    " << turns[i].model_transcript << '\n';
    std::cout << "  Audio bytes: user24k=" << turns[i].user_pcm24.size()
              << " model24k=" << turns[i].model_pcm24.size() << '\n';
  }
  std::cout << "\nOutcome: closed=" << saw_terminal << " clean=" << out.clean
            << " close_code=" << out.close_code << " media_dropped=" << out.media_dropped << '\n';
  if (out.error) {
    std::cout << "Error:   " << out.error->reason << '\n';
  }
  if (!args.wav_path.empty() && !wav_pcm.empty()) {
    const double sec = static_cast<double>(wav_pcm.size()) / 48000.0;
    std::cout << "WAV saved: " << args.wav_path << " (" << (44u + wav_pcm.size()) << " bytes, "
              << std::fixed << std::setprecision(2) << sec << " s, 24 kHz 16-bit mono)\n";
  }
  if (latest_usage) {
    print_usage_and_cost(args.model, served_model, *latest_usage);
  }
  return (!saw_terminal || out.error.has_value() || out.media_dropped != 0) ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
  try {
    const CliArgs args = parse_args(argc, argv);
    std::string api_key = load_api_key(args.dotenv_path, args.openai_key_name);
    if (args.mode == "commentary") {
      return run_commentary(args, std::move(api_key));
    }
    return run_duplex(args, std::move(api_key));
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
