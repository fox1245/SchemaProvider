#pragma once
// OpenAI Responses WebSocket codec (`wss://api.openai.com/v1/responses`).
// Pure, transport-free encoding/decoding of Responses WebSocket envelopes:
//   * Client events: response.create (with optional stream_id, generate, conversation, extra_input_items),
//     response.steer (strictly type/previous_response_id/input), and content_part_buffer.{create,append,delete}.
//   * Server events: response.* stream events projected through responses::Codec per lane,
//     response.steer.{accepted,pending,failed}, content_part_buffer.{created,appended,deleted}, error, and unmodelled.
// The session wrapper over `transport::Transport` lives in `<transport/responses_ws_session.h>`.
#include "codecs/responses_request.h"
#include "core/value.h"
#include "descriptor/descriptor.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sp::responses_ws {
struct Connection {
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
};
// Validates descriptor family ("openai.responses"), responses_ws policy admission, and builds wss:// / ws:// URL
// plus headers (no legacy OpenAI-Beta header).
std::variant<Connection, Error> connect(const descriptor::ValidatedDescriptor&, std::string_view api_key);

// ---- Client events ----
struct CreateResponse {
  responses::Request request;
  // Optional lane identifier for WebSocket multiplexing; omitted on wire when unset (never "").
  std::optional<std::string> stream_id{};
  // Optional warm-up control (`false` registers state without generating output).
  std::optional<bool> generate{};
  // Optional persistent conversation id (mutually exclusive with `request.previous_response_id`).
  std::optional<std::string> conversation{};
  // Optional raw input item objects appended to `input` (e.g. messages referencing content_part_buffer).
  std::vector<std::shared_ptr<const json::Document>> extra_input_items{};
};
struct SteerResponse {
  std::string previous_response_id;
  // Plain text or non-empty array of JSON object input items. `stream_id` is never sent on response.steer.
  std::variant<std::string, std::vector<std::shared_ptr<const json::Document>>> input;
};
struct CreateContentPartBuffer {
  // Required client-assigned buffer id (1..32 token characters).
  std::string buffer_id{};
  std::optional<std::string> stream_id{};
  // Content type (default `"input_audio"`) and audio MIME type (`format.type`, e.g. `"audio/wav"`, `"audio/mpeg"`).
  // Ignored when `content` override is provided.
  std::string content_type = "input_audio";
  std::string format{};
  // Optional full JSON object override for `content`; when set, `format` must be empty.
  std::shared_ptr<const json::Document> content{};
};
struct AppendContentPartBuffer {
  std::string buffer_id;
  // Non-empty canonical base64 chunk (<= 256 KiB decoded, <= 512 KiB JSON event).
  std::string data;
  std::optional<std::string> stream_id{};
};
struct DeleteContentPartBuffer {
  std::string buffer_id;
  std::optional<std::string> stream_id{};
};
using ClientEvent = std::variant<CreateResponse, SteerResponse, CreateContentPartBuffer,
                                 AppendContentPartBuffer, DeleteContentPartBuffer>;

// ---- Server events ----
struct ResponseStreamEvent {
  std::string type;
  std::string stream_id;
  std::string response_id;
  std::string item_id;
  std::optional<std::uint64_t> sequence_number{};
  std::optional<std::string> delta{};
  std::shared_ptr<const json::Document> raw{};
};
struct ResponseTerminal {
  std::string stream_id;
  std::string response_id;
  sp::Outcome outcome;
};
enum class SteerEventKind : std::uint8_t { Accepted, Pending, Failed };
struct SteerEvent {
  SteerEventKind kind = SteerEventKind::Accepted;
  std::string stream_id;
  std::string steer_id;
  std::string previous_response_id;
  std::optional<std::uint64_t> sequence_number{};
  std::string error_code;
  std::string error_message;
  std::shared_ptr<const json::Document> raw{};
};
enum class BufferEventKind : std::uint8_t { Created, Appended, Deleted };
struct ContentPartBufferEvent {
  BufferEventKind kind = BufferEventKind::Created;
  std::string stream_id;
  std::string buffer_id;
  std::optional<std::uint64_t> expires_at{};
  std::optional<std::uint64_t> bytes{};
  std::shared_ptr<const json::Document> raw{};
};
struct ErrorEvent {
  std::string stream_id;
  std::string error_type;
  std::string code;
  std::string message;
  std::string param;
  std::optional<int> status{};
  Error error;
  std::shared_ptr<const json::Document> raw{};
};
struct UnmodelledEvent {
  std::string type;
  std::string stream_id;
  std::shared_ptr<const json::Document> raw{};
};
using ServerEvent = std::variant<ResponseStreamEvent, ResponseTerminal, SteerEvent,
                                 ContentPartBufferEvent, ErrorEvent, UnmodelledEvent>;

class Codec {
 public:
  explicit Codec(const descriptor::ValidatedDescriptor&, SemanticLimits = {});
  Codec(Codec&&) noexcept;
  Codec& operator=(Codec&&) noexcept;
  Codec(const Codec&) = delete;
  Codec& operator=(const Codec&) = delete;
  ~Codec();

  std::variant<std::string, Error> encode(const ClientEvent&);
  std::variant<std::vector<ServerEvent>, Error> decode(bool binary, std::string_view payload);
  std::vector<ServerEvent> finish(ErrorKind close_error = ErrorKind::Truncated);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace sp::responses_ws
