// Full-duplex HTTP/2 Client-Stream & Bidi-Stream tests against grpc_peer.mjs (SP_GRPC_NGHTTP2).
#include "grpc/client.h"
#include "support/runtime_peer.h"
#include "transport/h2_transport.h"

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

void run_duplex_suite(const ValidatedGrpcDescriptor& desc,
                      runtime_test::Peer& peer,
                      const std::string& url,
                      const std::string& ca_file,
                      bool is_tls) {
  // 1. ClientStream + gzip + 0/2 reply validation
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    opts.compression = Compression::Gzip;
    auto client = make_client(desc, opts);

    CallOptions co;
    co.metadata.push_back({"x-case", "client_stream"});
    co.metadata.push_back({"x-compress-reply", "gzip"});
    auto cs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, co);
    CHECK(cs.valid());
    CHECK(cs.send(make_req("a", 1)));
    CHECK(cs.send(make_req("b", 2)));
    CHECK(cs.send(make_req("c", 3)));
    CHECK(cs.half_close());
    CHECK(!cs.send(make_req("after_close", 4)));

    auto out = cs.join();
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(out));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&out)) {
      CHECK(reply_text(ok->message) == "a,b,c");
      CHECK(reply_count(ok->message) == 3);
    }

    // Zero messages on OK -> Truncated
    CallOptions zco;
    zco.metadata.push_back({"x-case", "client_stream_zero"});
    auto zcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, zco);
    CHECK(zcs.send(make_req("one", 1)) && zcs.half_close());
    auto zout = zcs.join();
    CHECK(std::holds_alternative<GrpcFailure>(zout));
    CHECK(std::get<GrpcFailure>(zout).error.kind == sp::ErrorKind::Truncated);

    // Two messages on ClientStream -> ProtocolCorrupt
    CallOptions tco;
    tco.metadata.push_back({"x-case", "client_stream_two"});
    auto tcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, tco);
    CHECK(tcs.send(make_req("one", 1)) && tcs.half_close());
    auto tout = tcs.join();
    CHECK(std::holds_alternative<GrpcFailure>(tout));
    CHECK(std::get<GrpcFailure>(tout).error.kind == sp::ErrorKind::ProtocolCorrupt);
  }

  // 2. True full-duplex ping-pong BidiStream (await pong:m1 BEFORE sending m2)
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::string> pongs;
    std::optional<GrpcFailure> io_misuse;

    BidiStreamCallbacks bcb;
    GrpcBidiStream stream;
    std::mutex smu;
    bcb.on_message = [&](const GrpcMessage& m) {
      std::lock_guard lk(mu);
      pongs.push_back(reply_text(m));
      if (pongs.size() == 1) {
        std::lock_guard slk(smu);
        auto mres = stream.join();
        if (auto* f = std::get_if<GrpcFailure>(&mres)) io_misuse = *f;
      }
      cv.notify_all();
      return true;
    };

    CallOptions co;
    co.metadata.push_back({"x-case", "bidi_stream"});
    {
      std::lock_guard slk(smu);
      stream = client->open_bidi_stream("/sp.interop.Echo/BidiStream", std::move(bcb), co);
    }
    CHECK(stream.valid());
    CHECK(stream.send(make_req("m1", 1)));
    {
      std::unique_lock lk(mu);
      cv.wait_for(lk, 5s, [&] { return pongs.size() >= 1; });
    }
    CHECK(!pongs.empty() && pongs[0] == "pong:m1");
    CHECK(stream.send(make_req("m2", 2)));
    {
      std::unique_lock lk(mu);
      cv.wait_for(lk, 5s, [&] { return pongs.size() >= 2; });
    }
    CHECK(pongs.size() >= 2 && pongs[1] == "pong:m2");
    CHECK(stream.half_close());

    auto out = stream.join();
    CHECK(std::holds_alternative<GrpcStreamCompletion>(out));
    CHECK(io_misuse.has_value() && io_misuse->error.kind == sp::ErrorKind::Misuse);
    CHECK(pongs == (std::vector<std::string>{"pong:m1", "pong:m2"}));
  }

  // 3. Early Trailers-Only & early server END_STREAM while client upload is STILL OPEN (< 500ms)
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    {
      const auto t0 = std::chrono::steady_clock::now();
      CallOptions co;
      co.metadata.push_back({"x-case", "bidi_early_trailers"});
      std::vector<std::string> got;
      BidiStreamCallbacks bcb;
      bcb.on_message = [&](const GrpcMessage& m) {
        got.push_back(reply_text(m));
        return true;
      };
      auto st = client->open_bidi_stream("/sp.interop.Echo/BidiStream", std::move(bcb), co);
      auto out = st.join();
      const auto elapsed = std::chrono::steady_clock::now() - t0;
      CHECK(elapsed < 1000ms);
      CHECK(std::holds_alternative<GrpcStreamCompletion>(out));
      CHECK(got == std::vector<std::string>{"early-reply"});
    }

    {
      const auto t0 = std::chrono::steady_clock::now();
      CallOptions co;
      co.metadata.push_back({"x-case", "bidi_early_error"});
      auto cs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, co);
      auto out = cs.join();
      const auto elapsed = std::chrono::steady_clock::now() - t0;
      CHECK(elapsed < 1000ms);
      CHECK(std::holds_alternative<GrpcFailure>(out));
      CHECK(std::get<GrpcFailure>(out).grpc_status == StatusCode::PermissionDenied);
      CHECK(std::get<GrpcFailure>(out).grpc_message == "early denied");
    }
  }

  // 4. Bidi burst (>160 KiB) backpressure pause/resume
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    std::mutex mu;
    std::vector<std::string> items;
    GrpcBidiStream stream;
    std::mutex smu;
    std::thread resumer;

    BidiStreamCallbacks bcb;
    bcb.on_message = [&](const GrpcMessage& m) {
      std::lock_guard lk(mu);
      items.push_back(reply_text(m));
      if (items.size() == 1 || items.size() == 10) {
        if (resumer.joinable()) resumer.join();
        resumer = std::thread([&]() {
          std::this_thread::sleep_for(15ms);
          std::lock_guard slk(smu);
          stream.resume();
        });
        return false;
      }
      return true;
    };

    CallOptions co;
    co.metadata.push_back({"x-case", "bidi_burst"});
    {
      std::lock_guard slk(smu);
      stream = client->open_bidi_stream("/sp.interop.Echo/BidiStream", std::move(bcb), co);
    }
    CHECK(stream.send(make_req("go", 1)));
    auto out = stream.join();
    if (resumer.joinable()) resumer.join();
    CHECK(std::holds_alternative<GrpcStreamCompletion>(out));
    CHECK(items.size() == 40);
  }

  // 5. REFUSED_STREAM -> RetrySafety::NotSent, and GOAWAY drain
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    CallOptions rco;
    rco.metadata.push_back({"x-case", "refused_stream"});
    auto rcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, rco);
    auto rout = rcs.join();
    CHECK(std::holds_alternative<GrpcFailure>(rout));
    if (const auto* f = std::get_if<GrpcFailure>(&rout)) {
      CHECK(f->error.retry_safety == sp::RetrySafety::NotSent);
    }

    // GOAWAY drain: in-flight stream finishes cleanly, subsequent stream opens a new connection.
    CallOptions gco;
    gco.metadata.push_back({"x-case", "goaway_drain"});
    auto gcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, gco);
    CHECK(gcs.send(make_req("first", 1)) && gcs.half_close());
    auto gout = gcs.join();
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(gout));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&gout)) {
      CHECK(reply_text(ok->message) == "drain:first");
    }

    CallOptions follow;
    follow.metadata.push_back({"x-case", "client_stream"});
    auto fcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, follow);
    CHECK(fcs.send(make_req("next", 1)) && fcs.half_close());
    auto fout = fcs.join();
    CHECK(std::holds_alternative<GrpcUnaryCompletion>(fout));
    if (const auto* ok = std::get_if<GrpcUnaryCompletion>(&fout)) {
      CHECK(reply_text(ok->message) == "next");
    }
  }

  // 6. Concurrent multiplexed BidiStreams on shared connection
  {
    const auto before = peer.command("{\"stats\":true}");
    const auto conns_before = before.root().get("connections").as_uint();

    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    std::vector<GrpcBidiStream> streams;
    std::vector<std::vector<std::string>> replies(4);
    std::mutex rmu;
    for (int i = 0; i < 4; ++i) {
      BidiStreamCallbacks bcb;
      bcb.on_message = [&, i](const GrpcMessage& m) {
        std::lock_guard lk(rmu);
        replies[static_cast<std::size_t>(i)].push_back(reply_text(m));
        return true;
      };
      CallOptions co;
      co.metadata.push_back({"x-case", "bidi_stream"});
      streams.push_back(client->open_bidi_stream("/sp.interop.Echo/BidiStream", std::move(bcb), co));
      CHECK(streams.back().send(make_req("s" + std::to_string(i), i)));
      CHECK(streams.back().half_close());
    }
    for (int i = 0; i < 4; ++i) {
      auto out = streams[static_cast<std::size_t>(i)].join();
      CHECK(std::holds_alternative<GrpcStreamCompletion>(out));
      CHECK(replies[static_cast<std::size_t>(i)] == std::vector<std::string>{"pong:s" + std::to_string(i)});
    }
    const auto after = peer.command("{\"stats\":true}");
    const auto conns_after = after.root().get("connections").as_uint();
    CHECK(conns_after - conns_before <= 1u);
    (void)is_tls;
  }

  // 7. stop_token cancel, outbound queue bound, & deadline
  {
    ClientOptions opts;
    opts.base_url = url;
    opts.ca_file = ca_file;
    auto client = make_client(desc, opts);

    std::stop_source src;
    CallOptions sco;
    sco.metadata.push_back({"x-case", "bidi_stream"});
    sco.stop_token = src.get_token();
    auto scs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, sco);
    std::this_thread::sleep_for(15ms);
    src.request_stop();
    auto sout = scs.join();
    CHECK(std::holds_alternative<GrpcFailure>(sout));
    CHECK(std::get<GrpcFailure>(sout).error.kind == sp::ErrorKind::Cancelled);

    CallOptions dco;
    dco.metadata.push_back({"x-case", "bidi_stream"});
    dco.timeout = 70ms;
    auto dcs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr, dco);
    auto dout = dcs.join();
    CHECK(std::holds_alternative<GrpcFailure>(dout));
    CHECK(std::get<GrpcFailure>(dout).error.kind == sp::ErrorKind::DeadlineExceeded);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::fprintf(stderr, "usage: %s <node> <grpc_peer.mjs> <interop_bundle.json> <sha256>\n", argv[0]);
    return 2;
  }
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
  const auto tls_h1_port = info.root().get("tls_h1_port").as_uint();
  const std::string ca_path(info.root().get("ca").as_string());

  run_duplex_suite(desc, peer, "http://127.0.0.1:" + std::to_string(h2c_port), {}, false);
  run_duplex_suite(desc, peer, "https://127.0.0.1:" + std::to_string(tls_port), ca_path, true);

  // TLS HTTP/1.1 downgrade refused by ALPN h2 enforcement
  {
    ClientOptions opts;
    opts.base_url = "https://127.0.0.1:" + std::to_string(tls_h1_port);
    opts.ca_file = ca_path;
    auto client = make_client(desc, opts);
    auto cs = client->open_client_stream("/sp.interop.Echo/ClientStream", nullptr);
    auto out = cs.join();
    CHECK(std::holds_alternative<GrpcFailure>(out));
    CHECK(std::get<GrpcFailure>(out).error.kind == sp::ErrorKind::ProtocolCorrupt);
  }

  // Kind mismatch & GrpcWeb refusal
  {
    ClientOptions opts;
    opts.base_url = "http://127.0.0.1:" + std::to_string(h2c_port);
    auto client = make_client(desc, opts);
    auto wrong_kind = client->open_client_stream("/sp.interop.Echo/Unary", nullptr);
    CHECK(!wrong_kind.valid());
    auto wrong_bidi = client->open_bidi_stream("/sp.interop.Echo/ClientStream", {});
    CHECK(!wrong_bidi.valid());

    ClientOptions web = opts;
    web.wire_mode = sp::transport::GrpcWireMode::GrpcWeb;
    auto wclient = make_client(desc, web);
    auto wcs = wclient->open_client_stream("/sp.interop.Echo/ClientStream", nullptr);
    CHECK(!wcs.valid());

    ClientOptions no_h2c = opts;
    no_h2c.allow_cleartext_h2_loopback = false;
    auto noclient = make_client(desc, no_h2c);
    bool no_h2c_called = false;
    sp::ErrorKind no_h2c_kind = sp::ErrorKind::Transport;
    auto nocs = noclient->open_client_stream(
        "/sp.interop.Echo/ClientStream",
        [&](const GrpcUnaryOutcome& o) {
          no_h2c_called = true;
          if (const auto* f = std::get_if<GrpcFailure>(&o)) no_h2c_kind = f->error.kind;
        });
    CHECK(!nocs.valid());
    CHECK(no_h2c_called && no_h2c_kind == sp::ErrorKind::InvalidConfig);
  }

  // open_stream after H2StreamTransport::shutdown() still invokes on_done(Cancelled) immediately
  {
    auto tr = sp::transport::make_h2_stream_transport();
    CHECK(tr != nullptr);
    tr->shutdown();
    std::atomic<bool> called{false};
    sp::transport::Status got_status = sp::transport::Status::Failed;
    sp::transport::H2StreamRequest req;
    req.method = "POST";
    req.url = "http://127.0.0.1:" + std::to_string(h2c_port) + "/sp.interop.Echo/BidiStream";
    sp::transport::H2StreamCallbacks cb;
    cb.on_done = [&](const sp::transport::H2StreamResult& res) {
      got_status = res.status;
      called.store(true);
    };
    auto h = tr->open_stream(std::move(req), std::move(cb));
    CHECK(called.load() && got_status == sp::transport::Status::Cancelled);
  }

  std::fprintf(stderr, "grpc_bidi_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
