#include "grpc/client.h"
#include "grpc/descriptor.h"
#include "grpc/value.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {

std::string make_minimal_bundle() {
  return R"({)"
         R"("enums":[],)"
         R"("messages":[)"
         R"({"fields":[{"cardinality":"singular","json_name":"text","name":"text","number":1,"oneof_index":-1,"packed":false,"presence":"implicit","type":"string","type_index":-1}],"map_entry":false,"name":"pkg.EchoReq","oneofs":[],"syntax":"proto3"},)"
         R"({"fields":[{"cardinality":"singular","json_name":"text","name":"text","number":1,"oneof_index":-1,"packed":false,"presence":"implicit","type":"string","type_index":-1}],"map_entry":false,"name":"pkg.EchoResp","oneofs":[],"syntax":"proto3"})"
         R"(],)"
         R"("metadata_allowlist":["x-trace"],)"
         R"("services":[{"methods":[{"client_streaming":false,"input_index":0,"name":"Echo","output_index":1,"path":"/pkg.Svc/Echo","server_streaming":false}],"name":"pkg.Svc"}],)"
         R"("version":1)"
         R"(})";
}

class InMemoryTransport final : public sp::runtime::HostTransport {
 public:
  class Attempt final : public sp::runtime::HostAttempt {
   public:
    void cancel() noexcept override {}
    void resume() noexcept override {}
  };

  std::unique_ptr<sp::runtime::HostAttempt> start(sp::transport::HttpRequest,
                                                  sp::transport::Callbacks cb) override {
    if (cb.on_head) {
      sp::transport::ResponseHead head;
      head.status = 200;
      head.version = sp::transport::ResponseVersion::Http2;
      head.headers.push_back({"content-type", "application/grpc"});
      cb.on_head(head);
    }
    if (cb.on_trailers) {
      cb.on_trailers({{"grpc-status", "0"}});
    }
    if (cb.on_done) {
      sp::transport::Result res;
      res.status = sp::transport::Status::Completed;
      res.http_status = 200;
      res.attempt.reached = sp::transport::Stage::ResponseStarted;
      res.trailers = {{"grpc-status", "0"}};
      cb.on_done(res);
    }
    return std::make_unique<Attempt>();
  }

  void shutdown() noexcept override {}
};

bool check_linux_maps() {
#ifdef __linux__
  std::ifstream maps("/proc/self/maps");
  if (!maps) {
    std::cerr << "failed to open /proc/self/maps\n";
    return false;
  }
  const std::string_view forbidden[] = {
      "libcurl", "libcrypto", "libssl", "libprotobuf", "libgrpc", "libnghttp2"};
  std::string line;
  while (std::getline(maps, line)) {
    for (const auto lib : forbidden) {
      if (line.find(lib) != std::string::npos) {
        std::cerr << "forbidden shared library mapped by sp_grpc consumer: " << line << "\n";
        return false;
      }
    }
  }
#endif
  return true;
}

}  // namespace

int main() {
  auto loaded = sp::grpc::load_schema_bundle(make_minimal_bundle());
  if (!std::holds_alternative<sp::grpc::ValidatedGrpcDescriptor>(loaded)) {
    std::cerr << "bundle load failed\n";
    return 1;
  }
  auto desc = std::get<sp::grpc::ValidatedGrpcDescriptor>(std::move(loaded));

  sp::grpc::ClientOptions opts;
  opts.base_url = "https://example.invalid";
  auto transport = std::make_shared<InMemoryTransport>();
  sp::grpc::GrpcClient client(desc, std::move(opts), transport);

  sp::grpc::GrpcMessage req;
  req.fields.emplace(1u, sp::grpc::GrpcScalar{std::string("ok")});
  bool done = false;
  client.unary_async(
      "/pkg.Svc/Echo",
      req,
      [&](const sp::grpc::GrpcUnaryOutcome& outcome) {
        done = true;
        if (!std::holds_alternative<sp::grpc::GrpcFailure>(outcome)) {
          std::cerr << "expected failure for empty mock payload\n";
        }
      });
  if (!done) {
    std::cerr << "expected unary callback to fire\n";
    return 1;
  }
  if (!check_linux_maps()) return 1;
  return 0;
}
