#pragma once
// Schema-driven gRPC client (sp_grpc): Unary, ServerStream, and optional H2 Client/BidiStream.
// Public header: stdlib and installed SchemaProvider headers only (libcurl-free).

#include "grpc/descriptor.h"
#include "grpc/status.h"
#include "grpc/value.h"
#include "runtime/host.h"
#include "transport/grpc_frame.h"
#include "transport/http_transport.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::transport {
class H2StreamTransport;
}

namespace sp::grpc {

enum class Compression : std::uint8_t { Identity, Gzip };

struct GrpcLimits {
  std::size_t max_frame_bytes = 4u * 1024u * 1024u;
  std::size_t max_stream_bytes = 64u * 1024u * 1024u;
  std::size_t max_decompressed_message_bytes = 16u * 1024u * 1024u;
  std::size_t max_trailer_bytes = 65536u;
  CodecLimits codec;
};

struct ClientOptions {
  // HTTPS everywhere; HTTP allowed only for loopback hosts (DESIGN.md 5.5).
  std::string base_url;
  transport::GrpcWireMode wire_mode = transport::GrpcWireMode::NativeGrpc;
  Compression compression = Compression::Identity;
  bool allow_cleartext_h2_loopback = true;
  std::string ca_file;
  std::chrono::milliseconds default_timeout{30000};
  std::optional<std::chrono::milliseconds> connect_timeout;
  std::optional<std::chrono::milliseconds> first_byte_timeout;
  std::optional<std::chrono::milliseconds> idle_timeout;
  GrpcLimits limits;
  std::vector<transport::Header> default_metadata;
};

struct CallOptions {
  std::vector<transport::Header> metadata;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  std::optional<std::chrono::milliseconds> timeout;
  std::optional<std::chrono::milliseconds> connect_timeout;
  std::optional<std::chrono::milliseconds> first_byte_timeout;
  std::optional<std::chrono::milliseconds> idle_timeout;
  std::stop_token stop_token;
  std::optional<Compression> compression;
};

struct GrpcFailure {
  sp::Error error;
  StatusCode grpc_status = StatusCode::Unknown;
  std::string grpc_message;
  std::optional<RpcStatus> details;
  std::vector<transport::Header> initial_metadata;
  std::vector<transport::Header> trailing_metadata;
};

struct GrpcUnaryCompletion {
  GrpcMessage message;
  std::vector<transport::Header> initial_metadata;
  std::vector<transport::Header> trailing_metadata;
};

using GrpcUnaryOutcome = std::variant<GrpcUnaryCompletion, GrpcFailure>;

struct GrpcStreamCompletion {
  std::vector<transport::Header> initial_metadata;
  std::vector<transport::Header> trailing_metadata;
  std::size_t message_count = 0;
};

using GrpcStreamOutcome = std::variant<GrpcStreamCompletion, GrpcFailure>;

class GrpcCallHandle {
 public:
  GrpcCallHandle() = default;
  GrpcCallHandle(GrpcCallHandle&&) noexcept = default;
  GrpcCallHandle& operator=(GrpcCallHandle&&) noexcept = default;
  GrpcCallHandle(const GrpcCallHandle&) = delete;
  GrpcCallHandle& operator=(const GrpcCallHandle&) = delete;
  ~GrpcCallHandle();

  bool valid() const noexcept { return state_ != nullptr; }
  void cancel() noexcept;
  void resume() noexcept;
  void detach() noexcept;

