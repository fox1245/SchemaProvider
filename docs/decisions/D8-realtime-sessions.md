# D8 — Realtime sessions

- Status: FIRM, 2026-10-20. Builds on [D6](D6-endpoints.md) and the WebSocket transport of SchemaProvider#73.

## Context
Google Live (`BidiGenerateContent`, also serving live transcription and translation models), Google Lyria RealTime, OpenAI Realtime and OpenAI GPT-Live are full-duplex WebSocket protocols. The SDK has a client-only RFC 6455 transport (Autobahn cases 1 to 10 pass) that carries whole text and binary messages and decodes no provider event. A chat call is one request and one outcome; a realtime session is many turns, interleaved audio both ways, barge-in, tool calls, resumption handles and server drains, billed per turn while it is open. NeoGraph journals every provider call and enforces money budgets per run.

## Decision
- **Shape.** One provider-neutral `realtime::Session`: typed client commands, one typed server event stream, a codec per provider behind it. Each finished or interrupted conversation turn is also projected into the existing `Completion`, so a chat consumer reuses its code. Session notices (resumption, drain) never project; a turnless stream (music) stays on the event stream.
- **Inbound.** Pull is the contract: `next_event()` over a bounded queue, in its blocking form. A coroutine form and a push adapter over the same queue are not shipped; a host that wants either wraps `next_event`. Media back-pressure never holds back control events (tool calls, drain notices, errors). The WebSocket session cannot pause its reads yet: past a hard cap of queued model audio, or of the other queued events, the session ends with a stable reason, and a read pause is added to the transport if a live run shows the cap is reached.
- **Outbound.** Two lanes. Control preempts: cancel, tool results, close. A bounded media ring (about 2 s of PCM by default) drops the oldest frames or suspends the sender, by session kind, and counts what it dropped. Turn markers (commit, activity end) are fenced behind the media they cover; a drop never crosses a turn marker, so audio ahead of a pending marker stays and, when only that audio is left, the new audio is refused.
- **Lifecycle.** The host reconnects. Resumption handles, drain notices and expiry are typed events the host journals before it acts. The SDK builds the setup that resumes from a handle; it never opens a socket on its own. A provider that ends a failed session with a close code of its own (a wrong key) is reported as the error the runtime error policy gives the status that the fact's `close_codes` entry names, not as a clean close.
- **Money.** After each settled turn the session calls the host's `renew` with the provider's usage for that turn: the totals and the counts by modality. A refusal ends the session with a stable reason. The wall-time bound is the session's `max_duration`, or its `deadline`. Counting audio seconds, and an in-turn watermark that bounds spend within a turn, are the host's: the SDK keeps the events that carry the audio and does not count it. The SDK prices nothing; the host's budget decides.
- **Admission.** Closed per-endpoint policy facts: the origin, the WebSocket path, where the model goes (a query parameter or the setup message), the authentication header, literal headers (never the ones the handshake sets), an allow-list of setup members with value domains, the audio formats the endpoint takes and sends (`audio`: media type, rate and bytes per sample, the first the default), and the close codes with which the provider ends a failed session (`close_codes`). A setup is validated when the session is prepared, with no I/O. Session duration and queue sizes are `realtime::Options` of the host, not facts. As for chat, the catalogue never refuses a model; the facts say where the model goes, not which models.
- **Scope of 0.4.0.** Google Live conversation, OpenAI Realtime conversation, and the transcription sessions of both: a setup with no output modalities, verified live. Realtime translation, Lyria RealTime and GPT-Live follow in 0.4.x, behind the same session ABI (the release scope of NeoGraph#512).
- **Conformance.** One scripted scenario runs through the official SDKs (google-genai Live, the OpenAI realtime client) and the SDK against a recording WebSocket server. The outbound frames are canonicalized (sorted keys, redacted credentials, normalized ids and times) and diffed; the recorded server frames are replayed into typed events and per-turn completions. Live runs of both sides are archived.

## Evidence
- [live observation] Each realtime API answered a live session on 2026-10-18 (SchemaProvider#60), and Google Live and OpenAI Realtime ran over the shipped transport to `turnComplete` and `response.done` with clean closes.
- [read source] `WsSession` delivers whole messages by callback and has no read pause.

## Options considered
- Per-provider session types: rejected. A host would write every graph node twice.
- Push callbacks as the contract: rejected. Callbacks run on I/O threads, must not block, and give a host no place to apply back-pressure.
- One outbound queue with host pacing: rejected. A tool result would wait behind seconds of audio.
- SDK reconnects: rejected. A reconnect opens a billed session the host has not journaled.
- Allowed model sets in the facts: rejected (SchemaProvider#69).

## Consequences
- `realtime::Session`, its commands and events, and per-provider codecs join the SDK; the policy gains realtime endpoint facts.
- The live e2e report carries a Google Live and an OpenAI Realtime session, and the conformance diffs.

## Reconsideration conditions
A provider protocol whose turns cannot be delimited (no turn markers in either direction), or a host that needs the SDK to reconnect within one journaled receipt.

## Enforcement
- Tests:
  - canonical outbound frames equal the official SDKs' for the shared script, per provider;
  - recorded server frames decode to the expected events and per-turn completions, interruption included;
  - control preempts a full media ring, and a turn marker waits for the media before it (`control_preempts_full_ring`, `lanes_and_fences`);
  - a full ring never drops audio ahead of a pending turn marker;
  - a cancel ends the session as `Cancelled`, and a refused handshake as the kind the runtime error policy gives its status, with that status, not as a transport failure;
  - a setup outside the facts is refused at prepare with no I/O;
  - a failed lease renewal ends the session with its reason;
  - queued events other than audio are bounded, and a session's duration counts from `open`;
  - a close code the fact lists ends the session as the error its status classifies to, and one it does not list stays a clean close;
  - a turn's usage keeps the counts by modality, and the audio formats and their pacing come from the fact.

---

## Revision 2 — Live Interactions Full-Duplex (`live_interactions`)

- Status: FIRM, 2026-12-21. Extends D8 without breaking legacy `BidiGenerateContent` (`realtime`).

### Context
Google's Gemini Live Interactions (`POST /v1beta/interactions` + `POST /v1beta/interactions/{id}/auth_tokens` + `wss://.../v1beta/interactions/live`) introduces a turnless full-duplex protocol distinct from `BidiGenerateContent` (`google.generate`). Turns are not delimited by `turnComplete`: user/model transcripts, multi-stream audio/video (`camera`, `screen`), server-detected voice activity (`media.standby` / `media.active`), barge-in (`output.interrupted`), tool calls, reconnection handoffs (`interaction.requires_reconnection` followed by close `1000`), and hybrid cumulative duration+token usage (`total_audio_seconds`, `total_audio_video_seconds`, `total_standby_seconds` on `interaction.status_update` and terminals) arrive asynchronously over single `{"event_type":...}` or batched `{"events":[...]}` JSON frames.

### Decision
- **Policy endpoint separation.** Keep `"realtime"` (`google` / `openai`) untouched for `BidiGenerateContent` (`google.generate`) and OpenAI Realtime. Add `"live_interactions"` (`shape: "google"`, operations `connect`, `create_auth_token`, `delete_auth_token`) for `google.interactions`, keeping `x-goog-api-key` for both API keys and ephemeral `auth_tokens/...` tokens (plus optional `api-revision`).
- **Transport-free codec reuse.** `GoogleLiveInteractionsCodec` implements the full 15-client / 20-server event union and `encode_batch` without I/O, so hosts using external WebRTC DataChannels can reuse the codec directly while `sp_transport` stays WebSocket-only per D1.
- **3-lane outbound pacing.** Lane 1: Control commands (`ToolResult`, `Cancel`, `ActivityStart`, `ActivityEnd`, `Complete`, `Disconnect`, `UpdateConfig`) write immediately ahead of queued media. Lane 2: Audio (`Audio` ring + fenced turn markers `EndAudio`, `Text`, `Respond`). Lane 3: Video (`VideoFrame`) coalesces latest-wins per `stream_id` and flushes at most once per `video_min_interval` (default 1000 ms), counting dropped frames in `Outcome::video_dropped`. Optional `idle_keepalive_interval` emits zero-PCM keepalives when Lane 2 is idle.
- **Cumulative usage renewals & reconnection handoff.** `realtime::Session` invokes `Options::renew` for `StatusUpdate::usage` in addition to `TurnCommitted`. A clean close code `1000` after `interaction.requires_reconnection` populates `Outcome::reconnect_required = true` with an empty error so the host can reconnect cleanly.
- **Ephemeral token custody.** `auth_tokens::Create` and `auth_tokens::Delete` store the raw `auth_token` solely in `Completion::secret` (`Token::auth_token`), redacting `RawWire` with `token_sha256`.

---

## Revision 3 — OpenAI GPT-Live (`live_sessions`)

- Status: FIRM, 2026-12-21. Extends D8 without breaking legacy OpenAI Realtime (`/v1/realtime`).

### Context
OpenAI GPT-Live (`gpt-live-1`, `gpt-live-1.1`, `gpt-live-1.2`) is a turnless full-duplex protocol distinct from `/v1/realtime`. Primary WebSockets connect to `wss://api.openai.com/v1/live/sessions` with no query parameters and start with `session.start`; Sideband WebSockets attach to `/v1/live/sessions/{id}/attach` (with optional `?graceful_close=bool`, sending no `session.start`); Fork WebSockets connect to `/v1/live/sessions/{id}/fork`. WebRTC session creation/forking, stored recording download, and SIP call controls run over HTTP REST under `/v1/live/sessions`. Reasoning and tool calls are delegated to `client`, `responses`, or `decisions` backends. Billing is cumulative duration (`$0.05/min` active audio, `$0.07/min` active audio+video on `gpt-live-1.2` WebRTC, `$0.02/min` standby/paused).

### Decision
- **Policy endpoint separation.** Keep `"realtime"` (`shape: "openai"`) untouched for `/v1/realtime`. Add `"live_sessions"` (`shape: "openai"`, operations `connect`, `attach`, `fork_ws`, `create`, `fork`, `content`, `accept`, `reject`, `hangup`, `refer`) with `billing: connect="model"`, `fork_ws`/`create`/`fork`/`accept`=`"unpriced"`, and `attach`/`content`/`reject`/`hangup`/`refer`=`"none"`.
- **Transport-free codec reuse.** `OpenAILiveCodec` implements all 15 Primary + 1 Sideband client events and all 28 Primary/Fork + 2 Sideband server events without I/O (reusable over WebRTC DataChannels). `realtime::Setup::endpoint` (`Endpoint::OpenAILive`) and `Setup::live_role` (`LiveRole::{Primary,Sideband,Fork}`) select it explicitly without touching `/v1/realtime`.
- **REST surface.** `sp::live_sessions` adds `Create`, `Fork`, `DownloadRecording`, `Accept`, `Reject`, `Hangup`, and `Refer` on `runtime::Client` (`sp_codecs` / `sp_runtime`, independent of `sp_transport`).
- **Duration usage mapping.** `openai_live_usage` maps `active_seconds` / `paused_seconds` (or total `seconds` when split fields are absent) strictly onto `Usage::extra["total_audio_seconds"]` and `Usage::extra["total_standby_seconds"]` (never `Usage::extra["seconds"]`), preventing double-counting in `pricing.cpp`. `gpt-live-1`, `gpt-live-1.1`, and `gpt-live-1.2` entries carry explicit zero token prices alongside `item:second[mode=...]` rates.

---

## Revision 4 — OpenAI Realtime Translations & Responses WebSocket (`realtime_translations`, `responses_ws`)

- Status: FIRM, 2026-12-22. Extends D8 without breaking `/v1/realtime` or HTTP/SSE `openai.responses`.

### OpenAI Realtime Translations (`realtime_translations`)
- Separate policy endpoint `"realtime_translations"` (`shape: "openai"`, operations `connect` billed as `model`, `create_client_secret` billed as `none`), selected via `realtime::Endpoint::OpenAITranslations` (`OpenAITranslationsCodec`).
- Ephemeral client secrets (`sp::realtime_translations::CreateClientSecret`) redact secret-bearing keys in `RawWire` while keeping the token in `Completion::secret`. `openai_translation_usage` avoids double-counting duration alongside token usage.

### OpenAI Responses WebSocket (`responses_ws`)
- Separate policy endpoint `"responses_ws"` (`shape: "openai"`, operation `connect` at `/v1/responses`, billed as `model`, `close_codes: [{"code": 3000, "status": 401}]`). Unlike realtime endpoints, `responses_ws` carries no `audio` or `output_cap` policy facts.
- Transport-free codec `sp::responses_ws::Codec` (`<codecs/responses_ws.h>`) encodes `response.create` (optional `stream_id` multiplexing, `generate: false` warm-up, `conversation`, `extra_input_items`; strips `stream`, forbids `background`/non-`Create` lifecycles and `conversation`+`previous_response_id` conflict), `response.steer` (strictly `type`, `previous_response_id`, `input`; never `stream_id`), and `content_part_buffer.{create,append,delete}` (256 KiB decoded / 512 KiB JSON chunk bounds).
- Incoming `response.*` frames are routed per `stream_id` lane (bounded at 64 lanes / 64 pending turns per lane) through `responses::Codec`. Turns using `generate: false`, `conversation`, `extra_input_items`, or steering continuations strip `Message::native` so WS-only state never grants client-held native replay authority.
- `sp::responses_ws::Session` (`<transport/responses_ws_session.h>`) mirrors `realtime::Session`: bounded pull queue (`inbound_event_bytes`), `renew` outside the lock after each completed `ResponseTerminal`, blocking refusal on host-pumped/I/O threads, provider close-code classification, and no automatic reconnect.

---

## Revision 5 — Google Live Translate & Transcribe Live 1 Extensions

- Status: FIRM, 2026-12-22. Extends `GoogleCodec` (`BidiGenerateContent`) without altering default 16 kHz behavior or OpenAI/Live Interactions endpoints.
- **Live Translate (`gemini-4-live-translate`).** `Setup::target_language` and `Setup::echo_target_language` serialize as `setup.generationConfig.translationConfig.{targetLanguageCode,echoTargetLanguage}` when `output = {Audio}` with no instructions/tools. `noise_reduction` and `output_speed` stay refused on Google.
- **Transcribe Live 1 (`gemini-transcribe-live-1`).** Policy endpoint `"realtime"` (`shape: "google"`) appends `audio/pcm;rate=8000` after `audio/pcm;rate=16000` (keeping 16 kHz default). `Setup::transcription_language_codes` (<= 32 unique language tokens) and `Setup::transcription_vocabulary` (<= 1,000 unique valid UTF-8 terms without control chars) serialize under `setup.inputAudioTranscription.{languageCodes,customVocabulary}` when `input_transcription` is enabled or `output` is empty.
- Non-Google endpoints and `live_interactions` refuse `echo_target_language` and `transcription_language_codes`/`transcription_vocabulary`. Capability bit 39 (`sp::capability::GoogleAudioAndImageParity`) marks these fields alongside Nano Banana 3 image controls.

---

## Revision 6 — Genie 4 Interactive World Streaming (`live_interactions`)

- Status: FIRM, 2026-12-22. Extends `GoogleLiveInteractionsCodec` (`/v1beta/interactions/live`) to match `@google/genai@3.12.0` for `genie-4`.
- **Client commands.** `WorldSetup` (`prompt` and/or top-level sibling `reference_image` via `WorldReferenceImage` with mutually exclusive canonical base64 `data` + `image/*` MIME or `https://`/`gs://`/`files/` `uri`, no `"type"` fields) encodes to `{"event_type":"world_setup",...}`. `UserAction` (`UserActionKind` × `UserActionKey`) encodes to `{"event_type":"user_action","action":...,"input":...}`. Both classify as Lane 1 control commands (`control() == true`, `turn_marker() == false`), are refused by `Session::send` once `lifecycle_ended` is set, and are rejected as `Unsupported` on all non-`live_interactions` codecs. Mid-session steering uses existing `Text` (`input`) and billing termination uses explicit `Complete` (`interaction.complete`).
- **Server events & usage renewals.** `step.delta` decodes `delta.type == "video"` into `VideoDelta` (base64 decoded into `data`, rejecting invalid payloads with `realtime.video.not_base64`) and `delta.type == "audio"` into `AudioDelta` (populating optional `sample_rate` and `channels` for 48 kHz stereo PCM while preserving wire `mime`). Cumulative usage on `step.delta.metadata.total_usage` and `step.stop.usage` emits non-terminal `StatusUpdate` events so `realtime::Session` invokes `Options::renew`; single-step `step_usage` does not trigger renewal.
- **Back-pressure & catalogue.** `realtime::Session` accounts `VideoDelta::data` against `inbound_media_bytes` (and its metadata strings against `inbound_event_bytes`). `config/models.json` lists `genie-4` under `google.interactions` with verified limits and deliberately omits token `pricing` until `output_video` is modeled in `pricing::ModelPrice`. Capability bit 40 (`sp::capability::GenieWorldStreaming`) marks these types and behaviors.
