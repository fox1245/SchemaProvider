// Pure sp_wire tests for GrpcFramer (LPM & gRPC-Web trailers) and Protobuf TLV codec.
#include "transport/grpc_frame.h"
#include "transport/protobuf_tlv.h"
#include "transport/ws_frame.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sp::transport;
namespace pb = sp::transport::pb;

namespace {
int failures = 0;
#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      ++failures;                                                                        \
      std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                                    \
  } while (0)

struct RecordedFrame {
  GrpcFrameKind kind;
  bool compressed;
  std::string payload;
  bool operator==(const RecordedFrame&) const = default;
};

void test_grpc_framer_partition_invariance() {
  std::string wire;
  CHECK(encode_grpc_frame("", false, 1024, wire));             // L == 0 empty message
  CHECK(encode_grpc_frame("hello", false, 1024, wire));
  CHECK(encode_grpc_frame("compressed-ish", true, 1024, wire));
  // Append gRPC-Web 0x80 trailer frame manually
  const std::string tr = "grpc-status: 0\r\ngrpc-message: ok\r\n";
  wire.push_back(static_cast<char>(0x80));
  wire.push_back(0);
  wire.push_back(0);
  wire.push_back(0);
  wire.push_back(static_cast<char>(tr.size()));
  wire.append(tr);

  std::vector<RecordedFrame> expected{
      {GrpcFrameKind::Message, false, ""},
      {GrpcFrameKind::Message, false, "hello"},
      {GrpcFrameKind::Message, true, "compressed-ish"},
      {GrpcFrameKind::Trailers, false, tr},
  };

  auto run_chunked = [&](std::size_t step, bool random_splits) {
    GrpcFramer framer(GrpcWireMode::GrpcWeb, {1024, 4096});
    std::vector<RecordedFrame> got;
    std::mt19937 rng(42);
    std::size_t pos = 0;
    while (pos < wire.size()) {
      const std::size_t n = random_splits ? std::min<std::size_t>(wire.size() - pos, (rng() % 7) + 1)
                                          : std::min<std::size_t>(wire.size() - pos, step);
      CHECK(framer.feed(std::string_view(wire).substr(pos, n), [&](const GrpcFrame& f) {
        got.push_back({f.kind, f.compressed, std::string(f.payload)});
        return true;
      }));
      pos += n;
    }
    CHECK(framer.finish());
    CHECK(framer.error() == GrpcFrameError::None);
    CHECK(got == expected);
  };

  run_chunked(wire.size(), false);
  run_chunked(1, false);
  run_chunked(2, false);
  run_chunked(3, false);
  run_chunked(5, false);
  run_chunked(0, true);
}

