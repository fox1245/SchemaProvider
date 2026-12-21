#pragma once
// Realtime sessions (D8): the provider-neutral setup, client commands and server events of a full-duplex session,
// and the codec of each provider that turns them into WebSocket messages and back. Google Live
// (`BidiGenerateContent`) and OpenAI Realtime (`/v1/realtime`). The session that runs a codec over the transport
// is `realtime::Session` (`<transport/realtime_session.h>`); this layer does no I/O.
#include "codecs/accumulator.h"
#include "core/endpoint_pricing.h"
#include "core/value.h"
#include "descriptor/descriptor.h"
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sp::realtime {
enum class Endpoint { Auto, OpenAILive, OpenAITranslations };
enum class LiveRole { Primary, Sideband, Fork };
enum class Modality { Audio, Text };
struct Tool {
  std::string name, description;
  std::shared_ptr<const json::Document> parameters;
};
struct Setup {
  std::string model;
  // What the model answers with. Empty: a transcription session. The model answers nothing, and the user's audio
  // comes back as transcripts, a turn per utterance. The model is a transcription model (Google
  // `gemini-3.5-transcribe-live`, `gemini-transcribe-live-1`, OpenAI `gpt-live-transcribe`); a session takes no voice, instructions, tools or
  // output transcription. At OpenAI the host ends each utterance with `EndAudio`.
  std::vector<Modality> output{Modality::Audio};
  std::string instructions{};
  // A voice the provider names (`Puck`, `alloy`).
  std::string voice{};
  // Transcripts of what the user says and of what the model says. OpenAI transcribes the input with a model of its
  // own (`transcription_model`); Google with the session's model.
  bool input_transcription = false, output_transcription = false;
  std::string transcription_model{};
  std::vector<Tool> tools{};
  // Google: a resumable session, resumed from this handle when it is not empty.
  std::optional<std::string> resume{};
  // Setup members the endpoint's policy fact admits, sent as given.
  std::shared_ptr<const json::Document> extensions{};
  // The formats of the audio the session takes and answers with, each the `mime` of a format in the endpoint's fact
  // (`audio/pcm;rate=24000`, `audio/pcmu`). Empty: the first the fact lists. A transcription session answers no audio.
  std::string input_audio{}, output_audio{};
  // The provider detects the end of the user's speech and answers by itself (OpenAI's server turn detection). False:
  // OpenAI sends `turn_detection: null`, and only the host ends an utterance (EndAudio) and asks for an answer
  // (Respond), so one command starts at most one response. Google Live (`realtime`) refuses false
  // (`request.realtime.turn_detection_unsupported`). Google Live Interactions (`live_interactions`) accepts false and
  // sends `generation_config.audio_config.vad_mode: "manual"`.
  bool turn_detection = true;
  // Google Live Interactions (D8-rev2):
  // Pre-created interaction id to attach via `interaction.connect` (instead of 1-step WS `interaction.create`).
  std::optional<std::string> interaction_id{};
  bool connect_background = false;
  // 1-step `interaction.create` options (when `interaction_id` is unset).
  std::optional<bool> store{};
  // Input dispatch mode: "immediate" or "silent".
  std::optional<std::string> input_mode{};
  std::optional<std::string> previous_interaction_id{};
  // Optional Live Interactions `api-revision` WebSocket handshake header.
  std::optional<std::string> api_revision{};
  std::optional<std::uint32_t> standby_idle_timeout_seconds{};
  std::optional<std::string> thinking_level{};
  std::optional<bool> thinking_summaries{};
  std::optional<std::uint64_t> max_output_tokens{};
  // OpenAI GPT-Live (D8-rev3): explicit selector separating `/v1/live/sessions` from `/v1/realtime`.
  Endpoint endpoint = Endpoint::Auto;
  LiveRole live_role = LiveRole::Primary;
  // Existing session id for Sideband (`/attach`) or Fork (`/fork`) WebSocket roles.
  std::optional<std::string> session_id{};
  // Sideband query parameter `?graceful_close=true|false`.
  std::optional<bool> graceful_close{};
  // Custom voice ID (`{"id":"..."}`); mutually exclusive with `voice`.
  std::optional<std::string> voice_id{};
  // Speech eagerness: `"low"`, `"medium"`, or `"high"`.
  std::optional<std::string> speech_eagerness{};
  std::optional<std::string> safety_identifier{};
  std::shared_ptr<const json::Document> delegation{};
  std::shared_ptr<const json::Document> triggers{};
  std::shared_ptr<const json::Document> initial_input{};
  std::shared_ptr<const json::Document> client_config{};
  // Optional client `event_id` on `session.start`.
  std::optional<std::string> start_event_id{};
  // OpenAI Realtime Translations (`/v1/realtime/translations`):
  // Target output language code (e.g., `"es"`, `"ko"`, `"en"`).
  std::optional<std::string> target_language{};
  // Noise reduction: `"near_field"`, `"far_field"`, or `"off"` (sends `null`).
  std::optional<std::string> noise_reduction{};
  // Output speech speed in `[0.25, 1.5]`.
  std::optional<double> output_speed{};
  // Google Gemini 4 Live Translate (`BidiGenerateContent` `generationConfig.translationConfig.echoTargetLanguage`).
  std::optional<bool> echo_target_language{};
  // Google Gemini Transcribe Live (`BidiGenerateContent` `inputAudioTranscription.{languageCodes,customVocabulary}`).
  std::vector<std::string> transcription_language_codes{};
  std::vector<std::string> transcription_vocabulary{};
};

// Client commands.
// Audio in the session's input format (`Setup::input_audio`). By default PCM at the provider's input rate (Google
// 16 kHz, OpenAI 24 kHz), mono, 16-bit little-endian.
struct Audio { std::string pcm; };
// The end of the user's audio: Google Live `audioStreamEnd`, Live Interactions `input.audio.stop`, OpenAI `input_audio_buffer.commit`.
struct EndAudio {};
// A user text turn. Google takes it as a complete turn; OpenAI as a conversation item, answered on `Respond`.
struct Text { std::string text; };
// The result of a tool call the model made.
struct ToolResult {
  std::string call_id, name;
  std::shared_ptr<const json::Document> output;
  bool is_error = false;
};
// OpenAI: answer now (`response.create`). Google answers by itself; this sends nothing there.
struct Respond {
  std::optional<std::string> event_id{};
};
// OpenAI: stop the answer being made (`response.cancel`). Live Interactions: `interaction.cancel`.
struct Cancel {};
// Live Interactions video frame (`input.video.append`): canonical base64-encoded image frame (`image/*`).
struct VideoFrame {
  std::string data;
  std::string mime_type{"image/jpeg"};
  std::string stream_id{"camera"};
};
// Manual voice activity boundary (`input.audio.activity_start` / `input.audio.activity_end`).
struct ActivityStart {};
struct ActivityEnd {};
// Live Interactions session lifecycle commands: half-close (`interaction.complete`) and graceful detach (`interaction.disconnect`).
// OpenAI GPT-Live: `Complete` sends `session.close`.
struct Complete {
  std::optional<std::string> event_id{};
};
struct Disconnect {};
// Live Interactions mid-session configuration update (`interaction.update`) and OpenAI GPT-Live `session.update`.
struct UpdateConfig {
  std::optional<std::string> instructions{};
  std::optional<std::vector<Tool>> tools{};
  std::shared_ptr<const json::Document> delegation{};
  std::shared_ptr<const json::Document> triggers{};
  std::optional<std::string> event_id{};
  // OpenAI Realtime Translations mid-session `session.update` fields:
  std::optional<std::string> target_language{};
  std::optional<std::string> voice{};
  std::optional<std::string> noise_reduction{};
  std::optional<double> output_speed{};
  std::optional<bool> input_transcription{};
  std::optional<std::string> transcription_model{};
};
// OpenAI GPT-Live commands (D8-rev3).
struct InputAudioMute {
  bool muted = true;
  std::optional<std::string> event_id{};
};
// Raw mono 24 kHz PCM16LE fixture up to 30 s (1,440,000 bytes).
struct PlayAudioFixture {
  std::string pcm;
  std::optional<std::string> event_id{};
};
enum class ContextKind { Commentary, Thinking, Instructions };
struct AppendContext {
  ContextKind kind = ContextKind::Commentary;
  std::string content;
  std::optional<std::string> delegation_id{};
  std::optional<std::string> event_id{};
};
struct CreateDecision {
  std::string event_id;
};
struct CreateDecisionItem {
  std::shared_ptr<const json::Document> item;
  std::optional<std::string> event_id{};
};
struct DeleteDecisionItem {
  std::string item_id;
  std::optional<std::string> event_id{};
};
struct CreateResponseItem {
  std::shared_ptr<const json::Document> item;
  std::optional<std::string> event_id{};
};
// Sideband-only SIP DTMF keypress (`0`-`9`, `A`-`D`, `*`, `#`).
struct SendDtmf {
  std::string key;
  std::optional<std::string> event_id{};
};
// Live Interactions world-model commands (e.g. Genie 4 `world_setup` and `user_action`).
struct WorldReferenceImage {
  // Canonical base64-encoded image bytes (`data`) or image URI (`uri`), mutually exclusive.
  std::string data{};
  // Required (`image/*`) when `data` is set; optional (`image/*` when set) with `uri`.
  std::string mime_type{};
  std::string uri{};
};
struct WorldSetup {
  std::optional<std::string> prompt{};
  std::optional<WorldReferenceImage> reference_image{};
};
enum class UserActionKind { KeyDown, KeyUp, KeyClick };
enum class UserActionKey {
  KeyW, KeyA, KeyS, KeyD,
  ArrowUp, ArrowDown, ArrowLeft, ArrowRight,
  KeyE, Space
};
struct UserAction {
  UserActionKind action = UserActionKind::KeyDown;
  UserActionKey input = UserActionKey::KeyW;
};
using Command = std::variant<Audio, EndAudio, Text, ToolResult, Respond, Cancel,
                             VideoFrame, ActivityStart, ActivityEnd, Complete, Disconnect, UpdateConfig,
                             InputAudioMute, PlayAudioFixture, AppendContext, CreateDecision,
                             CreateDecisionItem, DeleteDecisionItem, CreateResponseItem, SendDtmf,
                             WorldSetup, UserAction>;
inline Command video(std::string base64_data, std::string stream_id = "camera", std::string mime_type = "image/jpeg") {
  return VideoFrame{std::move(base64_data), std::move(mime_type), std::move(stream_id)};
}
inline Command world_setup(std::string prompt, std::optional<WorldReferenceImage> reference_image = std::nullopt) {
  return WorldSetup{std::move(prompt), std::move(reference_image)};
}
inline Command user_action(UserActionKind action, UserActionKey input) {
  return UserAction{action, input};
}

// A WebSocket message.
struct Frame {
  bool binary = false;
  std::string data;
};

// Server events.
struct Ready {
  std::string session_id;
  std::optional<std::uint64_t> expires_at{};
  std::shared_ptr<const json::Document> session{};
};
// The model's audio, decoded, in the format `mime` names: by default PCM at the provider's output rate.
// On OpenAI GPT-Live sideband, `input == true` marks reflected caller audio (`session.input_audio.append`).
struct AudioDelta {
  std::string pcm, mime;
  std::string stream_id{};
  bool input = false;
  std::optional<std::uint64_t> start_ms{};
  std::optional<std::uint64_t> end_ms{};
  std::optional<std::uint32_t> sample_rate{};
  std::optional<std::uint32_t> channels{};
};
// Server-streamed video frame (Live Interactions `step.delta` with `delta.type == "video"`, e.g. Genie 4 24 fps JPEG).
struct VideoDelta {
  std::string data;
  std::string mime{};
  std::string uri{};
  std::string resolution{};
  std::optional<std::uint64_t> step_index{};
  std::string event_id{};
};
struct TextDelta { std::string text; };
struct Transcript {
  // Of what the user said (input) or of what the model said.
  bool input = false;
  std::string text;
  // An input transcript so far, which later ones replace until a final one (partial false) ends the utterance.
  bool partial = false;
  std::string transcript_id{};
  std::string stream_id{};
  // Live Interactions: empty-string delta retracts a trailing interim fragment.
  bool retract = false;
  // Live Interactions: `output.transcript.stop`.
  bool done = false;
  // OpenAI GPT-Live timeline range and server event id.
  std::optional<std::uint64_t> start_ms{};
  std::optional<std::uint64_t> end_ms{};
  std::string event_id{};
};
struct ToolCallEvent {
  std::string id, name;
  std::shared_ptr<const json::Document> arguments;
};
struct ToolCallsCancelled { std::vector<std::string> ids; };
// The provider heard the user start or stop speaking.
struct SpeechStarted {};
struct SpeechStopped {};
// The model's turn was cut short (the user spoke over it, or a cancel / output.interrupted); flush buffered audio.
struct TurnAborted {};
// A finished or interrupted turn, as the chat outcome a consumer already reads: the model's text, its audio as one
// inline Media part, its transcript, its tool calls, the turn's usage, and a stop (`interrupted` when cut short).
// In a transcription session a turn is one utterance: a user message with its final transcript, and its usage
// (OpenAI reports seconds of audio, `Usage::extra["seconds"]`; Google reports none).
struct TurnCommitted { Completion turn; };
// Google: the handle that resumes this session, for the host to journal.
struct ResumptionUpdate {
  std::string handle;
  bool resumable = false;
};
// The provider will close the session; reconnect before `time_left` passes or on `reconnect_required` (`interaction.requires_reconnection`).
struct DrainNotice {
  std::optional<std::chrono::milliseconds> time_left{};
  bool reconnect_required = false;
  std::string interaction_id{};
  std::string continuation_token{};
};
// Live Interactions media inference state transition (`media.standby` / `media.active`).
struct MediaState {
  bool standby = false;
  std::string reason{};
};
// Live Interactions lifecycle/usage update (`interaction.status_update`, `interaction.completed`, `interaction.cancelled`)
// and OpenAI GPT-Live (`session.updated`, `session.usage.updated`, `session.closed`).
struct StatusUpdate {
  std::string interaction_id{};
  std::string status{};
  std::string continuation_token{};
  std::string event_id{};
  std::optional<Usage> usage{};
  bool terminal = false;
  std::optional<double> context_window_usage_ratio{};
  std::shared_ptr<const json::Document> raw{};
};
// An error the provider reported in the session; the session may go on.
struct ProviderError {
  Error error;
  std::string event_id{};
  std::string client_event_id{};
  std::string param{};
  std::string error_type{};
};
// OpenAI GPT-Live delegation and sideband/telephony events (D8-rev3).
struct DelegationCreated {
  std::string id;
  std::string target;
  std::string response_id;
  std::string event_id;
  std::string client_event_id;
  std::uint64_t offset_ms = 0;
};
struct DelegatedResponseEvent {
  std::string delegation_id;
  std::string event_id;
  std::string client_event_id;
  std::string event_type;
  std::shared_ptr<const json::Document> event;
};
struct DelegatedDecisionEvent {
  std::string delegation_id;
  std::string trigger_id;
  std::string source_event_id;
  std::string source_event_type;
  std::string event_id;
  std::shared_ptr<const json::Document> event;
};
struct LiveNotice {
  std::string type;
  std::string event_id;
  std::string client_event_id;
  std::string code;
  std::string message;
  std::string item_id;
  std::optional<std::uint64_t> start_ms{};
  std::optional<std::uint64_t> end_ms{};
  std::shared_ptr<const json::Document> raw;
};
struct TransportEvent {
  std::string type;
  std::string event_id;
  std::string client_event_id;
  std::string session_id;
  std::string dtmf_key;
  std::string error_code;
  std::string error_message;
  std::string error_param;
  std::shared_ptr<const json::Document> raw;
};
// A server message the codec does not model, kept whole.
struct Unmodelled { std::shared_ptr<const json::Document> raw; };
using Event = std::variant<Ready, AudioDelta, TextDelta, Transcript, ToolCallEvent, ToolCallsCancelled, SpeechStarted, SpeechStopped,
                           TurnAborted, TurnCommitted, ResumptionUpdate, DrainNotice, ProviderError, Unmodelled,
                           MediaState, StatusUpdate,
                           DelegationCreated, DelegatedResponseEvent, DelegatedDecisionEvent, LiveNotice, TransportEvent,
                           VideoDelta>;
// Control that goes ahead of queued audio: a tool result, a cancel, manual activity markers, session lifecycle/update,
// OpenAI GPT-Live commands, and Live Interactions world-model setup/action commands.
inline bool control(const Command& command) {
  return std::holds_alternative<ToolResult>(command) || std::holds_alternative<Cancel>(command) ||
         std::holds_alternative<ActivityStart>(command) || std::holds_alternative<ActivityEnd>(command) ||
         std::holds_alternative<Complete>(command) || std::holds_alternative<Disconnect>(command) ||
         std::holds_alternative<UpdateConfig>(command) ||
         std::holds_alternative<InputAudioMute>(command) || std::holds_alternative<PlayAudioFixture>(command) ||
         std::holds_alternative<AppendContext>(command) || std::holds_alternative<CreateDecision>(command) ||
         std::holds_alternative<CreateDecisionItem>(command) || std::holds_alternative<DeleteDecisionItem>(command) ||
         std::holds_alternative<CreateResponseItem>(command) || std::holds_alternative<SendDtmf>(command) ||
         std::holds_alternative<WorldSetup>(command) || std::holds_alternative<UserAction>(command);
}
// A turn marker: a command the audio queued before it must reach the provider first (the end of the audio, a text
// turn, a request to answer).
inline bool turn_marker(const Command& command) {
  return !std::holds_alternative<Audio>(command) && !std::holds_alternative<VideoFrame>(command) && !control(command);
}

// Where the session connects: the request target and the handshake headers, credentials included.
struct Connection {
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
};
// The setup checked against the origin's `realtime` (or `live_interactions`) fact, with no I/O.
std::variant<Connection, Error> connect(const descriptor::ValidatedDescriptor&, const Setup&, std::string_view api_key);

class Codec {
 public:
  virtual ~Codec() = default;
  // What the client sends once the socket is open.
  virtual std::variant<std::vector<Frame>, Error> open(const Setup&) = 0;
  virtual std::variant<std::vector<Frame>, Error> encode(const Command&) = 0;
  // Encodes multiple commands, coalescing into an `{"events":[...]}` batch on codecs that support batching.
  virtual std::variant<std::vector<Frame>, Error> encode_batch(const std::vector<Command>&);
  // The events of one server message. An error ends the session.
  virtual std::variant<std::vector<Event>, Error> decode(bool binary, std::string_view data) = 0;
  // The events that settle when the session ends: a turn that waited for a message that did not come.
  virtual std::variant<std::vector<Event>, Error> finish() { return std::vector<Event>{}; }
  // The samples per second of the input audio the session sends, which paces it, and its bytes per second. The
  // format is the one the setup chose, once `open` has run.
  virtual std::uint32_t input_rate() const noexcept = 0;
  virtual std::uint32_t input_bytes_per_second() const noexcept { return 2 * input_rate(); }
};
// The codec of the origin's realtime shape, or null when the origin has no realtime fact.
std::unique_ptr<Codec> make_codec(const descriptor::ValidatedDescriptor&, SemanticLimits = {});
std::unique_ptr<Codec> make_codec(const descriptor::ValidatedDescriptor&, Endpoint, LiveRole = LiveRole::Primary,
                                  SemanticLimits = {});

// What the host states of the next model response of a session, before it sends the input that may start it.
struct ResponseInput {
  // The response's input in tokens, by modality (pricing::RealtimeInputTokens): the conversation the provider reads
  // again and what the host sends since. Unset: not stated.
  std::optional<pricing::RealtimeInputTokens> input_tokens{};
  // The length of new input audio in whole seconds, rounded up. In a transcription session it is the utterance's
  // length, which the bound prices by `item:second`; in any other session nothing converts seconds to tokens, so
  // seconds above zero leave no bound.
  std::optional<std::uint64_t> audio_seconds{};
};
// The billing facts of a transcription session (`setup.output` empty) at the origin's realtime fact, as a prepared
// endpoint call states them (EndpointFacts): the `connect` operation and its billing, the descriptor's family and origin,
// the setup's model, the setup's extensions as dimensions (with `operation=connect`), and the quantities
// `item:second` (the stated seconds), `input` (the input limit) and `output` (the output limit), as a transcription
// request states them. pricing::endpoint_worst_case bounds an utterance with them, and pricing::endpoint_estimate prices
// a committed one from its usage and `item:second` its `seconds`.
EndpointFacts transcription_facts(const descriptor::ValidatedDescriptor&, const Setup&);
// A bound on what the next model response of a session with `setup` can bill, with the prices of `catalogue`; free of
// side effects, and nothing is reserved. A response is one model invocation, so a host reserves this before it sends
// what may start one: `Respond`, and at Google also `EndAudio`, audio, `Text` or a `ToolResult`, which Live answers by
// itself. A tool call ends a response, and the answer after its
// result is the next response. By the setup:
// - A transcription session (no output): pricing::endpoint_worst_case over transcription_facts, with
//   `audio_seconds` as the stated seconds, the sum of `input_tokens` (when stated) as the measured input, and one
//   attempt.
// - Any other session: pricing::realtime_response_bound with the descriptor's family and origin, the setup's model,
//   `audio_output` when `setup.output` names audio, and the output cap the value of the extension member the realtime
//   fact names in `output_cap`, when it is an unsigned integer above zero (OpenAI's `"inf"`, zero, an absent member and
//   a fact without `output_cap` are no cap, `OutputCap`). At Google, whose usage counts thinking beside the output,
//   thinking needs a cap the setup cannot state, and the policy admits no output cap there, so a Google response has no
//   bound; with tools, Live may also count a tool-use prompt beside the input (`Unmodeled`, subject
//   `toolUsePromptTokenCount`).
// After the response's own reasons, also refused (`Unmodeled`), each clearing the entry, model and attempts: a session
// where the provider detects turns and answers by itself, since one input may then start several responses (subject
// `turn_detection` at OpenAI while `setup.turn_detection` is true; at Google
// `realtimeInputConfig.automaticActivityDetection.disabled` unless that option is true); and a session with input
// transcription (subject `input_transcription`), whose transcription bills beside the response and commits no turn, so
// no usage of it reaches the host. Before the bound: an origin without a realtime fact (`Unmodeled`, subject `realtime`), extensions the fact does not admit
// (`Unmodeled`, subject `extensions`), a routing gateway (`RouteCeiling`), and a connection whose billing the policy does
// not state (`Billing`, subject `realtime/connect`); one it states is not billed is exactly zero.
pricing::EndpointBound response_bound(const descriptor::ValidatedDescriptor&, const Setup&, const ResponseInput&,
                                      const descriptor::ModelCatalogue& catalogue);
}  // namespace sp::realtime
