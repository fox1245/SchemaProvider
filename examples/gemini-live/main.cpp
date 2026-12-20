#include <codecs/auth_tokens.h>
#include <codecs/interactions_request.h>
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
#include <sstream>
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
  std::string gemini_key_name;
  std::string openai_key_name;
  std::string wav_path;
  std::string prompt;
  std::string voice = "Puck";
};

struct TurnResult {
  std::string user_prompt;
  std::string user_pcm24;
  std::string user_asr;
  std::string model_pcm24;
  std::string model_transcript;
  bool completed_cleanly = false;
  std::optional<sp::Usage> usage;
};

void print_usage_banner() {
  std::cerr << "Usage: sp_gemini_live <mode> <dotenv-path> <gemini-key-name> "
               "[--converse <openai-key-name>] [--wav <out.wav>] "
               "[--prompt <text>] [--voice <name>]\n"
               "Modes: duplex | duplex-direct | live\n";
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
  args.gemini_key_name = argv[3];
  if (args.mode != "duplex" && args.mode != "duplex-direct" && args.mode != "live") {
    throw ExampleError("unknown mode; expected duplex, duplex-direct, or live");
  }

  for (int i = 4; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    auto next_val = [&](const char* name) -> std::string {
      if (i + 1 >= argc || !argv[i + 1] || !*argv[i + 1]) {
        throw ExampleError(std::string("missing value for ") + name);
      }
      return argv[++i];
    };
    if (flag == "--converse") {
      args.openai_key_name = next_val("--converse");
    } else if (flag == "--wav") {
      args.wav_path = next_val("--wav");
    } else if (flag == "--prompt") {
      args.prompt = next_val("--prompt");
    } else if (flag == "--voice") {
      args.voice = next_val("--voice");
    } else {
      throw ExampleError("unknown flag");
    }
  }

  if ((args.mode == "duplex" || args.mode == "duplex-direct") && args.openai_key_name.empty()) {
    throw ExampleError("--converse <openai-key-name> is required for duplex audio streaming modes");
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

std::string downsample_24k_to_16k(std::string_view pcm24) {
  const std::size_t aligned_bytes = pcm24.size() & ~std::size_t{1};
  const std::size_t n24 = aligned_bytes / 2;
  if (n24 < 2) return {};
  auto sample = [&](std::size_t idx) -> double {
    const auto b0 = static_cast<std::uint8_t>(pcm24[2 * idx]);
    const auto b1 = static_cast<std::uint8_t>(pcm24[2 * idx + 1]);
    return static_cast<double>(
        static_cast<std::int16_t>(static_cast<std::uint16_t>(b0) | (static_cast<std::uint16_t>(b1) << 8)));
  };
  const std::size_t n16 = (n24 * 2) / 3;
  std::string out(n16 * 2, '\0');
  for (std::size_t i = 0; i < n16; ++i) {
    const double pos = (static_cast<double>(i) * 3.0) / 2.0;
    const auto lo = static_cast<std::size_t>(pos);
    const auto hi = (std::min)(lo + 1, n24 - 1);
    const double frac = pos - static_cast<double>(lo);
    const double val = sample(lo) * (1.0 - frac) + sample(hi) * frac;
    const auto clamped = static_cast<std::int16_t>((std::max)(-32768.0, (std::min)(32767.0, val)));
    const auto u16 = static_cast<std::uint16_t>(clamped);
    out[2 * i] = static_cast<char>(u16 & 0xffu);
    out[2 * i + 1] = static_cast<char>((u16 >> 8) & 0xffu);
  }
  return out;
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
  const std::size_t lead = 4u * kWin;  // 80 ms leading pad
  const std::size_t tail = 5u * kWin;  // 100 ms trailing pad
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
  bool model_transcript_done = false;
  int silent_chunks_after_speech = 0;
  std::size_t last_speech_end_bytes = 0;
  std::chrono::steady_clock::time_point last_speech_at{};
  std::optional<std::chrono::steady_clock::time_point> transcript_done_at;
};

void handle_duplex_event(const sp::realtime::Event& ev, TurnResult& turn, TurnTracker& tracker,
                         bool& saw_terminal, std::optional<sp::Usage>& latest_usage) {
  if (const auto* aud = std::get_if<sp::realtime::AudioDelta>(&ev)) {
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
      if (tr->done && (tracker.saw_speech || !turn.model_transcript.empty())) {
        tracker.model_transcript_done = true;
        if (!tracker.transcript_done_at) {
          tracker.transcript_done_at = std::chrono::steady_clock::now();
        }
      }
    }
  } else if (std::holds_alternative<sp::realtime::TurnAborted>(ev)) {
    turn.model_pcm24.clear();
    turn.model_transcript.clear();
    tracker = TurnTracker{};
  } else if (const auto* st = std::get_if<sp::realtime::StatusUpdate>(&ev)) {
    if (st->usage) latest_usage = st->usage;
    if (st->terminal) saw_terminal = true;
  } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&ev)) {
    throw ExampleError("provider error during live session: " + perr->error.vendor_code + " (" +
                       perr->error.reason + ")");
  }
}