void test_grpc_framer_errors_and_misuse() {
  // Invalid flag in NativeGrpc (0x80 rejected)
  {
    GrpcFramer f(GrpcWireMode::NativeGrpc);
    std::string bad("\x80\x00\x00\x00\x00", 5);
    CHECK(!f.feed(bad, [](const GrpcFrame&) { return true; }));
    CHECK(f.error() == GrpcFrameError::InvalidFlag);
  }
  // Message after Trailers rejected in GrpcWeb
  {
    GrpcFramer f(GrpcWireMode::GrpcWeb);
    std::string bad("\x80\x00\x00\x00\x00\x00\x00\x00\x00\x00", 10);
    CHECK(!f.feed(bad, [](const GrpcFrame&) { return true; }));
    CHECK(f.error() == GrpcFrameError::InvalidFlag);
  }
  // FrameTooLarge including 0xffffffff
  {
    GrpcFramer f(GrpcWireMode::NativeGrpc, {16, 1024});
    std::string big("\x00\xff\xff\xff\xff", 5);
    CHECK(!f.feed(big, [](const GrpcFrame&) { return true; }));
    CHECK(f.error() == GrpcFrameError::FrameTooLarge);
  }
  // StreamTooLarge
  {
    GrpcFramer f(GrpcWireMode::NativeGrpc, {64, 10});
    std::string wire;
    CHECK(encode_grpc_frame("123456", false, 64, wire));
    CHECK(!f.feed(wire, [](const GrpcFrame&) { return true; }));
    CHECK(f.error() == GrpcFrameError::StreamTooLarge);
  }
  // Truncated at partial header (1..4) and partial payload
  for (std::size_t cut = 1; cut <= 7; ++cut) {
    GrpcFramer f;
    std::string wire;
    CHECK(encode_grpc_frame("abc", false, 64, wire));
    CHECK(f.feed(std::string_view(wire).substr(0, cut), [](const GrpcFrame&) { return true; }));
    CHECK(f.has_pending_bytes());
    CHECK(!f.finish());
    CHECK(f.error() == GrpcFrameError::Truncated);
  }
  // Sink false stops cleanly with Error::None
  {
    GrpcFramer f;
    std::string wire;
    CHECK(encode_grpc_frame("a", false, 64, wire));
    CHECK(encode_grpc_frame("b", false, 64, wire));
    int count = 0;
    CHECK(!f.feed(wire, [&](const GrpcFrame&) {
      ++count;
      return false;
    }));
    CHECK(count == 1 && f.stopped() && f.error() == GrpcFrameError::None);
    CHECK(f.finish());
  }
  // Re-entrant feed -> Misuse; empty sink -> Misuse; throwing sink stops
  {
    GrpcFramer f;
    std::string wire;
    CHECK(encode_grpc_frame("a", false, 64, wire));
    CHECK(!f.feed(wire, GrpcFramer::Sink{}));
    CHECK(f.error() == GrpcFrameError::Misuse);
  }
  {
    GrpcFramer f;
    std::string wire;
    CHECK(encode_grpc_frame("a", false, 64, wire));
    CHECK(!f.feed(wire, [&](const GrpcFrame&) { return f.feed(wire, [](const GrpcFrame&) { return true; }); }));
    CHECK(f.error() == GrpcFrameError::Misuse);
  }
  {
    GrpcFramer f;
    std::string wire;
    CHECK(encode_grpc_frame("a", false, 64, wire));
    bool threw = false;
    try {
      (void)f.feed(wire, [](const GrpcFrame&) -> bool { throw std::runtime_error("boom"); });
    } catch (const std::runtime_error&) {
      threw = true;
    }
    CHECK(threw && f.stopped());
  }
  // gRPC-Web trailers parsing & injection defense
  {
    std::vector<Header> tr;
    CHECK(parse_grpc_web_trailers("Grpc-Status: 0\r\ngrpc-message: ok\r\n", 128, tr));
    CHECK(tr.size() == 2 && tr[0].name == "grpc-status" && tr[0].value == "0");
    CHECK(!parse_grpc_web_trailers("bad\nline: 1\r\n", 128, tr));
    CHECK(!parse_grpc_web_trailers("bad name: 1\r\n", 128, tr));
    CHECK(!parse_grpc_web_trailers("a: b\r\n", 4, tr));
    CHECK(!parse_grpc_web_trailers(std::string("a: b\0c\r\n", 8), 128, tr));
  }
}

