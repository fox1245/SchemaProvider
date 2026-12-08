// Bounded HTTP response trailer tests against tests/support/http_trailer_server.mjs.
#include "transport/http_transport.h"
#include "support/runtime_peer.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sp::transport;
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

struct Capture {
  ResponseHead head;
  bool head_seen = false;
  std::string body;
  std::vector<Header> cb_trailers;
  int cb_trailer_calls = 0;
  int done_calls = 0;
  bool throw_in_trailers = false;

  Callbacks callbacks() {
    Callbacks cb;
    cb.on_head = [this](const ResponseHead& h) {
      head = h;
      head_seen = true;
    };
    cb.on_body = [this](std::string_view chunk) {
      body.append(chunk);
      return true;
    };
    cb.on_trailers = [this](const std::vector<Header>& tr) {
      ++cb_trailer_calls;
      cb_trailers = tr;
      if (throw_in_trailers) throw std::runtime_error("trailer callback error");
    };
    cb.on_done = [this](const Result&) { ++done_calls; };
    return cb;
  }
};

std::string header_value(const std::vector<Header>& list, std::string_view name) {
  for (const auto& h : list) {
    if (h.name == name) return h.value;
  }
  return {};
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <node> <http_trailer_server.mjs>\n", argv[0]);
    return 2;
  }
  runtime_test::Peer peer(argv[1], argv[2]);
  const auto info = peer.command("{\"info\":true}");
  const auto tls_port = info.root().get("tls_port").as_uint();
  const std::string ca_path(info.root().get("ca").as_string());
  Transport transport;

  // 0. HTTPS ALPN h2 trailing HEADERS
  {
    Capture cap;
    HttpRequest req;
    req.url = "https://127.0.0.1:" + std::to_string(tls_port) + "/trailers";
    req.ca_file = ca_path;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = transport.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Completed);
    CHECK(r.http_status == 200);
    CHECK(r.attempt.version == ResponseVersion::Http2);
    CHECK(cap.body == "payload");
    CHECK(header_value(r.trailers, "grpc-status") == "0");
    CHECK(header_value(cap.cb_trailers, "grpc-message") == "ok");
  }

  // 1. Standard HTTP/2 trailing HEADERS
  {
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = transport.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Completed);
    CHECK(r.http_status == 200);
    CHECK(r.attempt.version == ResponseVersion::Http2);
    CHECK(cap.head_seen && cap.body == "payload");
    CHECK(cap.cb_trailer_calls == 1 && cap.done_calls == 1);
    CHECK(header_value(r.trailers, "grpc-status") == "0");
    CHECK(header_value(r.trailers, "grpc-message") == "ok");
    CHECK(header_value(cap.cb_trailers, "grpc-status") == "0");
    int trace_count = 0;
    for (const auto& h : r.trailers) {
      if (h.name == "x-trace") ++trace_count;
    }
    CHECK(trace_count == 2);
  }

  // 2. Trailers-Only (grpc-status in initial HEADERS with END_STREAM, 0 DATA bytes)
  {
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/trailers-only";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = transport.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Completed);
    CHECK(r.http_status == 200);
    CHECK(cap.head_seen && cap.body.empty());
    CHECK(header_value(cap.head.headers, "grpc-status") == "3");
    CHECK(header_value(cap.head.headers, "grpc-message") == "bad%20arg");
    CHECK(r.trailers.empty());
    CHECK(cap.cb_trailer_calls == 0 && cap.done_calls == 1);
  }

  // 3. Zero max_trailer_bytes still allows a response with NO trailers
  {
    TransportOptions opts;
    opts.max_trailer_bytes = 0;
    Transport zero_t(opts);
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/no-trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = zero_t.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Completed);
    CHECK(cap.body == "plain");
    CHECK(r.trailers.empty());
  }

  // 4. Zero max_trailer_bytes rejects non-empty trailers with ResponseTooLarge
  {
    TransportOptions opts;
    opts.max_trailer_bytes = 0;
    Transport zero_t(opts);
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = zero_t.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Failed && r.failure == FailureKind::ResponseTooLarge);
    CHECK(cap.cb_trailer_calls == 0 && cap.done_calls == 1);
  }

  // 5. Trailer overflow bound
  {
    TransportOptions opts;
    opts.max_trailer_bytes = 128;
    Transport small_t(opts);
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/big-trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = small_t.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Failed && r.failure == FailureKind::ResponseTooLarge);
    CHECK(cap.cb_trailer_calls == 0 && cap.done_calls == 1);
  }

  // 6. Exception inside on_trailers maps to CallbackError and still fires on_done once
  {
    Capture cap;
    cap.throw_in_trailers = true;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = transport.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Failed && r.failure == FailureKind::CallbackError);
    CHECK(cap.cb_trailer_calls == 1 && cap.done_calls == 1);
  }

  // 7. RST_STREAM before trailers fails as Truncated
  {
    Capture cap;
    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(peer.port) + "/rst-before-trailers";
    req.http_version = HttpVersion::Http2PriorKnowledge;
    req.deadline = std::chrono::steady_clock::now() + 10s;
    const Result r = transport.start(std::move(req), cap.callbacks()).join();
    CHECK(r.status == Status::Failed && r.failure == FailureKind::Truncated);
    CHECK(cap.cb_trailer_calls == 0 && cap.done_calls == 1);
  }

  std::fprintf(stderr, "http_trailer_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