TurnResult run_duplex_turn(sp::realtime::Session& sess, std::string user_prompt,
                           std::string user_pcm24, bool& saw_terminal,
                           std::optional<sp::Usage>& latest_usage) {
  TurnResult turn;
  turn.user_prompt = std::move(user_prompt);
  turn.user_pcm24 = std::move(user_pcm24);
  TurnTracker tracker;

  const std::string pcm16 = downsample_24k_to_16k(turn.user_pcm24);
  if (pcm16.empty()) {
    throw ExampleError("downsampled 16 kHz PCM prompt is empty");
  }

  constexpr std::size_t kChunkBytes = 3200; // 100 ms @ 16 kHz 16-bit LE mono
  constexpr auto kChunkPace = 95ms;

  auto pace_and_drain = [&](std::chrono::steady_clock::time_point until) {
    while (std::chrono::steady_clock::now() < until && !sess.ended() && !saw_terminal) {
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
          until - std::chrono::steady_clock::now());
      if (rem <= 0ms) break;
      auto ev = sess.next_event((std::min)(rem, 25ms));
      if (ev) handle_duplex_event(*ev, turn, tracker, saw_terminal, latest_usage);
    }
  };

  for (std::size_t off = 0; off < pcm16.size(); off += kChunkBytes) {
    if (sess.ended() || saw_terminal) break;
    const auto chunk_until = std::chrono::steady_clock::now() + kChunkPace;
    auto chunk = pcm16.substr(off, (std::min)(kChunkBytes, pcm16.size() - off));
    if (!sess.send(sp::realtime::Audio{std::move(chunk)})) {
      throw ExampleError("failed sending audio chunk to live session");
    }
    pace_and_drain(chunk_until);
  }

  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < deadline && !sess.ended() && !saw_terminal) {
    const auto now = std::chrono::steady_clock::now();
    if (tracker.saw_speech) {
      const bool transcript_settled =
          tracker.model_transcript_done && tracker.transcript_done_at &&
          (now - *tracker.transcript_done_at >= 200ms) &&
          (now - tracker.last_speech_at >= 800ms) &&
          tracker.silent_chunks_after_speech >= 5;
      const bool quiet_fallback = (now - tracker.last_speech_at) >= 7s;
      if (transcript_settled || quiet_fallback) {
        turn.completed_cleanly = true;
        break;
      }
    }
    auto ev = sess.next_event(50ms);
    if (ev) handle_duplex_event(*ev, turn, tracker, saw_terminal, latest_usage);
  }

  // Trim trailing continuous silence beyond ~120 ms (5760 bytes @ 24 kHz 16-bit mono)
  constexpr std::size_t kTailPadBytes = 120u * 48u;
  if (tracker.last_speech_end_bytes > 0) {
    const std::size_t keep = (std::min)(turn.model_pcm24.size(), tracker.last_speech_end_bytes + kTailPadBytes);
    turn.model_pcm24.resize(keep & ~std::size_t{1});
  }

  if (!turn.completed_cleanly && tracker.saw_speech) {
    turn.completed_cleanly = true;
  }
  if (turn.model_pcm24.empty()) {
    throw ExampleError("model produced zero non-silent output audio frames for turn");
  }
  return turn;
}

void print_usage_and_cost(const char* family, const std::string& model, const sp::Usage& usage) {
  std::cout << "Usage (stage=" << static_cast<int>(usage.stage) << "):";
  if (usage.input_total) std::cout << " in=" << usage.input_total->value;
  if (usage.output_total) std::cout << " out=" << usage.output_total->value;
  if (usage.total) std::cout << " total=" << usage.total->value;
  for (const auto& [k, v] : usage.extra) {
    std::cout << ' ' << k << '=' << v.value;
  }
  std::cout << '\n';

  const auto catalogue = sp::descriptor::builtin_catalogue();
  const auto est = sp::pricing::estimate(
      *catalogue, family, "https://generativelanguage.googleapis.com",
      sp::ServedModel{model, model, sp::ServedRelation::Exact}, usage);
  if (est.total) {
    const double usd = static_cast<double>(est.total->nano_usd) / 1'000'000'000.0;
    std::cout << "Estimated cost: " << est.total->nano_usd << " nanoUSD ($" << std::fixed
              << std::setprecision(6) << usd << ")\n";
  } else {
    std::cout << "Estimated cost: unavailable\n";
  }
}

