// Convenience factory linking SchemaProvider::transport so SchemaProvider::grpc remains libcurl-free.
#include "grpc/client.h"
#include "runtime/host.h"
#include "sp/build_config.h"
#include "transport/http_transport.h"
#if SP_BUILD_GRPC_NGHTTP2
#include "transport/h2_transport.h"
#endif

namespace sp::grpc {
namespace {

class CurlHostAttempt final : public runtime::HostAttempt {
 public:
  explicit CurlHostAttempt(transport::Operation op) : op_(std::move(op)) {}
  void cancel() noexcept override { op_.cancel(); }
  void resume() noexcept override { op_.resume(); }

 private:
  transport::Operation op_;
};

class CurlHostTransport final : public runtime::HostTransport {
 public:
  explicit CurlHostTransport(transport::TransportOptions opts)
      : transport_(std::make_unique<transport::Transport>(std::move(opts))) {}

  std::unique_ptr<runtime::HostAttempt> start(transport::HttpRequest req,
                                              transport::Callbacks cb) override {
    return std::make_unique<CurlHostAttempt>(transport_->start(std::move(req), std::move(cb)));
  }

  void shutdown() noexcept override { transport_.reset(); }

 private:
  std::unique_ptr<transport::Transport> transport_;
};

}  // namespace

std::shared_ptr<GrpcClient> make_client(ValidatedGrpcDescriptor descriptor,
                                        ClientOptions options,
                                        transport::TransportOptions transport_options) {
  if (options.limits.max_trailer_bytes > 0) {
    transport_options.max_trailer_bytes =
        std::min(transport_options.max_trailer_bytes, options.limits.max_trailer_bytes);
  }
  auto host = std::make_shared<CurlHostTransport>(std::move(transport_options));
  std::shared_ptr<transport::H2StreamTransport> h2;
#if SP_BUILD_GRPC_NGHTTP2
  h2 = transport::make_h2_stream_transport();
#endif
  return std::make_shared<GrpcClient>(std::move(descriptor), std::move(options), std::move(host), std::move(h2));
}

}  // namespace sp::grpc
