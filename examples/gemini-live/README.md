# Gemini Live & Live Interactions Example

`examples/gemini-live` is a standalone C++20 consumer of the installed SchemaProvider SDK (`SchemaProvider::runtime` and `SchemaProvider::transport`) demonstrating real-time bidirectional voice sessions over WebSocket in three modes:

1. **`duplex`** (`gemini-live-duplex-1`, 2-step ephemeral flow): creates a live session via REST (`sp::interactions::Request::live`), mints a short-lived `auth_tokens/...` credential via `sp::auth_tokens::Create` (retaining only its SHA-256 digest in `RawWire`), opens a `sp::realtime::Session` via `interaction.connect`, streams 16 kHz mono PCM speech with continuous zero-PCM keepalives (`idle_keepalive_interval`), records 24 kHz mono PCM replies + live transcripts, closes via `interaction.complete`, prices cumulative duration + token usage via `sp::pricing::estimate`, and revokes the ephemeral credential via `sp::auth_tokens::Delete`.
2. **`duplex-direct`** (`gemini-live-duplex-1`, 1-step WebSocket flow): opens the full-duplex WebSocket session directly with `interaction.create` using the API key.
3. **`live`** (`gemini-live-1`, `BidiGenerateContent` flow): connects via `sp::descriptor::presets::google_generate()`, sends a discrete text prompt, and receives 24 kHz PCM audio and output transcription.

## Prerequisites and privacy notes

- Install SchemaProvider first using the [repository build recipe](../../README.md#install-and-use-the-unstable-c-sdk) and set `SDK_PREFIX` to that prefix.
- Keep API credentials in a local dotenv file outside version control (for example `examples/local.env`; `*.env` is ignored in `examples/.gitignore`).
- Because `gemini-live-duplex-1` accepts continuous audio/video streams rather than discrete text turns, `duplex` and `duplex-direct` use `--converse <openai-key-name>` to synthesize spoken 24 kHz PCM prompts via OpenAI (`sp::speech::Request` with `gpt-4o-mini-tts`) and downsample them to 16 kHz for uplink streaming. Live speaker/microphone I/O, acoustic echo cancellation (AEC), and camera/screen encoding belong to the caller application outside SchemaProvider.

## Build

```sh
cmake -S examples/gemini-live -B build-gemini-live \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$SDK_PREFIX"
cmake --build build-gemini-live
```

Offline builds can set `-DFETCHCONTENT_SOURCE_DIR_CPPDOTENV=/path/to/cppdotenv` to reuse a pinned `cppdotenv` checkout.

## Run

```sh
# 2-step Live Interactions duplex flow (REST + ephemeral auth_token + WS + revoke)
./build-gemini-live/sp_gemini_live duplex examples/local.env GEMINI_API_KEY \
  --converse OPENAI_API_KEY --wav examples/gemini-live/sample_conversation.wav

# 1-step Live Interactions duplex flow (WebSocket interaction.create)
./build-gemini-live/sp_gemini_live duplex-direct examples/local.env GEMINI_API_KEY \
  --converse OPENAI_API_KEY

# Legacy BidiGenerateContent live flow (text prompt -> spoken 24 kHz PCM reply)
./build-gemini-live/sp_gemini_live live examples/local.env GEMINI_API_KEY \
  --prompt "In one short sentence, what is the capital of Japan?"
```

Optional flags: `--wav <out.wav>`, `--prompt <text>` (single-turn override), `--voice <name>` (default `Puck`, used by `duplex-direct` and `live`).

## Recorded sample conversation

[sample_conversation.wav](sample_conversation.wav) (`938,444` bytes, `19.55 s`, RIFF PCM 16-bit mono `24000 Hz`) is an unedited live recording from the `duplex` command above (`clean=1`, `close_code=1000`, `media_dropped=0`, `video_dropped=0`), stitching the 24 kHz user prompts and Gemini voice replies with `350 ms` / `450 ms` conversational pauses:

- **Turn 1 — User:** `"What is the capital of Japan?"` (ASR: `"What is the capital of Japan?"`)
- **Turn 1 — Gemini:** `"The capital of Japan is Tokyo. Yeah, Tokyo is the capital of Japan."` (`232,320` bytes = `4.84 s`)
- **Turn 2 — User:** `"What is one famous dish to try in Tokyo?"` (ASR: `"What is one famous dish to try in Tokyo?"`)
- **Turn 2 — Gemini:** `"You definitely have to try some fresh sushi or sashimi while you're there. Specifically, fresh Edomae sushi, since that style actually originated right in the city."` (`430,080` bytes = `8.96 s`)
- **Reported cumulative usage (`stage=2`):** `in=3257`, `out=259`, `total=3516`, `input_tokens_by_modality.text=3257`, `output_tokens_by_modality.text=30`, `total_audio_seconds=24`, `total_output_tokens=30`, `total_tool_use_tokens=0`
- **Catalogue estimate (`sp::pricing::estimate`):** `42,828,000 nanoUSD` (`$0.042828`)