void print_summary(std::string_view mode, std::string_view token_sha256_prefix,
                   const std::vector<TurnResult>& turns, const sp::realtime::Outcome& out,
                   const std::string& wav_path, std::size_t wav_pcm_bytes,
                   const char* pricing_family, const std::string& model,
                   const std::optional<sp::Usage>& usage) {
  std::cout << "Mode: " << mode << '\n';
  if (!token_sha256_prefix.empty()) {
    std::cout << "Ephemeral auth_token SHA-256 prefix: " << token_sha256_prefix << "...\n";
  }
  for (std::size_t i = 0; i < turns.size(); ++i) {
    std::cout << "\n[Turn " << (i + 1) << "]\n";
    std::cout << "  User prompt: " << turns[i].user_prompt << '\n';
    if (!turns[i].user_asr.empty()) {
      std::cout << "  User ASR:    " << turns[i].user_asr << '\n';
    }
    std::cout << "  Gemini:      " << turns[i].model_transcript << '\n';
    std::cout << "  Audio bytes: user24k=" << turns[i].user_pcm24.size()
              << " model24k=" << turns[i].model_pcm24.size() << '\n';
  }
  std::cout << "\nSession outcome: clean=" << out.clean << " close_code=" << out.close_code
            << " reconnect_required=" << out.reconnect_required
            << " media_dropped=" << out.media_dropped << " video_dropped=" << out.video_dropped
            << '\n';
  if (!wav_path.empty()) {
    const double sec = static_cast<double>(wav_pcm_bytes) / 48000.0;
    std::cout << "WAV saved: " << wav_path << " (" << (44u + wav_pcm_bytes) << " bytes, "
              << std::fixed << std::setprecision(2) << sec << " s, 24 kHz 16-bit mono)\n";
  }
  if (usage) {
    print_usage_and_cost(pricing_family, model, *usage);
  } else {
    std::cout << "Usage: unavailable\n";
  }
}

