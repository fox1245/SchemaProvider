#pragma once
// Pure gRPC Length-Prefixed Message (LPM) and gRPC-Web framing over a byte stream.
// Standard-library and wire-types only (libcurl-free, like SseFramer and WsDecoder).

#include "transport/http_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace sp::transport {

enum class GrpcWireMode : std::uint8_t { NativeGrpc, GrpcWeb };

struct GrpcFrameLimits {
  std::size_t max_frame_bytes = 4u * 1024u * 1024u;
  std::size_t max_stream_bytes = 64u * 1024u * 1024u;
};

enum class GrpcFrameKind : std::uint8_t { Message, Trailers };

struct GrpcFrame {
  GrpcFrameKind kind = GrpcFrameKind::Message;
  bool compressed = false;
  // Valid only for the duration of the sink callback.
  std::string_view payload;
};

enum class GrpcFrameError : std::uint8_t {
  None,
  InvalidFlag,
  FrameTooLarge,
  StreamTooLarge,
  Truncated,
  Misuse,
};

// Incremental, chunk-partition-invariant 5-byte LPM framer (`1B flag + 4B big-endian length`).
// Admits flags {0x00, 0x01} in NativeGrpc and {0x00, 0x01, 0x80, 0x81} in GrpcWeb (rejecting any
// frame after a Trailers frame). Zero-length message frames (L == 0) are valid and delivered on the
// 5th header byte. Not thread-safe.
class GrpcFramer {
 public:
  using Sink = std::function<bool(const GrpcFrame&)>;

  explicit GrpcFramer(GrpcWireMode mode = GrpcWireMode::NativeGrpc, GrpcFrameLimits limits = {});

  // True while open; false once stopped (sink returned false, finish(), or error).
  bool feed(std::string_view bytes, const Sink& sink);
  // Like feed(), but when sink returns false, leaves the framer open at the frame boundary so
  // callers (such as CURL_WRITEFUNC_PAUSE replay handlers) can resume from bytes.substr(consumed).
  bool feed_partial(std::string_view bytes, const Sink& sink, std::size_t& consumed);
  // True when stopped cleanly with no pending header/payload bytes; false sets Truncated (or Misuse).
  bool finish();

  GrpcFrameError error() const noexcept { return error_; }
  bool stopped() const noexcept { return stopped_; }
  bool has_pending_bytes() const noexcept { return header_len_ > 0 || remaining_ > 0; }
  std::size_t total_bytes() const noexcept { return total_bytes_; }

 private:
  bool feed_impl(std::string_view bytes, const Sink& sink, bool stop_on_pause, std::size_t& consumed);
  bool fail(GrpcFrameError error);

  GrpcWireMode mode_;
  GrpcFrameLimits limits_;
  GrpcFrameError error_ = GrpcFrameError::None;
  bool stopped_ = false;
  bool feeding_ = false;
  bool trailers_seen_ = false;
  std::array<unsigned char, 5> header_{};
  std::size_t header_len_ = 0;
  std::size_t remaining_ = 0;
  std::size_t total_bytes_ = 0;
  GrpcFrameKind current_kind_ = GrpcFrameKind::Message;
  bool current_compressed_ = false;
  std::string payload_;
};

// Appends a 5-byte LPM header + `payload` to `out`. Returns false if `payload.size()` exceeds
// `max_frame_bytes` or UINT32_MAX, leaving `out` unchanged.
bool encode_grpc_frame(std::string_view payload, bool compressed, std::size_t max_frame_bytes, std::string& out);

// Parses gRPC-Web body trailer bytes (CRLF-delimited HTTP/1.1 header lines) into lower-cased Header
// entries bounded by `max_trailer_bytes`. Rejects NUL, bare CR/LF, invalid names, or overflow.
bool parse_grpc_web_trailers(std::string_view payload, std::size_t max_trailer_bytes, std::vector<Header>& out);

}  // namespace sp::transport
