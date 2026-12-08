// Real gRPC C++ server loopback interop test (Stage 2a: Unary & ServerStream).
#include "grpc/client.h"
#include "interop.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace sp::grpc;
using namespace std::chrono_literals;

namespace {

int failures = 0;
#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      ++failures;                                                                        \
      std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                                    \
  } while (0)

class EchoServiceImpl final : public sp::interop::Echo::Service {
 public:
  grpc::Status Unary(grpc::ServerContext* ctx,
                     const sp::interop::EchoRequest* req,
                     sp::interop::EchoReply* resp) override {
    if (req->message() == "fail_with_details") {
      ctx->AddTrailingMetadata("grpc-status-details-bin", "\x08\x07\x12\x06" "denied");
      return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "no access");
    }
    if (req->message() == "gzip_reply") {
      ctx->set_compression_algorithm(GRPC_COMPRESS_GZIP);
    }
    resp->set_message("srv:" + req->message());
    resp->set_count(req->count() + 10);
    return grpc::Status::OK;
  }

  grpc::Status ServerStream(grpc::ServerContext*,
                            const sp::interop::EchoRequest* req,
                            grpc::ServerWriter<sp::interop::EchoReply>* writer) override {
    for (int i = 0; i < req->count(); ++i) {
      sp::interop::EchoReply item;
      item.set_message(req->message() + "#" + std::to_string(i));
      item.set_count(i);
      if (!writer->Write(item)) break;
    }
    return grpc::Status::OK;
  }
};

GrpcMessage make_req(std::string text, std::int32_t count) {
  GrpcMessage m;
  m.fields.emplace(1u, GrpcScalar{std::move(text)});
  m.fields.emplace(2u, GrpcScalar{count});
  return m;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <interop_bundle.json> <sha256>\n", argv[0]);
    return 2;
  }
  auto loaded = load_schema_bundle_file(argv[1], argv[2]);
  if (!std::holds_alternative<ValidatedGrpcDescriptor>(loaded)) {
    std::fprintf(stderr, "bundle load failed\n");
    return 1;
  }
  const auto& desc = std::get<ValidatedGrpcDescriptor>(loaded);

  EchoServiceImpl service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  if (!server || port <= 0) {
    std::fprintf(stderr, "failed to start grpc::Server\n");
    return 1;
  }

  ClientOptions opts;
  opts.base_url = "http://127.0.0.1:" + std::to_string(port);
  opts.compression = Compression::Gzip;
  auto client = make_client(desc, opts);

  // 1. Unary OK (with gzip request)
  {
    auto out = client->unary("/sp.interop.Echo/Unary", make_req("hello", 5));
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(out));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&out)) {
      CHECK(std::get<std::string>(std::get<GrpcScalar>(ok->message.fields.at(1u))) == "srv:hello");
      CHECK(std::get<std::int32_t>(std::get<GrpcScalar>(ok->message.fields.at(2u))) == 15);
    }
  }

  // 2. Unary server gzip reply
  {
    auto out = client->unary("/sp.interop.Echo/Unary", make_req("gzip_reply", 1));
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(out));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&out)) {
      CHECK(std::get<std::string>(std::get<GrpcScalar>(ok->message.fields.at(1u))) == "srv:gzip_reply");
    }
  }

  // 3. Error + details-bin
  {
    auto out = client->unary("/sp.interop.Echo/Unary", make_req("fail_with_details", 0));
    CHECK(std::holds_alternative<GrpcFailure>(out));
    if (const auto* f = std::get_if<GrpcFailure>(&out)) {
      CHECK(f->grpc_status == StatusCode::PermissionDenied);
      CHECK(f->grpc_message == "no access");
      CHECK(f->details.has_value() && f->details->code == 7 && f->details->message == "denied");
    }
  }

  // 4. ServerStream
  {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::vector<std::string> items;
    std::optional<GrpcStreamOutcome> outcome;

    ServerStreamCallbacks scb;
    scb.on_message = [&](const GrpcMessage& m) {
      std::lock_guard lk(mu);
      items.push_back(std::get<std::string>(std::get<GrpcScalar>(m.fields.at(1u))));
      return true;
    };
    scb.on_done = [&](const GrpcStreamOutcome& s) {
      std::lock_guard lk(mu);
      outcome = s;
      done = true;
      cv.notify_all();
    };
    auto h = client->server_stream("/sp.interop.Echo/ServerStream", make_req("item", 5), std::move(scb));
    std::unique_lock lk(mu);
    cv.wait_for(lk, 10s, [&] { return done; });
    CHECK(done && outcome && std::holds_alternative<GrpcStreamCompletion>(*outcome));
    CHECK(items == (std::vector<std::string>{"item#0", "item#1", "item#2", "item#3", "item#4"}));
  }

  client.reset();
  server->Shutdown();
  std::fprintf(stderr, "grpc_cpp_interop_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