int run_duplex(const CliArgs& args, const std::string& gemini_key, const std::string& openai_key) {
  const std::string instructions =
      "You are a concise, friendly voice assistant. Answer every question in one complete, "
      "natural English sentence.";
  const auto descriptor = sp::descriptor::presets::google_interactions();
  sp::transport::Transport tp;

  std::optional<sp::runtime::Client> rest_client;
  std::string interaction_id;
  std::string auth_token;
  std::string auth_token_sha256;
  std::string token_hash_prefix;

  sp::realtime::Setup setup;
  if (args.mode == "duplex") {
    rest_client.emplace(descriptor, gemini_key);
    auto req = sp::interactions::Request::live("gemini-live-duplex-1", instructions, false);
    auto create_res = rest_client->complete(req, default_run_options());
    if (const auto* fail = sp::as_failure(*create_res)) {
      throw ExampleError("interactions live create failed (http=" +
                         std::to_string(fail->error.http_status) + ", reason=" +
                         fail->error.reason + ")");
    }
    const auto* comp = sp::as_completion(*create_res);
    if (!comp || comp->messages.empty() || comp->messages.front().id.empty() ||
        comp->stop.kind != sp::StopKind::Pending) {
      throw ExampleError("unexpected REST live interaction response");
    }
    interaction_id = comp->messages.front().id;

    auto tok_out = rest_client->complete(sp::auth_tokens::Create{interaction_id}, default_run_options());
    if (const auto* fail = std::get_if<sp::Failure>(&tok_out)) {
      throw ExampleError("auth_tokens::Create failed (http=" +
                         std::to_string(fail->error.http_status) + ", reason=" +
                         fail->error.reason + ")");
    }
    const auto& tok = std::get<sp::auth_tokens::Token>(tok_out);
    if (!tok.auth_token.starts_with("auth_tokens/") || tok.token_sha256.size() != 64) {
      throw ExampleError("unexpected auth_token format or digest");
    }
    for (const auto& rw : tok.raw_events) {
      if (rw.payload && rw.payload->root().dump().find(tok.auth_token) != std::string::npos) {
        throw ExampleError("raw auth_token leaked into RawWire");
      }
    }
    auth_token = tok.auth_token;
    auth_token_sha256 = tok.token_sha256;
    token_hash_prefix = auth_token_sha256.substr(0, 12);
    setup.interaction_id = interaction_id;
  } else {
    setup.model = "gemini-live-duplex-1";
    setup.voice = args.voice;
    setup.store = false;
    setup.instructions = instructions;
  }

  sp::runtime::Client tts_client(sp::descriptor::presets::openai_chat(), openai_key);
  std::vector<std::string> prompts;
  if (!args.prompt.empty()) {
    prompts.push_back(args.prompt);
  } else {
    prompts.push_back("What is the capital of Japan?");
    prompts.push_back("What is one famous dish to try in Tokyo?");
  }

  std::vector<std::pair<std::string, std::string>> prepared_turns;
  prepared_turns.reserve(prompts.size());
  for (const auto& p : prompts) {
    prepared_turns.emplace_back(p, synthesize_pcm24(tts_client, p));
  }

  sp::realtime::Options rt_opts;
  rt_opts.max_duration = 90s;
  rt_opts.idle_keepalive_interval = 100ms;
  rt_opts.idle_keepalive_chunk = 100ms;
  const std::string& ws_credential = args.mode == "duplex" ? auth_token : gemini_key;
  auto opened = sp::realtime::open(tp, descriptor, ws_credential, setup, rt_opts);
  if (const auto* err = std::get_if<sp::Error>(&opened)) {
    throw ExampleError("realtime::open failed (" + err->reason + ")");
  }
  auto& sess = std::get<sp::realtime::Session>(opened);

  bool ready = false;
  const auto ready_deadline = std::chrono::steady_clock::now() + 20s;
  while (std::chrono::steady_clock::now() < ready_deadline && !ready && !sess.ended()) {
    auto ev = sess.next_event(250ms);
    if (!ev) continue;
    if (std::holds_alternative<sp::realtime::Ready>(*ev)) {
      ready = true;
    } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&*ev)) {
      throw ExampleError("provider error before Ready: " + perr->error.vendor_code);
    }
  }
  if (!ready) {
    sess.close();
    (void)sess.join();
    throw ExampleError("session closed or timed out before Ready");
  }

  std::vector<TurnResult> turns;
  bool saw_terminal = false;
  std::optional<sp::Usage> latest_usage;
  for (std::size_t i = 0; i < prepared_turns.size(); ++i) {
    if (i > 0) {
      const auto drain_until = std::chrono::steady_clock::now() + 600ms;
      while (std::chrono::steady_clock::now() < drain_until && !sess.ended() && !saw_terminal) {
        auto ev = sess.next_event(30ms);
        if (!ev) continue;
        if (const auto* st = std::get_if<sp::realtime::StatusUpdate>(&*ev)) {
          if (st->usage) latest_usage = st->usage;
          if (st->terminal) saw_terminal = true;
        } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&*ev)) {
          throw ExampleError("provider error between turns: " + perr->error.vendor_code);
        }
      }
    }
    turns.push_back(run_duplex_turn(sess, prepared_turns[i].first, prepared_turns[i].second,
                                    saw_terminal, latest_usage));
  }

  if (!saw_terminal && !sess.ended()) {
    (void)sess.send(sp::realtime::Complete{});
    const auto term_deadline = std::chrono::steady_clock::now() + 15s;
    while (std::chrono::steady_clock::now() < term_deadline && !saw_terminal && !sess.ended()) {
      auto ev = sess.next_event(250ms);
      if (!ev) continue;
      if (const auto* st = std::get_if<sp::realtime::StatusUpdate>(&*ev)) {
        if (st->usage) latest_usage = st->usage;
        if (st->terminal) saw_terminal = true;
      } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&*ev)) {
        throw ExampleError("provider error after Complete: " + perr->error.vendor_code);
      }
    }
  }

  sess.close();
  const auto out = sess.join();

  if (args.mode == "duplex") {
    auto del_out = rest_client->complete(sp::auth_tokens::Delete{interaction_id, auth_token},
                                         default_run_options());
    if (const auto* fail = std::get_if<sp::Failure>(&del_out)) {
      throw ExampleError("auth_tokens::Delete failed (http=" +
                         std::to_string(fail->error.http_status) + ", reason=" +
                         fail->error.reason + ")");
    }
    const auto& del = std::get<sp::auth_tokens::Deleted>(del_out);
    if (del.token_sha256 != auth_token_sha256) {
      throw ExampleError("revoked auth_token SHA-256 mismatch");
    }
  }

  std::string wav_pcm;
  if (!args.wav_path.empty()) {
    wav_pcm = build_wav_pcm(turns);
    write_wav_24k_mono(args.wav_path, wav_pcm);
  }

  print_summary(args.mode, token_hash_prefix, turns, out, args.wav_path, wav_pcm.size(),
                "google.interactions", "gemini-live-duplex-1", latest_usage);
  return (!out.clean || out.media_dropped != 0 || !saw_terminal) ? 1 : 0;
}