 private:
  friend class GrpcClient;
  struct State;
  explicit GrpcCallHandle(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

class GrpcClientStream {
 public:
  GrpcClientStream() = default;
  GrpcClientStream(GrpcClientStream&&) noexcept = default;
  GrpcClientStream& operator=(GrpcClientStream&&) noexcept = default;
  GrpcClientStream(const GrpcClientStream&) = delete;
  GrpcClientStream& operator=(const GrpcClientStream&) = delete;
  ~GrpcClientStream();

  bool valid() const noexcept { return state_ != nullptr; }
  bool send(const GrpcMessage& message);
  bool half_close();
  void cancel() noexcept;
  void detach() noexcept;
#if SP_BUILD_THREADS
  GrpcUnaryOutcome join();
#endif

 private:
  friend class GrpcClient;
  struct State;
  explicit GrpcClientStream(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

class GrpcBidiStream {
 public:
  GrpcBidiStream() = default;
  GrpcBidiStream(GrpcBidiStream&&) noexcept = default;
  GrpcBidiStream& operator=(GrpcBidiStream&&) noexcept = default;
  GrpcBidiStream(const GrpcBidiStream&) = delete;
  GrpcBidiStream& operator=(const GrpcBidiStream&) = delete;
  ~GrpcBidiStream();

  bool valid() const noexcept { return state_ != nullptr; }
  bool send(const GrpcMessage& message);
  bool half_close();
  void resume() noexcept;
  void cancel() noexcept;
  void detach() noexcept;
#if SP_BUILD_THREADS
  GrpcStreamOutcome join();
#endif

 private:
  friend class GrpcClient;
  struct State;
  explicit GrpcBidiStream(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

struct ServerStreamCallbacks {
  std::function<void(const std::vector<transport::Header>&)> on_head;
  // Returning false pauses delivery until GrpcCallHandle::resume().
  std::function<bool(const GrpcMessage&)> on_message;
  // Exactly once. Required.
  std::function<void(const GrpcStreamOutcome&)> on_done;
};

struct BidiStreamCallbacks {
  std::function<void(const std::vector<transport::Header>&)> on_head;
  // Returning false pauses delivery until GrpcBidiStream::resume().
  std::function<bool(const GrpcMessage&)> on_message;
  // Exactly once. Required.
  std::function<void(const GrpcStreamOutcome&)> on_done;
};

class GrpcClient {
 public:
  // Host-seam constructor (libcurl-free): sp_grpc alone never pulls libcurl or libnghttp2.
  GrpcClient(ValidatedGrpcDescriptor descriptor,
             ClientOptions options,
             std::shared_ptr<runtime::HostTransport> transport,
             std::shared_ptr<transport::H2StreamTransport> h2_transport = nullptr);
  ~GrpcClient();
  GrpcClient(const GrpcClient&) = delete;
  GrpcClient& operator=(const GrpcClient&) = delete;

  const ValidatedGrpcDescriptor& descriptor() const noexcept { return descriptor_; }
  const ClientOptions& options() const noexcept { return options_; }

  // Asynchronous Unary RPC.
  GrpcCallHandle unary_async(std::string_view method_path,
                             const GrpcMessage& request,
                             std::function<void(const GrpcUnaryOutcome&)> on_done,
                             CallOptions call_options = {});

#if SP_BUILD_THREADS
  // Blocking Unary RPC (refused with Misuse if called from transport I/O threads).
  GrpcUnaryOutcome unary(std::string_view method_path,
                         const GrpcMessage& request,
                         CallOptions call_options = {});
#endif

  // Asynchronous Server-Streaming RPC.
  GrpcCallHandle server_stream(std::string_view method_path,
                               const GrpcMessage& request,
                               ServerStreamCallbacks callbacks,
                               CallOptions call_options = {});

  // Full-duplex Client-Streaming & Bidirectional-Streaming RPCs (require H2StreamTransport).
  GrpcClientStream open_client_stream(std::string_view method_path,
                                      std::function<void(const GrpcUnaryOutcome&)> on_done,
                                      CallOptions call_options = {});

  GrpcBidiStream open_bidi_stream(std::string_view method_path,
                                  BidiStreamCallbacks callbacks,
                                  CallOptions call_options = {});

 private:
  GrpcCallHandle start_unary_or_server_stream(std::string_view method_path,
                                              RpcKind expected_kind,
                                              const GrpcMessage& request,
                                              ServerStreamCallbacks callbacks,
                                              CallOptions call_options);

  ValidatedGrpcDescriptor descriptor_;
  ClientOptions options_;
  std::shared_ptr<runtime::HostTransport> transport_;
  std::shared_ptr<transport::H2StreamTransport> h2_transport_;
};

// Convenience factory implemented by SchemaProvider::transport (libcurl + optional nghttp2 backend).
std::shared_ptr<GrpcClient> make_client(ValidatedGrpcDescriptor descriptor,
                                        ClientOptions options,
                                        transport::TransportOptions transport_options = {});

}  // namespace sp::grpc
