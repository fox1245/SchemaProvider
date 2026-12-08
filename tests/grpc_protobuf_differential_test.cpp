// Differential test between sp_grpc's Protobuf codec and Google's libprotobuf.
#include "diff_test.pb.h"
#include "grpc/descriptor.h"
#include "grpc/value.h"
#include "json/json.h"
#include "transport/protobuf_tlv.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <variant>
#include <vector>

using namespace sp::grpc;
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

GrpcMessage make_inner(std::string label, std::vector<std::int32_t> vals) {
  GrpcMessage m;
  if (!label.empty()) m.fields.emplace(1u, GrpcScalar{std::move(label)});
  if (!vals.empty()) {
    std::vector<GrpcScalar> arr;
    for (auto v : vals) arr.emplace_back(v);
    m.fields.emplace(2u, std::move(arr));
  }
  return m;
}

void test_full_record_parity(const ValidatedGrpcDescriptor& desc, std::size_t msg_idx) {
  sp::diff::FullRecord ref;
  ref.set_d_val(-0.0);
  ref.set_f_val(-0.0f);
  ref.set_i64_val(-9876543210123LL);
  ref.set_u64_val(1844674407370955161ULL);
  ref.set_i32_val(-42);  // Must encode as 10-byte two's-complement varint.
  ref.set_fx64_val(0x0102030405060708ULL);
  ref.set_fx32_val(0x11223344u);
  ref.set_flag(true);
  ref.set_str_val("hello protobuf");
  ref.mutable_nested()->set_label("leaf");
  ref.mutable_nested()->add_vals(10);
  ref.mutable_nested()->add_vals(-20);
  ref.set_raw(std::string("\x00\x01\xfe\xff", 4));
  ref.set_u32_val(3000000000u);
  ref.set_color(sp::diff::OPEN_COLOR_BLUE);
  ref.set_sf32_val(-77);
  ref.set_sf64_val(-8888888888LL);
  ref.set_si32_val(-123456);
  ref.set_si64_val(-654321098765LL);
  ref.set_opt_str("");  // Explicit presence of empty string in proto3 optional.
  ref.add_packed_ints(1);
  ref.add_packed_ints(-2);
  ref.add_packed_ints(300);
  ref.add_unpacked_ints(4);
  ref.add_unpacked_ints(5);
  (*ref.mutable_child_map())["only"].set_label("mapped");
  (*ref.mutable_child_map())["empty"];  // Default value still emits key+empty value in MapEntry.
  ref.mutable_choice_msg()->set_label("chosen");
  ref.mutable_legacy()->set_required_id("req-1");
  ref.mutable_legacy()->set_kind(diff::legacy::CLOSED_TWO);
  ref.mutable_legacy()->set_code(0);
  ref.mutable_legacy()->add_unpacked_u32(7u);
  ref.mutable_legacy()->add_packed_u32(8u);
  ref.mutable_legacy()->add_packed_u32(9u);

  std::string ref_wire;
  CHECK(ref.SerializeToString(&ref_wire));

  // Decode libprotobuf wire into sp::grpc::GrpcMessage and verify values.
  auto dec = decode_message(desc, msg_idx, ref_wire);
  CHECK(std::holds_alternative<GrpcMessage>(dec));
  const auto& sp_msg = std::get<GrpcMessage>(dec);

  CHECK(std::bit_cast<std::uint64_t>(std::get<double>(std::get<GrpcScalar>(sp_msg.fields.at(1)))) ==
        std::bit_cast<std::uint64_t>(-0.0));
  CHECK(std::bit_cast<std::uint32_t>(std::get<float>(std::get<GrpcScalar>(sp_msg.fields.at(2)))) ==
        std::bit_cast<std::uint32_t>(-0.0f));
  CHECK(std::get<std::int64_t>(std::get<GrpcScalar>(sp_msg.fields.at(3))) == -9876543210123LL);
  CHECK(std::get<std::int32_t>(std::get<GrpcScalar>(sp_msg.fields.at(5))) == -42);
  CHECK(std::get<std::string>(std::get<GrpcScalar>(sp_msg.fields.at(18))).empty());
  CHECK(std::get<GrpcEnumValue>(std::get<GrpcScalar>(sp_msg.fields.at(13))).number == 2);
  CHECK(std::get<MessageBox>(std::get<GrpcScalar>(sp_msg.fields.at(23)))->fields.count(1) == 1);

  // Re-encode sp::grpc::GrpcMessage and feed back into libprotobuf.
  std::string sp_wire;
  auto enc_err = encode_message(desc, msg_idx, sp_msg, sp_wire);
  CHECK(!enc_err.has_value());

  sp::diff::FullRecord roundtrip;
  CHECK(roundtrip.ParseFromString(sp_wire));
  CHECK(roundtrip.i32_val() == -42);
  CHECK(roundtrip.has_opt_str() && roundtrip.opt_str().empty());
  CHECK(std::signbit(roundtrip.d_val()) && roundtrip.d_val() == 0.0);
  CHECK(std::signbit(roundtrip.f_val()) && roundtrip.f_val() == 0.0f);
  CHECK(roundtrip.child_map().at("only").label() == "mapped");
  CHECK(roundtrip.child_map().count("empty") == 1);
  CHECK(roundtrip.choice_msg().label() == "chosen");
  CHECK(roundtrip.legacy().required_id() == "req-1");
  CHECK(roundtrip.legacy().kind() == diff::legacy::CLOSED_TWO);
  CHECK(roundtrip.legacy().packed_u32_size() == 2 && roundtrip.legacy().packed_u32(1) == 9u);

  // JSON round-trip check
  auto json_out = message_to_json(desc, msg_idx, sp_msg);
  CHECK(std::holds_alternative<std::string>(json_out));
  auto parsed_json = sp::json::parse(std::get<std::string>(json_out));
  CHECK(std::holds_alternative<sp::json::Document>(parsed_json));
  auto from_json = message_from_json(desc, msg_idx, std::get<sp::json::Document>(parsed_json).root());
  CHECK(std::holds_alternative<GrpcMessage>(from_json));
  CHECK(std::get<GrpcMessage>(from_json).fields.at(5) == sp_msg.fields.at(5));
  CHECK(std::get<GrpcMessage>(from_json).fields.at(18) == sp_msg.fields.at(18));
  CHECK(std::get<GrpcMessage>(from_json).fields.at(23) == sp_msg.fields.at(23));
}