int run_live_generate(const CliArgs& args, const std::string& gemini_key) {
  const auto descriptor = sp::descriptor::presets::google_generate();
  sp::transport::Transport tp;

  sp::realtime::Setup setup;
  setup.model = "gemini-live-1";
  setup.voice = args.voice;
  setup.output = {sp::realtime::Modality::Audio};
  setup.output_transcription = true;
  setup.instructions = "Answer concisely in one short English sentence.";

  sp::realtime::Options rt_opts;
  rt_opts.max_duration = 45s;
  auto opened = sp::realtime::open(tp, descriptor, gemini_key, setup, rt_opts);
  if (const auto* err = std::get_if<sp::Error>(&opened)) {
    throw ExampleError("realtime::open failed (" + err->reason + ")");
  }
  auto& sess = std::get<sp::realtime::Session>(opened);

  const std::string prompt = args.prompt.empty()
                                 ? "Hello! In one short sentence, what is the capital of Japan?"
                                 : args.prompt;
  TurnResult turn;
  turn.user_prompt = prompt;
  bool ready = false;
  bool committed = false;
  const auto deadline = std::chrono::steady_clock::now() + 25s;
  while (std::chrono::steady_clock::now() < deadline && !committed && !sess.ended()) {
    auto ev = sess.next_event(300ms);
    if (!ev) continue;
    if (std::holds_alternative<sp::realtime::Ready>(*ev)) {
      ready = true;
      if (!sess.send(sp::realtime::Text{prompt})) {
        throw ExampleError("failed sending Text prompt");
      }
    } else if (const auto* aud = std::get_if<sp::realtime::AudioDelta>(&*ev)) {
      turn.model_pcm24.append(aud->pcm);
    } else if (const auto* tr = std::get_if<sp::realtime::Transcript>(&*ev)) {
      if (!tr->input && !tr->retract) turn.model_transcript += tr->text;
    } else if (const auto* tc = std::get_if<sp::realtime::TurnCommitted>(&*ev)) {
      committed = true;
      turn.completed_cleanly = true;
      turn.usage = tc->turn.usage;
    } else if (const auto* perr = std::get_if<sp::realtime::ProviderError>(&*ev)) {
      throw ExampleError("provider error during live session: " + perr->error.vendor_code);
    }
  }

  sess.close();
  const auto out = sess.join();
  if (!ready || !committed || turn.model_pcm24.empty()) {
    throw ExampleError("gemini-live-1 session did not complete a turn");
  }

  if (!args.wav_path.empty()) {
    write_wav_24k_mono(args.wav_path, turn.model_pcm24);
  }
  std::vector<TurnResult> turns;
  std::size_t wav_bytes = turn.model_pcm24.size();
  turns.push_back(std::move(turn));
  print_summary("live", "", turns, out, args.wav_path, wav_bytes, "google.generate",
                "gemini-live-1", turns.front().usage);
  return out.clean ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    sp::runtime::require_interface_contract(sp::EXPECTED_INTERFACE_REVISION,
                                            sp::capability::RequiredProvider);
    const auto args = parse_args(argc, argv);
    const std::string gemini_key = load_api_key(args.dotenv_path, args.gemini_key_name);
    if (args.mode == "live") {
      return run_live_generate(args, gemini_key);
    }
    const std::string openai_key = load_api_key(args.dotenv_path, args.openai_key_name);
    return run_duplex(args, gemini_key, openai_key);
  } catch (const ExampleError& err) {
    std::cerr << "error: " << err.what() << '\n';
  } catch (const sp::descriptor::ConfigError&) {
    std::cerr << "error: SDK client configuration rejected\n";
  } catch (const sp::runtime::InterfaceContractError&) {
    std::cerr << "error: incompatible SDK interface\n";
  } catch (const std::invalid_argument&) {
    std::cerr << "error: preset descriptor rejected\n";
  } catch (const std::exception&) {
    std::cerr << "error: unexpected client failure; diagnostics withheld\n";
  } catch (...) {
    std::cerr << "error: unknown client failure; diagnostics withheld\n";
  }
  return 1;
}
