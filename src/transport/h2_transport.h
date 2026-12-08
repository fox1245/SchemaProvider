#pragma once
// Full-duplex HTTP/2 stream transport interface for Client-Stream and Bidi-Stream RPCs.
// Public header: installed SchemaProvider headers and C++20 stdlib only (no nghttp2, OpenSSL, Asio, or curl).

#include "transport/http_transport.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sp::transport {

struct H2StreamRequest {
  std::string url;
  std::string method = "POST";
  std::vector<Header> headers;
  std::string ca_file;
  std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
  std::optional<std::chrono::milliseconds> connect_timeout;
  std::optional<std::chrono::milliseconds> first_byte_timeout;
  std::optional<std::chrono::milliseconds> idle_timeout;
  std::size_t max_head_bytes = 65536u;
  std::size_t max_trailer_bytes = 65536u;
  std::size_t max_send_queue_bytes = 8u * 1024u * 1024u;
  std::size_t initial_stream_window_bytes = 65536u;
};

struct H2StreamResult {
  Status status = Status::Failed;
  FailureKind failure = FailureKind::None;
  int http_status = 0;
  std::uint32_t h2_error_code = 0;
  bool refused_stream = false;
  Stage reached = Stage::Queued;
  bool response_head_seen = false;
  std::string detail;
  std::vector<Header> trailers;
};

struct H2StreamCallbacks {
  std::function<void(const ResponseHead&)> on_head;
  // Returning false pauses delivery until H2StreamHandle::resume(); the exact unconsumed chunk
  // is replayed verbatim when resumed (mirroring Callbacks::on_body).
  std::function<bool(std::string_view)> on_data;
  std::function<void(const std::vector<Header>&)> on_trailers;
  // Called at most once (guaranteed exactly once per open_stream()).
  std::function<void(const H2StreamResult&)> on_done;
};

class H2StreamHandle {
 public:
  virtual ~H2StreamHandle() = default;
  virtual bool send_data(std::string bytes, bool end_stream = false) = 0;
  virtual bool half_close() = 0;
  virtual void resume() noexcept = 0;
  virtual void cancel() noexcept = 0;
};

class H2StreamTransport {
 public:
  virtual ~H2StreamTransport() = default;
  virtual std::unique_ptr<H2StreamHandle> open_stream(H2StreamRequest request, H2StreamCallbacks callbacks) = 0;
  virtual void shutdown() noexcept = 0;
};

// Implemented by SchemaProvider::transport when SP_BUILD_GRPC_NGHTTP2 == 1.
std::shared_ptr<H2StreamTransport> make_h2_stream_transport();

}  // namespace sp::transport