void test_protobuf_tlv() {
  // Tag boundaries & forbidden field numbers / wire types
  CHECK(!pb::is_valid_field_number(0));
  CHECK(pb::is_valid_field_number(1));
  CHECK(pb::is_valid_field_number(18999));
  CHECK(!pb::is_valid_field_number(19000));
  CHECK(!pb::is_valid_field_number(19999));
  CHECK(pb::is_valid_field_number(20000));
  CHECK(pb::is_valid_field_number(pb::kMaxFieldNumber));
  CHECK(!pb::is_valid_field_number(pb::kMaxFieldNumber + 1u));

  // Negative int32 10-byte varint
  {
    std::string buf;
    pb::encode_int32_varint(-1, buf);
    CHECK(buf.size() == 10);
    std::string_view sv(buf);
    std::uint64_t val = 0;
    CHECK(pb::decode_varint64(sv, val) == pb::TlvError::None);
    CHECK(sv.empty() && static_cast<std::int32_t>(val) == -1);
  }
  // Overlong varint rejected
  {
    std::string overlong("\x81\x00", 2);
    std::string_view sv(overlong);
    std::uint64_t val = 0;
    CHECK(pb::decode_varint64(sv, val) == pb::TlvError::OverlongVarint);
  }
  // >10 byte or 10th byte > 0x01 rejected
  {
    std::string ovf(9, '\x80');
    ovf.push_back('\x02');
    std::string_view sv(ovf);
    std::uint64_t val = 0;
    CHECK(pb::decode_varint64(sv, val) == pb::TlvError::VarintOverflow);
  }
  // ZigZag extremes
  for (std::int32_t v : {0, 1, -1, 2, -2, std::numeric_limits<std::int32_t>::min(),
                         std::numeric_limits<std::int32_t>::max()}) {
    CHECK(pb::zigzag_decode32(pb::zigzag_encode32(v)) == v);
  }
  for (std::int64_t v : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1},
                         std::numeric_limits<std::int64_t>::min(),
                         std::numeric_limits<std::int64_t>::max()}) {
    CHECK(pb::zigzag_decode64(pb::zigzag_encode64(v)) == v);
  }

  // Writer + Reader round-trip + raw_bytes preservation
  std::string wire;
  pb::TlvWriter w(wire, 4096);
  CHECK(w.write_int32(1, -42));
  CHECK(w.write_sint32(2, -12345));
  CHECK(w.write_sint64(3, std::numeric_limits<std::int64_t>::min()));
  CHECK(w.write_fixed32(4, 0x12345678u));
  CHECK(w.write_fixed64(5, 0x0123456789abcdefULL));
  CHECK(w.write_float(6, -3.5f));
  CHECK(w.write_double(7, 12.25));
  CHECK(w.write_length_delimited(8, "utf8-ok"));
  CHECK(w.write_length_delimited(pb::kMaxFieldNumber, ""));
  CHECK(w.error() == pb::TlvError::None);

  pb::TlvReader r(wire);
  pb::RawField f;
  std::string reassembled;
  int count = 0;
  while (r.next(f) == pb::TlvReader::NextStatus::HasField) {
    ++count;
    reassembled.append(f.raw_bytes);
    if (f.field_number == 1) CHECK(static_cast<std::int32_t>(f.varint) == -42);
    if (f.field_number == 2) CHECK(pb::zigzag_decode32(static_cast<std::uint32_t>(f.varint)) == -12345);
    if (f.field_number == 3) CHECK(pb::zigzag_decode64(f.varint) == std::numeric_limits<std::int64_t>::min());
    if (f.field_number == 4) CHECK(f.varint == 0x12345678u);
    if (f.field_number == 5) CHECK(f.varint == 0x0123456789abcdefULL);
    if (f.field_number == 6) {
      float dv = 0;
      std::string_view v = f.raw_value;
      CHECK(pb::decode_float(v, dv) && dv == -3.5f);
    }
    if (f.field_number == 7) {
      double dv = 0;
      std::string_view v = f.raw_value;
      CHECK(pb::decode_double(v, dv) && dv == 12.25);
    }
    if (f.field_number == 8) CHECK(f.raw_value == "utf8-ok" && ws_utf8_valid(f.raw_value));
    if (f.field_number == pb::kMaxFieldNumber) CHECK(f.raw_value.empty());
  }
  CHECK(count == 9 && r.eof() && reassembled == wire);

  // Reject group wire types 3 & 4 and reserved field 19000
  for (unsigned char wt : {3u, 4u, 6u, 7u}) {
    std::string bad;
    pb::encode_varint64((1u << 3) | wt, bad);
    pb::TlvReader br(bad);
    pb::RawField bf;
    CHECK(br.next(bf) == pb::TlvReader::NextStatus::Error);
    CHECK(br.error() == pb::TlvError::InvalidWireType);
  }
  {
    std::string bad;
    pb::encode_varint64((19000u << 3) | 0u, bad);
    bad.push_back(1);
    pb::TlvReader br(bad);
    pb::RawField bf;
    CHECK(br.next(bf) == pb::TlvReader::NextStatus::Error);
    CHECK(br.error() == pb::TlvError::InvalidFieldNumber);
  }
  // Truncated LEN payload
  {
    std::string bad;
    pb::encode_varint64((1u << 3) | 2u, bad);
    pb::encode_varint64(10, bad);
    bad.append("abc");
    pb::TlvReader br(bad);
    pb::RawField bf;
    CHECK(br.next(bf) == pb::TlvReader::NextStatus::Error);
    CHECK(br.error() == pb::TlvError::Truncated);
  }
  // max_fields & max_bytes limits
  {
    pb::TlvReader br(wire, {3});
    pb::RawField bf;
    for (int i = 0; i < 3; ++i) CHECK(br.next(bf) == pb::TlvReader::NextStatus::HasField);
    CHECK(br.next(bf) == pb::TlvReader::NextStatus::Error && br.error() == pb::TlvError::LimitExceeded);
  }
  {
    std::string small;
    pb::TlvWriter sw(small, 5);
    CHECK(!sw.write_length_delimited(1, "123456"));
    CHECK(sw.error() == pb::TlvError::LimitExceeded);
  }
}

