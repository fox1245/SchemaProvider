// Loopback integration tests for sp_grpc Unary, ServerStream, metadata/pinning,
// error mapping, status details, pause/resume backpressure, cancellation, and timeouts.
#include "grpc/client.h"
#include "support/runtime_peer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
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

GrpcMessage make_req(std::string text, std::int32_t count = 1) {
  GrpcMessage m;
  if (!text.empty()) m.fields.emplace(1u, GrpcScalar{std::move(text)});
  if (count != 0) m.fields.emplace(2u, GrpcScalar{count});
  return m;
}

std::string reply_text(const GrpcMessage& m) {
  const auto it = m.fields.find(1u);
  if (it == m.fields.end()) return {};
  return std::get<std::string>(std::get<GrpcScalar>(it->second));
}

std::int32_t reply_count(const GrpcMessage& m) {
  const auto it = m.fields.find(2u);
  if (it == m.fields.end()) return 0;
  return std::get<std::int32_t>(std::get<GrpcScalar>(it->second));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::fprintf(stderr, "usage: %s <node> <grpc_peer.mjs> <interop_bundle.json> <sha256>\n", argv[0]);
    return 2;
  }

  auto bad_pin = load_schema_bundle_file(argv[3], std::string(64, '0'));
  CHECK(std::holds_alternative<sp::descriptor::ConfigError>(bad_pin));

  auto loaded = load_schema_bundle_file(argv[3], argv[4]);
  if (!std::holds_alternative<ValidatedGrpcDescriptor>(loaded)) {
    std::fprintf(stderr, "bundle load failed\n");
    return 1;
  }
  const auto& desc = std::get<ValidatedGrpcDescriptor>(loaded);

  runtime_test::Peer peer(argv[1], argv[2]);
  const auto info = peer.command("{\"info\":true}");
  const auto h2c_port = info.root().get("port").as_uint();
  const auto tls_port = info.root().get("tls_port").as_uint();
  const auto h1_port = info.root().get("h1_port").as_uint();
  const auto tls_h1_port = info.root().get("tls_h1_port").as_uint();
  const std::string ca_path(info.root().get("ca").as_string());

  const std::string h2c_url = "http://127.0.0.1:" + std::to_string(h2c_port);
  const std::string tls_url = "https://127.0.0.1:" + std::to_string(tls_port);
  const std::string h1_url = "http://127.0.0.1:" + std::to_string(h1_port);
  const std::string tls_h1_url = "https://127.0.0.1:" + std::to_string(tls_h1_port);

  // 1. HTTPS TLS H2 Unary + gzip + metadata round-trip
  {
    ClientOptions opts;
    opts.base_url = tls_url;
    opts.ca_file = ca_path;
    opts.compression = Compression::Gzip;
    opts.limits.codec.max_message_bytes = 262144;
    auto client = make_client(desc, opts);

    CallOptions call;
    call.metadata.push_back({"x-trace", "abc"});
    call.metadata.push_back({"x-compress-reply", "gzip"});
    auto out = client->unary("/sp.interop.Echo/Unary", make_req("hello"), call);
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(out));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&out)) {
      CHECK(reply_text(ok->message) == "echo:hello");
      CHECK(reply_count(ok->message) == 7);
    }

    // Disallowed metadata header rejected
    CallOptions bad_meta;
    bad_meta.metadata.push_back({"x-forbidden", "1"});
    auto mfail = client->unary("/sp.interop.Echo/Unary", make_req("hi"), bad_meta);
    CHECK(std::holds_alternative<GrpcFailure>(mfail));
    CHECK(std::get<GrpcFailure>(mfail).error.kind == sp::ErrorKind::InvalidRequest);

    // Reserved header rejected
    CallOptions res_meta;
    res_meta.metadata.push_back({"grpc-status", "0"});
    auto rfail = client->unary("/sp.interop.Echo/Unary", make_req("hi"), res_meta);
    CHECK(std::holds_alternative<GrpcFailure>(rfail));

    // Kind mismatch: server_stream rejects Unary method; unary_async rejects ServerStream method
    ServerStreamCallbacks scb;
    scb.on_done = [&](const GrpcStreamOutcome& s) {
      CHECK(std::holds_alternative<GrpcFailure>(s) &&
            std::get<GrpcFailure>(s).error.kind == sp::ErrorKind::InvalidRequest);
    };
    client->server_stream("/sp.interop.Echo/Unary", make_req("x"), scb);
    auto u_bad = client->unary("/sp.interop.Echo/ServerStream", make_req("x"));
    CHECK(std::holds_alternative<GrpcFailure>(u_bad) &&
          std::get<GrpcFailure>(u_bad).error.kind == sp::ErrorKind::InvalidRequest);
  }

  // 2. Non-loopback http:// rejected cleanly
  {
    ClientOptions opts;
    opts.base_url = "http://api.example.com:8080";
    auto client = make_client(desc, opts);
    auto out = client->unary("/sp.interop.Echo/Unary", make_req("x"));
    CHECK(std::holds_alternative<GrpcFailure>(out));
    CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::InvalidConfig);
  }

  // 3. h2c Fault injection cases
  {
    ClientOptions opts;
    opts.base_url = h2c_url;
    opts.limits.max_frame_bytes = 65536;
    opts.limits.max_decompressed_message_bytes = 65536;
    opts.limits.max_trailer_bytes = 4096;
    auto client = make_client(desc, opts);

    auto run_case = [&](std::string c) -> GrpcUnaryOutcome {
      CallOptions co;
      co.metadata.push_back({"x-case", std::move(c)});
      return client->unary("/sp.interop.Echo/Unary", make_req("ping"), co);
    };

    // Trailers-Only + percent-decoded grpc-message
    {
      auto out = run_case("trailers_only");
      CHECK(std::holds_alternative<GrpcFailure>(out));
      const auto& f = std::get<GrpcFailure>(out);
      CHECK(f.grpc_status == StatusCode::PermissionDenied);
      CHECK(f.grpc_message == "denied 100%");
      CHECK(f.error.kind == sp::ErrorKind::Permission);
    }

    // DATA after Trailers-Only
    {
      auto out = run_case("data_after_trailers_only");
      CHECK(std::holds_alternative<GrpcFailure>(out));
      CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::ProtocolCorrupt);
    }

    // Missing grpc-status -> Truncated
    {
      auto out = run_case("missing_status");
      CHECK(std::holds_alternative<GrpcFailure>(out));
      CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::Truncated);
    }

    // Short LPM -> Truncated
    {
      auto out = run_case("short_lpm");
      CHECK(std::holds_alternative<GrpcFailure>(out));
      CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::Truncated);
    }

    // RST_STREAM after partial data -> OutputObserved
    {
      auto out = run_case("rst_after_head");
      CHECK(std::holds_alternative<GrpcFailure>(out));
      CHECK(std::get<GrpcFailure>(out).error.retry_safety == sp::RetrySafety::OutputObserved);
    }

    // Unary 0 or 2 messages
    {
      auto z = run_case("unary_zero_messages");
      CHECK(std::holds_alternative<GrpcFailure>(z));
      CHECK(std::get<GrpcFailure>(z).error.kind == sp::ErrorKind::Truncated);

      auto two = run_case("unary_two_messages");
      CHECK(std::holds_alternative<GrpcFailure>(two));
      CHECK(std::get<GrpcFailure>(two).error.kind == sp::ErrorKind::ProtocolCorrupt);
    }

    // Non-200 HTTP mapping
    {
      auto r429 = run_case("non_200_429");
      CHECK(std::holds_alternative<GrpcFailure>(r429));
      CHECK(std::get<GrpcFailure>(r429).grpc_status == StatusCode::Unavailable);
      CHECK(std::get<GrpcFailure>(r429).error.kind == sp::ErrorKind::Overloaded);
      CHECK(std::get<GrpcFailure>(r429).error.http_status == 429);

      auto r503 = run_case("non_200_503");
      CHECK(std::holds_alternative<GrpcFailure>(r503));
      CHECK(std::get<GrpcFailure>(r503).grpc_status == StatusCode::Unavailable);
      CHECK(std::get<GrpcFailure>(r503).error.http_status == 503);
    }

    // Compression / size limit guards
    {
      auto comp_id = run_case("compressed_without_encoding");
      CHECK(std::holds_alternative<GrpcFailure>(comp_id));
      CHECK(std::get<GrpcFailure>(comp_id).error.kind == sp::ErrorKind::ProtocolCorrupt);

      auto bomb = run_case("gzip_bomb");
      CHECK(std::holds_alternative<GrpcFailure>(bomb));
      CHECK(std::get<GrpcFailure>(bomb).error.kind == sp::ErrorKind::ResourceLimit);

      auto bigf = run_case("oversize_frame");
      CHECK(std::holds_alternative<GrpcFailure>(bigf));
      CHECK(std::get<GrpcFailure>(bigf).error.kind == sp::ErrorKind::ResourceLimit);

      ClientOptions small_tr = opts;
      small_tr.limits.max_trailer_bytes = 256;
      auto small_tr_client = make_client(desc, small_tr);
      CallOptions tr_co;
      tr_co.metadata.push_back({"x-case", "oversize_trailers"});
      auto bigt = small_tr_client->unary("/sp.interop.Echo/Unary", make_req("ping"), tr_co);
      CHECK(std::holds_alternative<GrpcFailure>(bigt));
      CHECK(std::get<GrpcFailure>(bigt).error.kind == sp::ErrorKind::ResourceLimit);
    }

    // google.rpc.Status rich error details (unpadded & padded base64)
    for (const char* name : {"error_details_unpadded", "error_details_padded"}) {
      auto det = run_case(name);
      CHECK(std::holds_alternative<GrpcFailure>(det));
      const auto& f = std::get<GrpcFailure>(det);
      CHECK(f.grpc_status == StatusCode::ResourceExhausted);
      CHECK(f.grpc_message == "quota hit!");
      CHECK(f.error.kind == sp::ErrorKind::QuotaExhausted);
      CHECK(f.details.has_value());
      if (f.details) {
        CHECK(f.details->error_infos.size() == 1);
        CHECK(f.details->error_infos[0].reason == "RATE_LIMIT");
        CHECK(f.details->error_infos[0].metadata.at("k") == "v");
        CHECK(f.details->retry_infos.size() == 1);
        CHECK(f.details->retry_infos[0].retry_delay == 2500ms);
        CHECK(f.details->quota_failures.size() == 1);
        CHECK(f.details->quota_failures[0].violations[0].subject == "user:demo");
        CHECK(f.details->other_details.size() == 1);
      }
      CHECK(f.error.retry_after == 2500ms);
    }
  }

  // 4. NativeGrpc refuses HTTP/1.1 TLS downgrade; GrpcWeb succeeds over H2 and H1
  {
    ClientOptions tls_h1;
    tls_h1.base_url = tls_h1_url;
    tls_h1.ca_file = ca_path;
    auto c1 = make_client(desc, tls_h1);
    auto out = c1->unary("/sp.interop.Echo/Unary", make_req("downgrade"));
    CHECK(std::holds_alternative<GrpcFailure>(out));
    CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::ProtocolCorrupt);

    // GrpcWeb over TLS H2 (ALPN h2) and HTTP/1.1, plus gzipped gRPC-Web trailers (0x81) & fail-closed grpc-web-text
    for (const auto& base : {tls_url, h1_url}) {
      ClientOptions web_opts;
      web_opts.base_url = base;
      web_opts.ca_file = ca_path;
      web_opts.wire_mode = sp::transport::GrpcWireMode::GrpcWeb;
      auto cw = make_client(desc, web_opts);
      CallOptions co;
      co.metadata.push_back({"x-case", "grpc_web"});
      auto wout = cw->unary("/sp.interop.Echo/Unary", make_req("hello"), co);
      CHECK(std::holds_alternative<GrpcUnaryCompletion>(wout));
      if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&wout)) {
        CHECK(reply_text(ok->message).find("hello") != std::string::npos);
      }
    }
    {
      ClientOptions web_opts;
      web_opts.base_url = tls_url;
      web_opts.ca_file = ca_path;
      web_opts.wire_mode = sp::transport::GrpcWireMode::GrpcWeb;
      auto cw = make_client(desc, web_opts);

      CallOptions gz_co;
      gz_co.metadata.push_back({"x-case", "grpc_web_gz_trailers"});
      auto gz_out = cw->unary("/sp.interop.Echo/Unary", make_req("gz"), gz_co);
      CHECK(std::holds_alternative<GrpcUnaryCompletion>(gz_out));
      if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&gz_out)) {
        CHECK(reply_text(ok->message) == "web-gz:gz");
        CHECK(reply_count(ok->message) == 11);
      }

      CallOptions txt_co;
      txt_co.metadata.push_back({"x-case", "grpc_web_text"});
      auto txt_out = cw->unary("/sp.interop.Echo/Unary", make_req("txt"), txt_co);
      CHECK(std::holds_alternative<GrpcFailure>(txt_out));
      if (const auto* f = std::get_if<GrpcFailure>(&txt_out)) {
        CHECK(f->error.kind == sp::ErrorKind::ProtocolCorrupt);
      }
    }
  }

  // 5. ServerStream + pause/resume backpressure + blocking unary() in I/O thread Misuse check
  for (const bool burst : {false, true}) {
    ClientOptions opts;
    opts.base_url = h2c_url;
    auto client = make_client(desc, opts);

    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::vector<std::string> msgs;
    std::optional<GrpcStreamOutcome> outcome;
    std::optional<GrpcFailure> io_thread_misuse;

    GrpcCallHandle handle;
    std::mutex hmu;
    std::thread resumer;

    ServerStreamCallbacks scb;
    scb.on_message = [&](const GrpcMessage& m) {
      std::lock_guard lk(mu);
      msgs.push_back(reply_text(m));
      if (msgs.size() == 1 || (burst && msgs.size() == 2)) {
        if (msgs.size() == 1) {
          auto mis = client->unary("/sp.interop.Echo/Unary", make_req("inner"));
          if (auto* f = std::get_if<GrpcFailure>(&mis)) io_thread_misuse = *f;
        }
        if (resumer.joinable()) resumer.join();
        resumer = std::thread([&]() {
          std::this_thread::sleep_for(15ms);
          std::lock_guard hlk(hmu);
          handle.resume();
        });
        return false;
      }
      return true;
    };
    scb.on_done = [&](const GrpcStreamOutcome& s) {
      std::lock_guard lk(mu);
      outcome = s;
      done = true;
      cv.notify_all();
    };

    CallOptions co;
    co.metadata.push_back({"x-case", "server_stream"});
    co.metadata.push_back({"x-count", "4"});
    co.metadata.push_back({"x-delay-ms", "1"});
    if (burst) co.metadata.push_back({"x-burst", "1"});
    {
      std::lock_guard hlk(hmu);
      handle = client->server_stream("/sp.interop.Echo/ServerStream", make_req("s"), std::move(scb), co);
    }

    {
      std::unique_lock lk(mu);
      cv.wait_for(lk, 10s, [&] { return done; });
    }
    if (resumer.joinable()) resumer.join();
    CHECK(done);
    CHECK(io_thread_misuse.has_value() && io_thread_misuse->error.kind == sp::ErrorKind::Misuse);
    CHECK(outcome.has_value() && std::holds_alternative<GrpcStreamCompletion>(*outcome));
    CHECK(msgs == (std::vector<std::string>{"s#0", "s#1", "s#2", "s#3"}));
  }

  // 6. Cancellation (stop_token) & DeadlineExceeded on stalled stream
  {
    ClientOptions opts;
    opts.base_url = h2c_url;
    auto client = make_client(desc, opts);

    // stop_token cancellation
    std::stop_source src;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::optional<GrpcStreamOutcome> outcome;
    ServerStreamCallbacks scb;
    scb.on_done = [&](const GrpcStreamOutcome& s) {
      std::lock_guard lk(mu);
      outcome = s;
      done = true;
      cv.notify_all();
    };
    CallOptions co;
    co.metadata.push_back({"x-case", "stall_forever"});
    co.stop_token = src.get_token();
    auto h = client->server_stream("/sp.interop.Echo/ServerStream", make_req("st"), std::move(scb), co);
    std::this_thread::sleep_for(25ms);
    src.request_stop();
    {
      std::unique_lock lk(mu);
      cv.wait_for(lk, 5s, [&] { return done; });
    }
    CHECK(done && outcome && std::holds_alternative<GrpcFailure>(*outcome));
    CHECK(std::get<GrpcFailure>(*outcome).error.kind == sp::ErrorKind::Cancelled);

    // DeadlineExceeded
    CallOptions dco;
    dco.metadata.push_back({"x-case", "stall_forever"});
    dco.timeout = 80ms;
    auto dout = client->unary("/sp.interop.Echo/Unary", make_req("dl"), dco);
    CHECK(std::holds_alternative<GrpcFailure>(dout));
    CHECK(std::get<GrpcFailure>(dout).error.kind == sp::ErrorKind::DeadlineExceeded);
  }

  std::fprintf(stderr, "grpc_client_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