void test_wire_corner_cases(const ValidatedGrpcDescriptor& desc, std::size_t msg_idx, std::size_t legacy_idx) {
  // 1. Negative int32 MUST be 10-byte varint on wire
  {
    GrpcMessage m;
    m.fields.emplace(5u, GrpcScalar{std::int32_t{-1}});
    std::string w;
    CHECK(!encode_message(desc, msg_idx, m, w).has_value());
    CHECK(w.size() == 11);  // 1B tag (0x28) + 10B sign-extended 64-bit varint
    sp::diff::FullRecord ref;
    CHECK(ref.ParseFromString(w) && ref.i32_val() == -1);
  }

  // 2. Interleaved packed + unpacked encoding for repeated field #19
  {
    std::string wire;
    pb::TlvWriter w(wire, 1024);
    CHECK(w.write_varint(19u, 11u));
    std::string packed;
    pb::encode_varint64(22u, packed);
    pb::encode_varint64(33u, packed);
    CHECK(w.write_length_delimited(19u, packed));
    CHECK(w.write_varint(19u, 44u));

    sp::diff::FullRecord ref;
    CHECK(ref.ParseFromString(wire));
    auto dec = decode_message(desc, msg_idx, wire);
    CHECK(std::holds_alternative<GrpcMessage>(dec));
    const auto& vec = std::get<std::vector<GrpcScalar>>(std::get<GrpcMessage>(dec).fields.at(19u));
    CHECK(ref.packed_ints_size() == 4 && vec.size() == 4);
    for (int i = 0; i < 4; ++i) {
      CHECK(std::get<std::int32_t>(vec[static_cast<std::size_t>(i)]) == ref.packed_ints(i));
    }
  }

  // 3. Duplicate map key (last wins) & duplicate oneof submessage merge
  {
    std::string wire;
    pb::TlvWriter w(wire, 4096);
    {
      std::string e1;
      pb::TlvWriter ew(e1, 512);
      ew.write_length_delimited(1u, "k");
      std::string in1;
      pb::TlvWriter iw(in1, 256);
      iw.write_length_delimited(1u, "old");
      ew.write_length_delimited(2u, in1);
      w.write_length_delimited(21u, e1);
    }
    {
      std::string e2;
      pb::TlvWriter ew(e2, 512);
      ew.write_length_delimited(1u, "k");
      std::string in2;
      pb::TlvWriter iw(in2, 256);
      iw.write_length_delimited(1u, "new");
      ew.write_length_delimited(2u, in2);
      w.write_length_delimited(21u, e2);
    }
    // Oneof scalar then submessage appearing twice: submessage should merge label & vals
    CHECK(w.write_length_delimited(22u, "temp"));
    {
      std::string o1;
      pb::TlvWriter ow(o1, 256);
      ow.write_length_delimited(1u, "merged");
      ow.write_varint(2u, 1u);
      CHECK(w.write_length_delimited(23u, o1));
    }
    {
      std::string o2;
      pb::TlvWriter ow(o2, 256);
      ow.write_varint(2u, 2u);
      CHECK(w.write_length_delimited(23u, o2));
    }

    sp::diff::FullRecord ref;
    CHECK(ref.ParseFromString(wire));
    auto dec = decode_message(desc, msg_idx, wire);
    CHECK(std::holds_alternative<GrpcMessage>(dec));
    const auto& msg = std::get<GrpcMessage>(dec);
    const auto& mp = std::get<std::vector<MapEntry>>(msg.fields.at(21u));
    CHECK(mp.size() == 1);
    CHECK(std::get<MessageBox>(mp[0].value)->fields.at(1u) == FieldValue{GrpcScalar{std::string("new")}});
    CHECK(ref.child_map().at("k").label() == "new");
    CHECK(msg.fields.count(22u) == 0);
    const auto& oneof_msg = std::get<MessageBox>(std::get<GrpcScalar>(msg.fields.at(23u)));
    CHECK(std::get<std::string>(std::get<GrpcScalar>(oneof_msg->fields.at(1u))) == "merged");
    CHECK(std::get<std::vector<GrpcScalar>>(oneof_msg->fields.at(2u)).size() == 2);
    CHECK(ref.choice_msg().label() == "merged" && ref.choice_msg().vals_size() == 2);
  }

  // 4. proto2 required presence enforced on encode & decode
  {
    GrpcMessage missing_req;
    std::string out;
    auto err = encode_message(desc, legacy_idx, missing_req, out);
    CHECK(err.has_value() && err->code == CodecErrorCode::MissingRequiredField);

    auto dec_missing = decode_message(desc, legacy_idx, "");
    CHECK(std::holds_alternative<CodecError>(dec_missing) &&
          std::get<CodecError>(dec_missing).code == CodecErrorCode::MissingRequiredField);
  }

  // 5. proto2 closed enum unknown varint -> InvalidEnumValue (Reject) vs unknown_fields (PreserveOpaque)
  {
    std::string wire;
    pb::TlvWriter w(wire, 256);
    CHECK(w.write_length_delimited(1u, "id"));
    CHECK(w.write_varint(2u, 99u));

    CodecLimits rej;
    rej.unknown_fields = UnknownFieldPolicy::Reject;
    auto dec_rej = decode_message(desc, legacy_idx, wire, rej);
    CHECK(std::holds_alternative<CodecError>(dec_rej) &&
          std::get<CodecError>(dec_rej).code == CodecErrorCode::InvalidEnumValue);

    CodecLimits pres;
    pres.unknown_fields = UnknownFieldPolicy::PreserveOpaque;
    auto dec_ok = decode_message(desc, legacy_idx, wire, pres);
    CHECK(std::holds_alternative<GrpcMessage>(dec_ok));
    const auto& msg = std::get<GrpcMessage>(dec_ok);
    CHECK(msg.fields.count(2u) == 0);
    CHECK(msg.unknown_fields.size() == 1 && msg.unknown_fields[0].field_number == 2u);

    std::string reencoded;
    CHECK(!encode_message(desc, legacy_idx, msg, reencoded, pres).has_value());
    CHECK(reencoded == wire);

    // Unused helper touch
    (void)make_inner("x", {});
  }

  // 6. ProtoJSON uint64 > INT64_MAX unquoted numbers, non-finite floats, and TypeMismatch safety
  {
    const char* json_u64 = R"({"u64_val":18446744073709551615})";
    auto p1 = sp::json::parse(json_u64);
    CHECK(std::holds_alternative<sp::json::Document>(p1));
    auto d1 = message_from_json(desc, msg_idx, std::get<sp::json::Document>(p1).root());
    CHECK(std::holds_alternative<GrpcMessage>(d1));
    if (std::holds_alternative<GrpcMessage>(d1)) {
      const auto& gm = std::get<GrpcMessage>(d1);
      CHECK(std::get<std::uint64_t>(std::get<GrpcScalar>(gm.fields.at(4u))) == UINT64_MAX);
    }

    const char* json_bad_i64 = R"({"i64_val":18446744073709551615})";
    auto p2 = sp::json::parse(json_bad_i64);
    CHECK(std::holds_alternative<sp::json::Document>(p2));
    auto d2 = message_from_json(desc, msg_idx, std::get<sp::json::Document>(p2).root());
    CHECK(std::holds_alternative<CodecError>(d2) &&
          std::get<CodecError>(d2).code == CodecErrorCode::InvalidJson);

    const char* json_bad_i32 = R"({"i32_val":18446744073709551615})";
    auto p3 = sp::json::parse(json_bad_i32);
    CHECK(std::holds_alternative<sp::json::Document>(p3));
    auto d3 = message_from_json(desc, msg_idx, std::get<sp::json::Document>(p3).root());
    CHECK(std::holds_alternative<CodecError>(d3) &&
          std::get<CodecError>(d3).code == CodecErrorCode::InvalidJson);

    GrpcMessage nf;
    nf.fields.emplace(1u, GrpcScalar{-std::numeric_limits<double>::infinity()});
    nf.fields.emplace(2u, GrpcScalar{std::numeric_limits<float>::quiet_NaN()});
    auto nf_json = message_to_json(desc, msg_idx, nf);
    CHECK(std::holds_alternative<std::string>(nf_json));
    if (std::holds_alternative<std::string>(nf_json)) {
      auto parsed = sp::json::parse(std::get<std::string>(nf_json));
      CHECK(std::holds_alternative<sp::json::Document>(parsed));
      auto rt = message_from_json(desc, msg_idx, std::get<sp::json::Document>(parsed).root());
      CHECK(std::holds_alternative<GrpcMessage>(rt));
      if (std::holds_alternative<GrpcMessage>(rt)) {
        const auto& rtm = std::get<GrpcMessage>(rt);
        const double rd = std::get<double>(std::get<GrpcScalar>(rtm.fields.at(1u)));
        const float rf = std::get<float>(std::get<GrpcScalar>(rtm.fields.at(2u)));
        CHECK(std::isinf(rd) && rd < 0.0);
        CHECK(std::isnan(rf));
      }
    }

    GrpcMessage bad_variant;
    bad_variant.fields.emplace(4u, GrpcScalar{std::int64_t{42}});
    auto bad_res = message_to_json(desc, msg_idx, bad_variant);
    CHECK(std::holds_alternative<CodecError>(bad_res) &&
          std::get<CodecError>(bad_res).code == CodecErrorCode::TypeMismatch);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <diff_bundle.json>\n", argv[0]);
    return 2;
  }
  auto loaded = load_schema_bundle_file(argv[1]);
  if (!std::holds_alternative<ValidatedGrpcDescriptor>(loaded)) {
    std::fprintf(stderr, "failed to load diff bundle: %s\n",
                 std::get<sp::descriptor::ConfigError>(loaded).message.c_str());
    return 1;
  }
  const auto& desc = std::get<ValidatedGrpcDescriptor>(loaded);
  const auto full_idx = desc.find_message_index("sp.diff.FullRecord");
  const auto legacy_idx = desc.find_message_index("diff.legacy.LegacyItem");
  CHECK(full_idx.has_value());
  CHECK(legacy_idx.has_value());
  if (full_idx && legacy_idx) {
    test_full_record_parity(desc, *full_idx);
    test_wire_corner_cases(desc, *full_idx, *legacy_idx);
  }
  std::fprintf(stderr, "grpc_protobuf_differential_test: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