void test_grpc_framer_feed_partial() {
  std::string stream;
  CHECK(encode_grpc_frame("", false, 64, stream));
  CHECK(encode_grpc_frame("alpha", false, 64, stream));
  CHECK(encode_grpc_frame("beta", true, 64, stream));

  GrpcFramer framer(GrpcWireMode::NativeGrpc, {64, 4096});
  std::vector<std::pair<bool, std::string>> got;
  std::size_t pos = 0;

  // Pause immediately on the 0-length frame (index 0)
  std::size_t consumed = 0;
  bool ok = framer.feed_partial(std::string_view(stream).substr(pos),
                                [&](const GrpcFrame& f) {
                                  got.emplace_back(f.compressed, std::string(f.payload));
                                  return false;
                                },
                                consumed);
  CHECK(!ok);
  CHECK(!framer.stopped());
  CHECK(consumed == 5);
  pos += consumed;

  // Pause on second frame ("alpha")
  consumed = 0;
  ok = framer.feed_partial(std::string_view(stream).substr(pos),
                           [&](const GrpcFrame& f) {
                             got.emplace_back(f.compressed, std::string(f.payload));
                             return false;
                           },
                           consumed);
  CHECK(!ok);
  CHECK(!framer.stopped());
  CHECK(consumed == 10);
  pos += consumed;

  // Drain remaining frame ("beta")
  consumed = 0;
  ok = framer.feed_partial(std::string_view(stream).substr(pos),
                           [&](const GrpcFrame& f) {
                             got.emplace_back(f.compressed, std::string(f.payload));
                             return true;
                           },
                           consumed);
  CHECK(ok);
  CHECK(pos + consumed == stream.size());
  CHECK(framer.finish());
  CHECK(got.size() == 3);
  CHECK(!got[0].first && got[0].second.empty());
  CHECK(!got[1].first && got[1].second == "alpha");
  CHECK(got[2].first && got[2].second == "beta");
}
}  // namespace

int main() {
  test_grpc_framer_partition_invariance();
  test_grpc_framer_errors_and_misuse();
  test_grpc_framer_feed_partial();
  test_protobuf_tlv();
  std::fprintf(stderr, "grpc_wire_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
