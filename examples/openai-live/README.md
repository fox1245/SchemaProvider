# OpenAI GPT-Live Example

`examples/openai-live` is a standalone C++20 consumer of the installed SchemaProvider SDK (`SchemaProvider::runtime` and `SchemaProvider::transport`) demonstrating OpenAI GPT-Live full-duplex WebSocket sessions (`/v1/live/sessions`, `sp::realtime::Endpoint::OpenAILive`, `sp::realtime::LiveRole::Primary`) in two modes:

1. **`commentary`** (`gpt-live-1.2`, single-key quickstart): opens a live session with `audio/pcm;rate=24000` and zero-PCM keepalives (`idle_keepalive_interval`), sends `InputAudioMute` (mute and unmute) and `AppendContext` (`session.commentary.append`), records the spoken 24 kHz mono PCM16LE reply and live transcript, closes cleanly with `Complete` (`session.close`), and prices the cumulative duration via `sp::pricing::estimate`.
2. **`duplex`** (`gpt-live-1.2`, multi-turn spoken dialogue): synthesizes 24 kHz mono PCM user turns with `sp::speech::Request` (`gpt-4o-mini-tts`, `voice: "alloy"`, `format: "pcm"`), streams 100 ms chunks directly at 24 kHz (no resampling required), captures user ASR (`Transcript{input=true}`), model speech (`AudioDelta`), and model transcript (`Transcript{input=false}`), closes with `session.close`, and prints cumulative usage and cost estimate.

## Prerequisites and privacy notes

- Install SchemaProvider first using the [repository build recipe](../../README.md#install-and-use-the-unstable-c-sdk) and set `SDK_PREFIX` to that prefix.
- Keep API credentials in a local dotenv file outside version control (for example `examples/local.env`; `*.env` is ignored in `examples/.gitignore`). The example loads the named key via `cppdotenv::dotenv_values` without modifying the process environment and wipes the local key buffer right after opening the session.
- Live speaker/microphone I/O, acoustic echo cancellation (AEC), and WebRTC peer transport belong to the caller application outside SchemaProvider.

## Build

```sh
cmake -S examples/openai-live -B build-openai-live \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build build-openai-live
```

Offline builds can set `-DFETCHCONTENT_SOURCE_DIR_CPPDOTENV=/path/to/cppdotenv` to reuse a pinned `cppdotenv` checkout.

## Run

```sh
# Lightweight commentary check (mute/unmute + session.commentary.append -> spoken reply)
./build-openai-live/sp_openai_live commentary examples/local.env OPENAI_API_KEY \
  --prompt "Say hello in one short sentence." --wav reply.wav

# Spoken 2-turn full-duplex conversation (TTS -> 24 kHz PCM uplink -> GPT-Live reply)
./build-openai-live/sp_openai_live duplex examples/local.env OPENAI_API_KEY \
  --wav conversation.wav
```

Optional flags: `--model <name>` (default `gpt-live-1.2`), `--voice <name>` (default `marin`), `--prompt <text>` (single-turn override in `duplex`), `--wav <out.wav>`.
