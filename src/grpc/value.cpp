#include "grpc/value.h"

#include "grpc/status.h"
#include "transport/ws_frame.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace sp::grpc {

MessageBox::MessageBox() : ptr_(std::make_unique<GrpcMessage>()) {}
MessageBox::MessageBox(GrpcMessage msg) : ptr_(std::make_unique<GrpcMessage>(std::move(msg))) {}
MessageBox::MessageBox(const MessageBox& other)
    : ptr_(std::make_unique<GrpcMessage>(*other.ptr_)) {}
MessageBox& MessageBox::operator=(const MessageBox& other) {
  if (this != &other) *ptr_ = *other.ptr_;
  return *this;
}
MessageBox::~MessageBox() = default;
bool MessageBox::operator==(const MessageBox& other) const {
  return *ptr_ == *other.ptr_;
}

namespace {

namespace pb = sp::transport::pb;

pb::WireType expected_wire_type(FieldType t) noexcept {
  switch (t) {
    case FieldType::Double:
    case FieldType::Fixed64:
    case FieldType::Sfixed64:
      return pb::WireType::Fixed64;
    case FieldType::Float:
    case FieldType::Fixed32:
    case FieldType::Sfixed32:
      return pb::WireType::Fixed32;
    case FieldType::String:
    case FieldType::Message:
    case FieldType::Bytes:
      return pb::WireType::LengthDelimited;
    default:
      return pb::WireType::Varint;
  }
}

bool is_packable_scalar(FieldType t) noexcept {
  return t != FieldType::String && t != FieldType::Bytes && t != FieldType::Message;
}

GrpcScalar default_scalar_for(const ValidatedGrpcDescriptor& desc, const FieldDef& f) {
  switch (f.type) {
    case FieldType::Double: return double{0.0};
    case FieldType::Float: return float{0.0f};
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64: return std::int64_t{0};
    case FieldType::Uint64:
    case FieldType::Fixed64: return std::uint64_t{0};
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32: return std::int32_t{0};
    case FieldType::Uint32:
    case FieldType::Fixed32: return std::uint32_t{0};
    case FieldType::Bool: return false;
    case FieldType::String: return std::string{};
    case FieldType::Bytes: return GrpcBytes{};
    case FieldType::Enum: {
      const auto* ed = desc.enum_def(static_cast<std::size_t>(f.type_index));
      if (ed && desc.message_def(0)) {
        if (ed->closed && !ed->values.empty()) return GrpcEnumValue{ed->values.front().number};
      }
      return GrpcEnumValue{0};
    }
    case FieldType::Message: return MessageBox{};
  }
  return false;
}

bool is_zero_default_scalar(const FieldDef& f, const GrpcScalar& s) noexcept {
  switch (f.type) {
    case FieldType::Double:
      return std::holds_alternative<double>(s) &&
             std::bit_cast<std::uint64_t>(std::get<double>(s)) == 0u;
    case FieldType::Float:
      return std::holds_alternative<float>(s) &&
             std::bit_cast<std::uint32_t>(std::get<float>(s)) == 0u;
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64:
      return std::holds_alternative<std::int64_t>(s) && std::get<std::int64_t>(s) == 0;
    case FieldType::Uint64:
    case FieldType::Fixed64:
      return std::holds_alternative<std::uint64_t>(s) && std::get<std::uint64_t>(s) == 0;
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32:
      return std::holds_alternative<std::int32_t>(s) && std::get<std::int32_t>(s) == 0;
    case FieldType::Uint32:
    case FieldType::Fixed32:
      return std::holds_alternative<std::uint32_t>(s) && std::get<std::uint32_t>(s) == 0;
    case FieldType::Bool:
      return std::holds_alternative<bool>(s) && !std::get<bool>(s);
    case FieldType::String:
      return std::holds_alternative<std::string>(s) && std::get<std::string>(s).empty();
    case FieldType::Bytes:
      return std::holds_alternative<GrpcBytes>(s) && std::get<GrpcBytes>(s).data.empty();
    case FieldType::Enum:
      return std::holds_alternative<GrpcEnumValue>(s) && std::get<GrpcEnumValue>(s).number == 0;
    case FieldType::Message:
      return false;
  }
  return false;
}

CodecError map_tlv_error(pb::TlvError err) {
  switch (err) {
    case pb::TlvError::Truncated:
      return {CodecErrorCode::Truncated, "truncated protobuf wire field"};
    case pb::TlvError::LimitExceeded:
      return {CodecErrorCode::ResourceLimit, "protobuf wire size or field limit exceeded"};
    default:
      return {CodecErrorCode::ProtocolCorrupt, "malformed protobuf wire field"};
  }
}

std::optional<CodecError> encode_scalar_payload_only(FieldType t,
                                                     const GrpcScalar& s,
                                                     std::string& buf,
                                                     std::size_t max_bytes) {
  if (buf.size() >= max_bytes) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
  switch (t) {
    case FieldType::Double:
      if (!std::holds_alternative<double>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected double"};
      if (max_bytes - buf.size() < 8) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
      pb::encode_double(std::get<double>(s), buf);
      return std::nullopt;
    case FieldType::Float:
      if (!std::holds_alternative<float>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected float"};
      if (max_bytes - buf.size() < 4) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
      pb::encode_float(std::get<float>(s), buf);
      return std::nullopt;
    case FieldType::Int64:
    case FieldType::Uint64:
    case FieldType::Sint64:
    case FieldType::Fixed64:
    case FieldType::Sfixed64: {
      std::uint64_t bits = 0;
      if (t == FieldType::Uint64 || t == FieldType::Fixed64) {
        if (!std::holds_alternative<std::uint64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected uint64"};
        bits = std::get<std::uint64_t>(s);
      } else {
        if (!std::holds_alternative<std::int64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected int64"};
        const std::int64_t v = std::get<std::int64_t>(s);
        bits = (t == FieldType::Sint64) ? pb::zigzag_encode64(v) : static_cast<std::uint64_t>(v);
      }
      if (t == FieldType::Fixed64 || t == FieldType::Sfixed64) {
        if (max_bytes - buf.size() < 8) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
        pb::encode_fixed64(bits, buf);
      } else {
        std::string tmp;
        pb::encode_varint64(bits, tmp);
        if (tmp.size() > max_bytes - buf.size()) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
        buf.append(tmp);
      }
      return std::nullopt;
    }
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32:
    case FieldType::Uint32:
    case FieldType::Fixed32: {
      std::uint64_t vbits = 0;
      if (t == FieldType::Uint32 || t == FieldType::Fixed32) {
        if (!std::holds_alternative<std::uint32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected uint32"};
        vbits = std::get<std::uint32_t>(s);
      } else {
        if (!std::holds_alternative<std::int32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected int32"};
        const std::int32_t v = std::get<std::int32_t>(s);
        if (t == FieldType::Int32) vbits = static_cast<std::uint64_t>(static_cast<std::int64_t>(v));
        else if (t == FieldType::Sint32) vbits = pb::zigzag_encode32(v);
        else vbits = static_cast<std::uint32_t>(v);
      }
      if (t == FieldType::Fixed32 || t == FieldType::Sfixed32) {
        if (max_bytes - buf.size() < 4) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
        pb::encode_fixed32(static_cast<std::uint32_t>(vbits), buf);
      } else {
        std::string tmp;
        pb::encode_varint64(vbits, tmp);
        if (tmp.size() > max_bytes - buf.size()) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
        buf.append(tmp);
      }
      return std::nullopt;
    }
    case FieldType::Bool: {
      if (!std::holds_alternative<bool>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected bool"};
      if (max_bytes - buf.size() < 1) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
      buf.push_back(std::get<bool>(s) ? '\x01' : '\x00');
      return std::nullopt;
    }
    case FieldType::Enum: {
      if (!std::holds_alternative<GrpcEnumValue>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected enum"};
      std::string tmp;
      pb::encode_int32_varint(std::get<GrpcEnumValue>(s).number, tmp);
      if (tmp.size() > max_bytes - buf.size()) return CodecError{CodecErrorCode::ResourceLimit, "message byte limit exceeded"};
      buf.append(tmp);
      return std::nullopt;
    }
    default:
      return CodecError{CodecErrorCode::TypeMismatch, "scalar type cannot be packed"};
  }
}

std::optional<CodecError> encode_impl(const ValidatedGrpcDescriptor& desc,
                                      std::size_t msg_index,
                                      const GrpcMessage& msg,
                                      std::string& out,
                                      const CodecLimits& limits,
                                      std::size_t depth,
                                      std::size_t max_bytes_here,
                                      std::size_t& unknown_bytes_used) {
  if (depth > limits.max_recursion_depth) {
    return CodecError{CodecErrorCode::ResourceLimit, "message recursion depth exceeded"};
  }
  const MessageDef* mdef = desc.message_def(msg_index);
  if (!mdef) return CodecError{CodecErrorCode::InvalidSchemaIndex, "message index out of range"};

  // Verify every set field exists in schema and check oneof exclusivity.
  std::vector<bool> oneof_seen(mdef->oneofs.size(), false);
  for (const auto& [fnum, fval] : msg.fields) {
    (void)fval;
    const FieldDef* fdef = mdef->find_field_by_number(fnum);
    if (!fdef) {
      return CodecError{CodecErrorCode::InvalidField, "field number not defined in message"};
    }
    if (fdef->oneof_index >= 0) {
      const auto idx = static_cast<std::size_t>(fdef->oneof_index);
      if (oneof_seen[idx]) {
        return CodecError{CodecErrorCode::OneofConflict, "multiple fields set in oneof"};
      }
      oneof_seen[idx] = true;
    }
  }

  // Verify proto2 required fields.
  for (const auto& fdef : mdef->fields) {
    if (fdef.presence == Presence::Required && msg.fields.find(fdef.number) == msg.fields.end()) {
      return CodecError{CodecErrorCode::MissingRequiredField, "missing required proto2 field '" + fdef.name + "'"};
    }
  }

  pb::TlvWriter writer(out, max_bytes_here);

  auto write_scalar_field = [&](const FieldDef& f, const GrpcScalar& s, bool force_emit) -> std::optional<CodecError> {
    if (f.type == FieldType::Enum) {
      if (!std::holds_alternative<GrpcEnumValue>(s)) {
        return CodecError{CodecErrorCode::TypeMismatch, "expected GrpcEnumValue for enum field"};
      }
      const EnumDef* edef = desc.enum_def(static_cast<std::size_t>(f.type_index));
      if (!edef) return CodecError{CodecErrorCode::InvalidSchemaIndex, "enum index out of range"};
      if (edef->closed && !edef->contains_number(std::get<GrpcEnumValue>(s).number)) {
        return CodecError{CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum value"};
      }
    }
    if (!force_emit && !mdef->map_entry && f.presence == Presence::Implicit && is_zero_default_scalar(f, s)) {
      return std::nullopt;
    }

    switch (f.type) {
      case FieldType::Double:
        if (!std::holds_alternative<double>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected double"};
        if (!writer.write_double(f.number, std::get<double>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Float:
        if (!std::holds_alternative<float>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected float"};
        if (!writer.write_float(f.number, std::get<float>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Int64:
        if (!std::holds_alternative<std::int64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected int64"};
        if (!writer.write_varint(f.number, static_cast<std::uint64_t>(std::get<std::int64_t>(s))))
          return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Uint64:
        if (!std::holds_alternative<std::uint64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected uint64"};
        if (!writer.write_varint(f.number, std::get<std::uint64_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Int32:
        if (!std::holds_alternative<std::int32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected int32"};
        if (!writer.write_int32(f.number, std::get<std::int32_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Fixed64:
        if (!std::holds_alternative<std::uint64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected fixed64"};
        if (!writer.write_fixed64(f.number, std::get<std::uint64_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Fixed32:
        if (!std::holds_alternative<std::uint32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected fixed32"};
        if (!writer.write_fixed32(f.number, std::get<std::uint32_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Bool:
        if (!std::holds_alternative<bool>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected bool"};
        if (!writer.write_varint(f.number, std::get<bool>(s) ? 1u : 0u)) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::String:
        if (!std::holds_alternative<std::string>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected string"};
        if (!transport::ws_utf8_valid(std::get<std::string>(s))) {
          return CodecError{CodecErrorCode::InvalidUtf8, "string field contains invalid UTF-8"};
        }
        if (!writer.write_length_delimited(f.number, std::get<std::string>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Bytes:
        if (!std::holds_alternative<GrpcBytes>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected bytes"};
        if (!writer.write_length_delimited(f.number, std::get<GrpcBytes>(s).data)) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Uint32:
        if (!std::holds_alternative<std::uint32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected uint32"};
        if (!writer.write_varint(f.number, std::get<std::uint32_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Enum:
        if (!writer.write_int32(f.number, std::get<GrpcEnumValue>(s).number)) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Sfixed32:
        if (!std::holds_alternative<std::int32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected sfixed32"};
        if (!writer.write_fixed32(f.number, static_cast<std::uint32_t>(std::get<std::int32_t>(s))))
          return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Sfixed64:
        if (!std::holds_alternative<std::int64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected sfixed64"};
        if (!writer.write_fixed64(f.number, static_cast<std::uint64_t>(std::get<std::int64_t>(s))))
          return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Sint32:
        if (!std::holds_alternative<std::int32_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected sint32"};
        if (!writer.write_sint32(f.number, std::get<std::int32_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Sint64:
        if (!std::holds_alternative<std::int64_t>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected sint64"};
        if (!writer.write_sint64(f.number, std::get<std::int64_t>(s))) return map_tlv_error(writer.error());
        return std::nullopt;
      case FieldType::Message: {
        if (!std::holds_alternative<MessageBox>(s)) return CodecError{CodecErrorCode::TypeMismatch, "expected MessageBox"};
        const std::size_t rem = max_bytes_here - writer.bytes_written();
        std::string sub;
        if (auto err = encode_impl(desc, static_cast<std::size_t>(f.type_index), std::get<MessageBox>(s).get(),
                                   sub, limits, depth + 1, rem, unknown_bytes_used)) {
          return err;
        }
        if (!writer.write_length_delimited(f.number, sub)) return map_tlv_error(writer.error());
        return std::nullopt;
      }
    }
    return CodecError{CodecErrorCode::TypeMismatch, "unknown field type"};
  };

  for (const auto& fdef : mdef->fields) {
    const auto it = msg.fields.find(fdef.number);
    if (it == msg.fields.end()) continue;
    const FieldValue& fv = it->second;

    if (fdef.cardinality == Cardinality::Singular) {
      if (!std::holds_alternative<GrpcScalar>(fv)) {
        return CodecError{CodecErrorCode::TypeMismatch, "expected scalar value for singular field"};
      }
      if (auto err = write_scalar_field(fdef, std::get<GrpcScalar>(fv), mdef->map_entry)) return err;
    } else if (fdef.cardinality == Cardinality::Repeated) {
      if (!std::holds_alternative<std::vector<GrpcScalar>>(fv)) {
        return CodecError{CodecErrorCode::TypeMismatch, "expected vector for repeated field"};
      }
      const auto& vec = std::get<std::vector<GrpcScalar>>(fv);
      if (vec.empty()) continue;
      if (fdef.packed) {
        const EnumDef* edef = fdef.type == FieldType::Enum
                                  ? desc.enum_def(static_cast<std::size_t>(fdef.type_index))
                                  : nullptr;
        std::string packed_buf;
        const std::size_t rem = max_bytes_here - writer.bytes_written();
        for (const auto& item : vec) {
          if (edef && edef->closed) {
            if (!std::holds_alternative<GrpcEnumValue>(item)) {
              return CodecError{CodecErrorCode::TypeMismatch, "expected GrpcEnumValue"};
            }
            if (!edef->contains_number(std::get<GrpcEnumValue>(item).number)) {
              return CodecError{CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum value"};
            }
          }
          if (auto err = encode_scalar_payload_only(fdef.type, item, packed_buf, rem)) return err;
        }
        if (!writer.write_length_delimited(fdef.number, packed_buf)) return map_tlv_error(writer.error());
      } else {
        for (const auto& item : vec) {
          if (auto err = write_scalar_field(fdef, item, true)) return err;
        }
      }
    } else {  // Map
      if (!std::holds_alternative<std::vector<MapEntry>>(fv)) {
        return CodecError{CodecErrorCode::TypeMismatch, "expected vector<MapEntry> for map field"};
      }
      const auto& entries = std::get<std::vector<MapEntry>>(fv);
      const MessageDef* entry_def = desc.message_def(static_cast<std::size_t>(fdef.type_index));
      if (!entry_def) return CodecError{CodecErrorCode::InvalidSchemaIndex, "map entry index out of range"};
      const FieldDef* key_def = entry_def->find_field_by_number(1);
      const FieldDef* val_def = entry_def->find_field_by_number(2);
      if (!key_def || !val_def) return CodecError{CodecErrorCode::InvalidSchemaIndex, "invalid map entry schema"};

      std::vector<std::string> seen_encoded_keys;
      seen_encoded_keys.reserve(entries.size());
      for (const auto& entry : entries) {
        std::string key_wire;
        {
          GrpcMessage key_msg;
          key_msg.fields.emplace(1u, entry.key);
          std::size_t dummy_unknown = 0;
          if (auto err = encode_impl(desc, static_cast<std::size_t>(fdef.type_index), key_msg, key_wire,
                                     limits, depth + 1, max_bytes_here - writer.bytes_written(), dummy_unknown)) {
            return err;
          }
        }
        for (const auto& prev_key : seen_encoded_keys) {
          if (prev_key == key_wire) {
            return CodecError{CodecErrorCode::DuplicateMapKey, "duplicate key in map field"};
          }
        }
        seen_encoded_keys.push_back(std::move(key_wire));

        GrpcMessage pair_msg;
        pair_msg.fields.emplace(1u, entry.key);
        pair_msg.fields.emplace(2u, entry.value);
        std::string pair_wire;
        if (auto err = encode_impl(desc, static_cast<std::size_t>(fdef.type_index), pair_msg, pair_wire,
                                   limits, depth + 1, max_bytes_here - writer.bytes_written(), unknown_bytes_used)) {
          return err;
        }
        if (!writer.write_length_delimited(fdef.number, pair_wire)) return map_tlv_error(writer.error());
      }
    }
  }

  if (!msg.unknown_fields.empty()) {
    if (limits.unknown_fields == UnknownFieldPolicy::Reject) {
      return CodecError{CodecErrorCode::InvalidUnknownField, "unknown fields rejected by policy"};
    }
    for (const auto& uf : msg.unknown_fields) {
      if (uf.raw_bytes.size() > limits.max_unknown_bytes - unknown_bytes_used) {
        return CodecError{CodecErrorCode::ResourceLimit, "unknown fields byte limit exceeded"};
      }
      pb::TlvReader vr(uf.raw_bytes, {1});
      pb::RawField rf;
      if (vr.next(rf) != pb::TlvReader::NextStatus::HasField || !vr.eof() ||
          rf.field_number != uf.field_number || rf.wire_type != uf.wire_type) {
        return CodecError{CodecErrorCode::InvalidUnknownField, "malformed UnknownField raw_bytes"};
      }
      if (!writer.write_raw(uf.raw_bytes)) return map_tlv_error(writer.error());
      unknown_bytes_used += uf.raw_bytes.size();
    }
  }

  return std::nullopt;
}

std::optional<CodecError> decode_scalar_from_raw(FieldType t,
                                                 pb::WireType wt,
                                                 std::uint64_t varint,
                                                 std::string_view raw_value,
                                                 GrpcScalar& out) {
  switch (t) {
    case FieldType::Double: {
      if (wt != pb::WireType::Fixed64) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for double"};
      double v = 0;
      std::string_view sv = raw_value;
      if (!pb::decode_double(sv, v)) return CodecError{CodecErrorCode::Truncated, "truncated double"};
      out = v;
      return std::nullopt;
    }
    case FieldType::Float: {
      if (wt != pb::WireType::Fixed32) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for float"};
      float v = 0;
      std::string_view sv = raw_value;
      if (!pb::decode_float(sv, v)) return CodecError{CodecErrorCode::Truncated, "truncated float"};
      out = v;
      return std::nullopt;
    }
    case FieldType::Int64:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for int64"};
      out = static_cast<std::int64_t>(varint);
      return std::nullopt;
    case FieldType::Uint64:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for uint64"};
      out = varint;
      return std::nullopt;
    case FieldType::Int32:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for int32"};
      out = static_cast<std::int32_t>(static_cast<std::uint32_t>(varint));
      return std::nullopt;
    case FieldType::Fixed64:
      if (wt != pb::WireType::Fixed64) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for fixed64"};
      out = varint;
      return std::nullopt;
    case FieldType::Fixed32:
      if (wt != pb::WireType::Fixed32) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for fixed32"};
      out = static_cast<std::uint32_t>(varint);
      return std::nullopt;
    case FieldType::Bool:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for bool"};
      out = (varint != 0);
      return std::nullopt;
    case FieldType::String:
      if (wt != pb::WireType::LengthDelimited) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for string"};
      if (!transport::ws_utf8_valid(raw_value)) return CodecError{CodecErrorCode::InvalidUtf8, "invalid UTF-8 in string field"};
      out = std::string(raw_value);
      return std::nullopt;
    case FieldType::Bytes:
      if (wt != pb::WireType::LengthDelimited) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for bytes"};
      out = GrpcBytes{std::string(raw_value)};
      return std::nullopt;
    case FieldType::Uint32:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for uint32"};
      out = static_cast<std::uint32_t>(varint);
      return std::nullopt;
    case FieldType::Enum:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for enum"};
      out = GrpcEnumValue{static_cast<std::int32_t>(static_cast<std::uint32_t>(varint))};
      return std::nullopt;
    case FieldType::Sfixed32:
      if (wt != pb::WireType::Fixed32) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for sfixed32"};
      out = static_cast<std::int32_t>(static_cast<std::uint32_t>(varint));
      return std::nullopt;
    case FieldType::Sfixed64:
      if (wt != pb::WireType::Fixed64) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for sfixed64"};
      out = static_cast<std::int64_t>(varint);
      return std::nullopt;
    case FieldType::Sint32:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for sint32"};
      out = pb::zigzag_decode32(static_cast<std::uint32_t>(varint));
      return std::nullopt;
    case FieldType::Sint64:
      if (wt != pb::WireType::Varint) return CodecError{CodecErrorCode::ProtocolCorrupt, "wire type mismatch for sint64"};
      out = pb::zigzag_decode64(varint);
      return std::nullopt;
    case FieldType::Message:
      return CodecError{CodecErrorCode::ProtocolCorrupt, "expected submessage"};
  }
  return CodecError{CodecErrorCode::ProtocolCorrupt, "unsupported field type"};
}

std::optional<CodecError> decode_impl(const ValidatedGrpcDescriptor& desc,
                                      std::size_t msg_index,
                                      std::string_view wire,
                                      GrpcMessage& out,
                                      const CodecLimits& limits,
                                      std::size_t depth,
                                      std::size_t& fields_remaining,
                                      std::size_t& unknown_bytes_used) {
  if (depth > limits.max_recursion_depth) {
    return CodecError{CodecErrorCode::ResourceLimit, "message recursion depth exceeded"};
  }
  const MessageDef* mdef = desc.message_def(msg_index);
  if (!mdef) return CodecError{CodecErrorCode::InvalidSchemaIndex, "message index out of range"};

  pb::TlvReader reader(wire, {fields_remaining});
  pb::RawField rf;
  auto append_unknown = [&](std::uint32_t num, pb::WireType wt, std::string_view raw_bytes) -> std::optional<CodecError> {
    if (limits.unknown_fields == UnknownFieldPolicy::Reject) {
      return CodecError{CodecErrorCode::ProtocolCorrupt, "unknown field or closed enum value rejected"};
    }
    if (raw_bytes.size() > limits.max_unknown_bytes - unknown_bytes_used) {
      return CodecError{CodecErrorCode::ResourceLimit, "unknown fields byte limit exceeded"};
    }
    unknown_bytes_used += raw_bytes.size();
    out.unknown_fields.push_back(UnknownField{num, wt, std::string(raw_bytes)});
    return std::nullopt;
  };

  while (true) {
    const auto st = reader.next(rf);
    if (st == pb::TlvReader::NextStatus::Error) return map_tlv_error(reader.error());
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (fields_remaining == 0) return CodecError{CodecErrorCode::ResourceLimit, "field count limit exceeded"};
    --fields_remaining;

    const FieldDef* fdef = mdef->find_field_by_number(rf.field_number);
    if (!fdef) {
      if (auto err = append_unknown(rf.field_number, rf.wire_type, rf.raw_bytes)) return err;
      continue;
    }

    if (fdef->cardinality == Cardinality::Repeated && is_packable_scalar(fdef->type) &&
        rf.wire_type == pb::WireType::LengthDelimited) {
      auto& vec = std::get<std::vector<GrpcScalar>>(
          out.fields.try_emplace(fdef->number, std::vector<GrpcScalar>{}).first->second);
      std::string_view packed = rf.raw_value;
      const EnumDef* edef = fdef->type == FieldType::Enum
                                ? desc.enum_def(static_cast<std::size_t>(fdef->type_index))
                                : nullptr;
      const pb::WireType elem_wt = expected_wire_type(fdef->type);
      while (!packed.empty()) {
        if (fields_remaining == 0) return CodecError{CodecErrorCode::ResourceLimit, "field count limit exceeded"};
        --fields_remaining;
        GrpcScalar item;
        if (elem_wt == pb::WireType::Varint) {
          std::uint64_t val = 0;
          const pb::TlvError verr = pb::decode_varint64(packed, val);
          if (verr != pb::TlvError::None) return map_tlv_error(verr);
          if (auto err = decode_scalar_from_raw(fdef->type, elem_wt, val, {}, item)) return err;
          if (edef && edef->closed && !edef->contains_number(std::get<GrpcEnumValue>(item).number)) {
            if (limits.unknown_fields == UnknownFieldPolicy::Reject) {
              return CodecError{CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum value"};
            }
            std::string raw_entry;
            pb::TlvWriter ew(raw_entry, 32);
            ew.write_int32(fdef->number, std::get<GrpcEnumValue>(item).number);
            if (auto err = append_unknown(fdef->number, pb::WireType::Varint, raw_entry)) return err;
            continue;
          }
        } else if (elem_wt == pb::WireType::Fixed32) {
          if (packed.size() < 4) return CodecError{CodecErrorCode::Truncated, "truncated packed fixed32"};
          const std::string_view slice = packed.substr(0, 4);
          std::uint32_t v = 0;
          (void)pb::decode_fixed32(packed, v);
          if (auto err = decode_scalar_from_raw(fdef->type, elem_wt, v, slice, item)) return err;
        } else {  // Fixed64
          if (packed.size() < 8) return CodecError{CodecErrorCode::Truncated, "truncated packed fixed64"};
          const std::string_view slice = packed.substr(0, 8);
          std::uint64_t v = 0;
          (void)pb::decode_fixed64(packed, v);
          if (auto err = decode_scalar_from_raw(fdef->type, elem_wt, v, slice, item)) return err;
        }
        vec.push_back(std::move(item));
      }
      continue;
    }

    if (rf.wire_type != expected_wire_type(fdef->type)) {
      return CodecError{CodecErrorCode::ProtocolCorrupt, "unexpected wire type for field"};
    }

    if (fdef->cardinality == Cardinality::Singular) {
      if (fdef->oneof_index >= 0) {
        for (const auto& sibling : mdef->fields) {
          if (sibling.oneof_index == fdef->oneof_index && sibling.number != fdef->number) {
            out.fields.erase(sibling.number);
          }
        }
      }
      if (fdef->type == FieldType::Message) {
        auto it = out.fields.find(fdef->number);
        if (it == out.fields.end()) {
          it = out.fields.emplace(fdef->number, GrpcScalar{MessageBox{}}).first;
        }
        GrpcMessage& sub = std::get<MessageBox>(std::get<GrpcScalar>(it->second)).get();
        if (auto err = decode_impl(desc, static_cast<std::size_t>(fdef->type_index), rf.raw_value,
                                   sub, limits, depth + 1, fields_remaining, unknown_bytes_used)) {
          return err;
        }
      } else {
        GrpcScalar scalar;
        if (auto err = decode_scalar_from_raw(fdef->type, rf.wire_type, rf.varint, rf.raw_value, scalar)) return err;
        if (fdef->type == FieldType::Enum) {
          const EnumDef* edef = desc.enum_def(static_cast<std::size_t>(fdef->type_index));
          if (edef && edef->closed && !edef->contains_number(std::get<GrpcEnumValue>(scalar).number)) {
            if (limits.unknown_fields == UnknownFieldPolicy::Reject) {
              return CodecError{CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum value"};
            }
            if (auto err = append_unknown(rf.field_number, rf.wire_type, rf.raw_bytes)) return err;
            continue;
          }
        }
        out.fields.insert_or_assign(fdef->number, std::move(scalar));
      }
    } else if (fdef->cardinality == Cardinality::Repeated) {
      auto& vec = std::get<std::vector<GrpcScalar>>(
          out.fields.try_emplace(fdef->number, std::vector<GrpcScalar>{}).first->second);
      if (fdef->type == FieldType::Message) {
        GrpcMessage sub;
        if (auto err = decode_impl(desc, static_cast<std::size_t>(fdef->type_index), rf.raw_value,
                                   sub, limits, depth + 1, fields_remaining, unknown_bytes_used)) {
          return err;
        }
        vec.emplace_back(MessageBox{std::move(sub)});
      } else {
        GrpcScalar scalar;
        if (auto err = decode_scalar_from_raw(fdef->type, rf.wire_type, rf.varint, rf.raw_value, scalar)) return err;
        if (fdef->type == FieldType::Enum) {
          const EnumDef* edef = desc.enum_def(static_cast<std::size_t>(fdef->type_index));
          if (edef && edef->closed && !edef->contains_number(std::get<GrpcEnumValue>(scalar).number)) {
            if (limits.unknown_fields == UnknownFieldPolicy::Reject) {
              return CodecError{CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum value"};
            }
            if (auto err = append_unknown(rf.field_number, rf.wire_type, rf.raw_bytes)) return err;
            continue;
          }
        }
        vec.push_back(std::move(scalar));
      }
    } else {  // Map
      const MessageDef* entry_def = desc.message_def(static_cast<std::size_t>(fdef->type_index));
      if (!entry_def) return CodecError{CodecErrorCode::InvalidSchemaIndex, "map entry index out of range"};
      const FieldDef* key_def = entry_def->find_field_by_number(1);
      const FieldDef* val_def = entry_def->find_field_by_number(2);
      if (!key_def || !val_def) return CodecError{CodecErrorCode::InvalidSchemaIndex, "invalid map entry schema"};

      GrpcMessage entry_msg;
      if (auto err = decode_impl(desc, static_cast<std::size_t>(fdef->type_index), rf.raw_value,
                                 entry_msg, limits, depth + 1, fields_remaining, unknown_bytes_used)) {
        return err;
      }
      GrpcScalar key = default_scalar_for(desc, *key_def);
      if (const auto kit = entry_msg.fields.find(1u); kit != entry_msg.fields.end()) {
        key = std::get<GrpcScalar>(kit->second);
      }
      GrpcScalar val = default_scalar_for(desc, *val_def);
      if (const auto vit = entry_msg.fields.find(2u); vit != entry_msg.fields.end()) {
        val = std::get<GrpcScalar>(vit->second);
      }
      auto& entries = std::get<std::vector<MapEntry>>(
          out.fields.try_emplace(fdef->number, std::vector<MapEntry>{}).first->second);
      auto existing = std::find_if(entries.begin(), entries.end(), [&](const MapEntry& e) { return e.key == key; });
      if (existing != entries.end()) existing->value = std::move(val);
      else entries.push_back(MapEntry{std::move(key), std::move(val)});
    }
  }

  for (const auto& fdef : mdef->fields) {
    if (fdef.presence == Presence::Required && out.fields.find(fdef.number) == out.fields.end()) {
      return CodecError{CodecErrorCode::MissingRequiredField, "missing required proto2 field '" + fdef.name + "'"};
    }
  }
  return std::nullopt;
}

template <typename IntT>
bool parse_exact_int(json::Value v, IntT& out) noexcept {
  if (v.is_uint()) {
    const std::uint64_t uv = v.as_uint();
    if (uv > static_cast<std::uint64_t>(std::numeric_limits<IntT>::max())) return false;
    out = static_cast<IntT>(uv);
    return true;
  }
  if (v.is_int()) {
    const std::int64_t iv = v.as_int();
    if constexpr (std::is_unsigned_v<IntT>) {
      if (iv < 0) return false;
      const auto uv = static_cast<std::uint64_t>(iv);
      if (uv > static_cast<std::uint64_t>(std::numeric_limits<IntT>::max())) return false;
      out = static_cast<IntT>(uv);
      return true;
    } else {
      if (iv < static_cast<std::int64_t>(std::numeric_limits<IntT>::min()) ||
          iv > static_cast<std::int64_t>(std::numeric_limits<IntT>::max())) {
        return false;
      }
      out = static_cast<IntT>(iv);
      return true;
    }
  }
  if (v.is_string()) {
    const auto s = v.as_string();
    if (s.empty()) return false;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    return res.ec == std::errc{} && res.ptr == s.data() + s.size();
  }
  return false;
}

bool parse_json_scalar(const ValidatedGrpcDescriptor& desc,
                       const FieldDef& fdef,
                       json::Value v,
                       const CodecLimits& limits,
                       std::size_t depth,
                       GrpcScalar& out,
                       CodecError& err);

bool parse_json_message(const ValidatedGrpcDescriptor& desc,
                        std::size_t msg_index,
                        json::Value obj,
                        const CodecLimits& limits,
                        std::size_t depth,
                        GrpcMessage& out,
                        CodecError& err) {
  if (depth > limits.max_recursion_depth) {
    err = {CodecErrorCode::ResourceLimit, "JSON message recursion depth exceeded"};
    return false;
  }
  const MessageDef* mdef = desc.message_def(msg_index);
  if (!mdef) {
    err = {CodecErrorCode::InvalidSchemaIndex, "message index out of range"};
    return false;
  }
  if (!obj.is_object()) {
    err = {CodecErrorCode::InvalidJson, "expected JSON object for message '" + mdef->name + "'"};
    return false;
  }

  std::vector<bool> oneof_seen(mdef->oneofs.size(), false);
  std::unordered_set<std::uint32_t> seen_fields;

  for (const auto member : obj.members()) {
    const FieldDef* fdef = mdef->find_field_by_json_or_proto_name(member.key);
    if (!fdef) {
      err = {CodecErrorCode::InvalidJson, "unknown JSON field '" + std::string(member.key) + "'"};
      return false;
    }
    if (!seen_fields.insert(fdef->number).second) {
      err = {CodecErrorCode::InvalidJson, "duplicate JSON alias for field '" + fdef->name + "'"};
      return false;
    }
    if (member.value.is_null()) {
      if (fdef->presence == Presence::Required) {
        err = {CodecErrorCode::MissingRequiredField, "required field cannot be null"};
        return false;
      }
      continue;
    }
    if (fdef->oneof_index >= 0) {
      const auto idx = static_cast<std::size_t>(fdef->oneof_index);
      if (oneof_seen[idx]) {
        err = {CodecErrorCode::OneofConflict, "multiple oneof fields set in JSON"};
        return false;
      }
      oneof_seen[idx] = true;
    }

    if (fdef->cardinality == Cardinality::Singular) {
      GrpcScalar s;
      if (!parse_json_scalar(desc, *fdef, member.value, limits, depth, s, err)) return false;
      out.fields.emplace(fdef->number, std::move(s));
    } else if (fdef->cardinality == Cardinality::Repeated) {
      if (!member.value.is_array()) {
        err = {CodecErrorCode::InvalidJson, "expected JSON array for repeated field '" + fdef->name + "'"};
        return false;
      }
      std::vector<GrpcScalar> items;
      items.reserve(member.value.size());
      for (const auto elem : member.value.elements()) {
        GrpcScalar s;
        if (!parse_json_scalar(desc, *fdef, elem, limits, depth, s, err)) return false;
        items.push_back(std::move(s));
      }
      out.fields.emplace(fdef->number, std::move(items));
    } else {
      if (!member.value.is_object()) {
        err = {CodecErrorCode::InvalidJson, "expected JSON object for map field '" + fdef->name + "'"};
        return false;
      }
      const MessageDef* entry_def = desc.message_def(static_cast<std::size_t>(fdef->type_index));
      const FieldDef* key_def = entry_def ? entry_def->find_field_by_number(1) : nullptr;
      const FieldDef* val_def = entry_def ? entry_def->find_field_by_number(2) : nullptr;
      if (!key_def || !val_def) {
        err = {CodecErrorCode::InvalidSchemaIndex, "invalid map entry schema"};
        return false;
      }
      std::vector<MapEntry> entries;
      entries.reserve(member.value.size());
      for (const auto kv : member.value.members()) {
        GrpcScalar k;
        if (key_def->type == FieldType::Bool) {
          if (kv.key == "true") k = true;
          else if (kv.key == "false") k = false;
          else {
            err = {CodecErrorCode::InvalidJson, "invalid boolean map key"};
            return false;
          }
        } else if (key_def->type == FieldType::String) {
          if (!transport::ws_utf8_valid(kv.key)) {
            err = {CodecErrorCode::InvalidUtf8, "invalid UTF-8 in map key"};
            return false;
          }
          k = std::string(kv.key);
        } else {
          // Integer map key parsed from object member name string
          std::int64_t s64 = 0;
          std::uint64_t u64 = 0;
          switch (key_def->type) {
            case FieldType::Int32:
            case FieldType::Sint32:
            case FieldType::Sfixed32: {
              std::int32_t v32 = 0;
              const auto res = std::from_chars(kv.key.data(), kv.key.data() + kv.key.size(), v32);
              if (res.ec != std::errc{} || res.ptr != kv.key.data() + kv.key.size()) {
                err = {CodecErrorCode::InvalidJson, "invalid int32 map key"};
                return false;
              }
              k = v32;
              break;
            }
            case FieldType::Uint32:
            case FieldType::Fixed32: {
              std::uint32_t v32 = 0;
              const auto res = std::from_chars(kv.key.data(), kv.key.data() + kv.key.size(), v32);
              if (res.ec != std::errc{} || res.ptr != kv.key.data() + kv.key.size()) {
                err = {CodecErrorCode::InvalidJson, "invalid uint32 map key"};
                return false;
              }
              k = v32;
              break;
            }
            case FieldType::Int64:
            case FieldType::Sint64:
            case FieldType::Sfixed64: {
              const auto res = std::from_chars(kv.key.data(), kv.key.data() + kv.key.size(), s64);
              if (res.ec != std::errc{} || res.ptr != kv.key.data() + kv.key.size()) {
                err = {CodecErrorCode::InvalidJson, "invalid int64 map key"};
                return false;
              }
              k = s64;
              break;
            }
            case FieldType::Uint64:
            case FieldType::Fixed64: {
              const auto res = std::from_chars(kv.key.data(), kv.key.data() + kv.key.size(), u64);
              if (res.ec != std::errc{} || res.ptr != kv.key.data() + kv.key.size()) {
                err = {CodecErrorCode::InvalidJson, "invalid uint64 map key"};
                return false;
              }
              k = u64;
              break;
            }
            default:
              err = {CodecErrorCode::InvalidSchemaIndex, "unsupported map key type"};
              return false;
          }
        }
        GrpcScalar mv;
        if (!parse_json_scalar(desc, *val_def, kv.value, limits, depth + 1, mv, err)) return false;
        entries.push_back(MapEntry{std::move(k), std::move(mv)});
      }
      out.fields.emplace(fdef->number, std::move(entries));
    }
  }

  for (const auto& fdef : mdef->fields) {
    if (fdef.presence == Presence::Required && out.fields.find(fdef.number) == out.fields.end()) {
      err = {CodecErrorCode::MissingRequiredField, "missing required proto2 field '" + fdef.name + "'"};
      return false;
    }
  }
  return true;
}

bool parse_json_scalar(const ValidatedGrpcDescriptor& desc,
                       const FieldDef& fdef,
                       json::Value v,
                       const CodecLimits& limits,
                       std::size_t depth,
                       GrpcScalar& out,
                       CodecError& err) {
  switch (fdef.type) {
    case FieldType::Double: {
      if (v.is_string()) {
        const auto s = v.as_string();
        if (s == "NaN") { out = std::numeric_limits<double>::quiet_NaN(); return true; }
        if (s == "Infinity") { out = std::numeric_limits<double>::infinity(); return true; }
        if (s == "-Infinity") { out = -std::numeric_limits<double>::infinity(); return true; }
      }
      if (!v.is_number()) {
        err = {CodecErrorCode::InvalidJson, "expected number for double"};
        return false;
      }
      const double d = v.as_double();
      if (!std::isfinite(d)) {
        err = {CodecErrorCode::InvalidJson, "non-finite double"};
        return false;
      }
      out = d;
      return true;
    }
    case FieldType::Float: {
      if (v.is_string()) {
        const auto s = v.as_string();
        if (s == "NaN") { out = std::numeric_limits<float>::quiet_NaN(); return true; }
        if (s == "Infinity") { out = std::numeric_limits<float>::infinity(); return true; }
        if (s == "-Infinity") { out = -std::numeric_limits<float>::infinity(); return true; }
      }
      if (!v.is_number()) {
        err = {CodecErrorCode::InvalidJson, "expected number for float"};
        return false;
      }
      const double d = v.as_double();
      if (!std::isfinite(d) || d < -std::numeric_limits<float>::max() || d > std::numeric_limits<float>::max()) {
        err = {CodecErrorCode::InvalidJson, "float out of range"};
        return false;
      }
      out = static_cast<float>(d);
      return true;
    }
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64: {
      std::int64_t val = 0;
      if (!parse_exact_int(v, val)) {
        err = {CodecErrorCode::InvalidJson, "invalid int64 JSON value"};
        return false;
      }
      out = val;
      return true;
    }
    case FieldType::Uint64:
    case FieldType::Fixed64: {
      std::uint64_t val = 0;
      if (!parse_exact_int(v, val)) {
        err = {CodecErrorCode::InvalidJson, "invalid uint64 JSON value"};
        return false;
      }
      out = val;
      return true;
    }
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32: {
      std::int32_t val = 0;
      if (!parse_exact_int(v, val)) {
        err = {CodecErrorCode::InvalidJson, "invalid int32 JSON value"};
        return false;
      }
      out = val;
      return true;
    }
    case FieldType::Uint32:
    case FieldType::Fixed32: {
      std::uint32_t val = 0;
      if (!parse_exact_int(v, val)) {
        err = {CodecErrorCode::InvalidJson, "invalid uint32 JSON value"};
        return false;
      }
      out = val;
      return true;
    }
    case FieldType::Bool:
      if (!v.is_bool()) {
        err = {CodecErrorCode::InvalidJson, "expected boolean"};
        return false;
      }
      out = v.as_bool();
      return true;
    case FieldType::String:
      if (!v.is_string()) {
        err = {CodecErrorCode::InvalidJson, "expected string"};
        return false;
      }
      if (!transport::ws_utf8_valid(v.as_string())) {
        err = {CodecErrorCode::InvalidUtf8, "invalid UTF-8 string"};
        return false;
      }
      out = std::string(v.as_string());
      return true;
    case FieldType::Bytes: {
      if (!v.is_string()) {
        err = {CodecErrorCode::InvalidJson, "expected base64 string for bytes"};
        return false;
      }
      std::string decoded;
      if (!decode_grpc_base64(v.as_string(), decoded, limits.max_message_bytes)) {
        err = {CodecErrorCode::InvalidJson, "invalid base64 for bytes"};
        return false;
      }
      out = GrpcBytes{std::move(decoded)};
      return true;
    }
    case FieldType::Enum: {
      const EnumDef* edef = desc.enum_def(static_cast<std::size_t>(fdef.type_index));
      if (!edef) {
        err = {CodecErrorCode::InvalidSchemaIndex, "enum index out of range"};
        return false;
      }
      if (v.is_string()) {
        const auto num = edef->find_number(v.as_string());
        if (!num) {
          err = {CodecErrorCode::InvalidEnumValue, "unknown enum name in JSON"};
          return false;
        }
        out = GrpcEnumValue{*num};
        return true;
      }
      std::int32_t num = 0;
      if (!parse_exact_int(v, num)) {
        err = {CodecErrorCode::InvalidJson, "invalid enum JSON value"};
        return false;
      }
      if (edef->closed && !edef->contains_number(num)) {
        err = {CodecErrorCode::InvalidEnumValue, "unknown closed proto2 enum number"};
        return false;
      }
      out = GrpcEnumValue{num};
      return true;
    }
    case FieldType::Message: {
      GrpcMessage sub;
      if (!parse_json_message(desc, static_cast<std::size_t>(fdef.type_index), v, limits, depth + 1, sub, err)) {
        return false;
      }
      out = MessageBox{std::move(sub)};
      return true;
    }
  }
  return false;
}

class JsonWriter {
 public:
  explicit JsonWriter(std::size_t max_bytes) : max_bytes_(max_bytes) {}

  bool append(std::string_view s) {
    if (overflow_) return false;
    if (s.size() > max_bytes_ - out_.size()) {
      overflow_ = true;
      return false;
    }
    out_.append(s);
    return true;
  }
  bool append_char(char c) { return append(std::string_view(&c, 1)); }
  bool overflow() const noexcept { return overflow_; }
  std::string take() { return std::move(out_); }

 private:
  std::string out_;
  std::size_t max_bytes_ = 0;
  bool overflow_ = false;
};

bool write_json_scalar(const ValidatedGrpcDescriptor& desc,
                       const FieldDef& fdef,
                       const GrpcScalar& s,
                       const JsonOptions& opts,
                       std::size_t depth,
                       std::size_t max_depth,
                       JsonWriter& w,
                       CodecError& err);

bool write_json_message(const ValidatedGrpcDescriptor& desc,
                        std::size_t msg_index,
                        const GrpcMessage& msg,
                        const JsonOptions& opts,
                        std::size_t depth,
                        std::size_t max_depth,
                        JsonWriter& w,
                        CodecError& err) {
  if (depth > max_depth) {
    err = {CodecErrorCode::ResourceLimit, "JSON serialization depth exceeded"};
    return false;
  }
  const MessageDef* mdef = desc.message_def(msg_index);
  if (!mdef) {
    err = {CodecErrorCode::InvalidSchemaIndex, "message index out of range"};
    return false;
  }
  if (!w.append_char('{')) {
    err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
    return false;
  }
  bool first = true;
  auto write_key = [&](std::string_view key) -> bool {
    if (!first && !w.append_char(',')) return false;
    first = false;
    const std::string quoted = json::quote(key);
    if (quoted.empty()) {
      err = {CodecErrorCode::InvalidUtf8, "invalid UTF-8 in key"};
      return false;
    }
    return w.append(quoted) && w.append_char(':');
  };

  for (const auto& fdef : mdef->fields) {
    const auto it = msg.fields.find(fdef.number);
    const std::string_view key_name = opts.use_proto_names ? fdef.name : fdef.json_name;
    if (it == msg.fields.end()) {
      if (!opts.emit_defaults || fdef.presence == Presence::Explicit || fdef.presence == Presence::Required ||
          fdef.type == FieldType::Message) {
        continue;
      }
      if (fdef.cardinality == Cardinality::Singular) {
        if (!write_key(key_name)) {
          if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
        if (!write_json_scalar(desc, fdef, default_scalar_for(desc, fdef), opts, depth, max_depth, w, err)) {
          return false;
        }
      } else if (fdef.cardinality == Cardinality::Repeated) {
        if (!write_key(key_name) || !w.append("[]")) {
          if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
      } else {
        if (!write_key(key_name) || !w.append("{}")) {
          if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
      }
      continue;
    }

    const FieldValue& fv = it->second;
    if (fdef.cardinality == Cardinality::Singular) {
      const auto* s = std::get_if<GrpcScalar>(&fv);
      if (!s) {
        err = {CodecErrorCode::TypeMismatch, "expected scalar FieldValue for singular field"};
        return false;
      }
      if (!opts.emit_defaults && fdef.presence == Presence::Implicit && is_zero_default_scalar(fdef, *s)) {
        continue;
      }
      if (!write_key(key_name)) {
        if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
        return false;
      }
      if (!write_json_scalar(desc, fdef, *s, opts, depth, max_depth, w, err)) return false;
    } else if (fdef.cardinality == Cardinality::Repeated) {
      const auto* vec = std::get_if<std::vector<GrpcScalar>>(&fv);
      if (!vec) {
        err = {CodecErrorCode::TypeMismatch, "expected vector<GrpcScalar> for repeated field"};
        return false;
      }
      if (vec->empty() && !opts.emit_defaults) continue;
      if (!write_key(key_name) || !w.append_char('[')) {
        if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
        return false;
      }
      for (std::size_t i = 0; i < vec->size(); ++i) {
        if (i > 0 && !w.append_char(',')) {
          err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
        if (!write_json_scalar(desc, fdef, (*vec)[i], opts, depth, max_depth, w, err)) return false;
      }
      if (!w.append_char(']')) {
        err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
        return false;
      }
    } else {
      const auto* entries = std::get_if<std::vector<MapEntry>>(&fv);
      if (!entries) {
        err = {CodecErrorCode::TypeMismatch, "expected vector<MapEntry> for map field"};
        return false;
      }
      if (entries->empty() && !opts.emit_defaults) continue;
      const MessageDef* entry_def = desc.message_def(static_cast<std::size_t>(fdef.type_index));
      const FieldDef* key_def = entry_def ? entry_def->find_field_by_number(1) : nullptr;
      const FieldDef* val_def = entry_def ? entry_def->find_field_by_number(2) : nullptr;
      if (!key_def || !val_def) {
        err = {CodecErrorCode::InvalidSchemaIndex, "invalid map entry schema"};
        return false;
      }
      if (!write_key(key_name) || !w.append_char('{')) {
        if (w.overflow()) err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
        return false;
      }
      for (std::size_t i = 0; i < entries->size(); ++i) {
        if (i > 0 && !w.append_char(',')) {
          err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
        const auto& ek = (*entries)[i].key;
        std::string key_str;
        auto mismatch_key = [&]() {
          err = {CodecErrorCode::TypeMismatch, "map entry key variant mismatch"};
          return false;
        };
        switch (key_def->type) {
          case FieldType::Bool: {
            const auto* p = std::get_if<bool>(&ek);
            if (!p) return mismatch_key();
            key_str = *p ? "true" : "false";
            break;
          }
          case FieldType::String: {
            const auto* p = std::get_if<std::string>(&ek);
            if (!p) return mismatch_key();
            key_str = *p;
            break;
          }
          case FieldType::Int32:
          case FieldType::Sint32:
          case FieldType::Sfixed32: {
            const auto* p = std::get_if<std::int32_t>(&ek);
            if (!p) return mismatch_key();
            key_str = std::to_string(*p);
            break;
          }
          case FieldType::Uint32:
          case FieldType::Fixed32: {
            const auto* p = std::get_if<std::uint32_t>(&ek);
            if (!p) return mismatch_key();
            key_str = std::to_string(*p);
            break;
          }
          case FieldType::Int64:
          case FieldType::Sint64:
          case FieldType::Sfixed64: {
            const auto* p = std::get_if<std::int64_t>(&ek);
            if (!p) return mismatch_key();
            key_str = std::to_string(*p);
            break;
          }
          case FieldType::Uint64:
          case FieldType::Fixed64: {
            const auto* p = std::get_if<std::uint64_t>(&ek);
            if (!p) return mismatch_key();
            key_str = std::to_string(*p);
            break;
          }
          default: err = {CodecErrorCode::TypeMismatch, "unsupported map key type"}; return false;
        }
        const std::string quoted = json::quote(key_str);
        if (quoted.empty()) {
          err = {CodecErrorCode::InvalidUtf8, "invalid UTF-8 in map key"};
          return false;
        }
        if (!w.append(quoted) || !w.append_char(':')) {
          err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
          return false;
        }
        if (!write_json_scalar(desc, *val_def, (*entries)[i].value, opts, depth + 1, max_depth, w, err)) return false;
      }
      if (!w.append_char('}')) {
        err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
        return false;
      }
    }
  }
  if (!w.append_char('}')) {
    err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
    return false;
  }
  return true;
}

bool write_json_scalar(const ValidatedGrpcDescriptor& desc,
                       const FieldDef& fdef,
                       const GrpcScalar& s,
                       const JsonOptions& opts,
                       std::size_t depth,
                       std::size_t max_depth,
                       JsonWriter& w,
                       CodecError& err) {
  auto append_checked = [&](std::string_view sv) -> bool {
    if (!w.append(sv)) {
      err = {CodecErrorCode::ResourceLimit, "max_json_bytes exceeded"};
      return false;
    }
    return true;
  };
  auto mismatch = [&]() {
    err = {CodecErrorCode::TypeMismatch, "scalar variant does not match field schema type"};
    return false;
  };
  switch (fdef.type) {
    case FieldType::Double: {
      const auto* dp = std::get_if<double>(&s);
      if (!dp) return mismatch();
      const double d = *dp;
      if (!std::isfinite(d)) return append_checked(std::isnan(d) ? "\"NaN\"" : (d > 0 ? "\"Infinity\"" : "\"-Infinity\""));
      std::array<char, 64> buf{};
      const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), d);
      if (res.ec != std::errc{}) {
        err = {CodecErrorCode::InvalidJson, "failed to format double"};
        return false;
      }
      return append_checked(std::string_view(buf.data(), static_cast<std::size_t>(res.ptr - buf.data())));
    }
    case FieldType::Float: {
      const auto* fp = std::get_if<float>(&s);
      if (!fp) return mismatch();
      const float f = *fp;
      if (!std::isfinite(f)) return append_checked(std::isnan(f) ? "\"NaN\"" : (f > 0 ? "\"Infinity\"" : "\"-Infinity\""));
      std::array<char, 64> buf{};
      const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), f);
      if (res.ec != std::errc{}) {
        err = {CodecErrorCode::InvalidJson, "failed to format float"};
        return false;
      }
      return append_checked(std::string_view(buf.data(), static_cast<std::size_t>(res.ptr - buf.data())));
    }
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64: {
      const auto* vp = std::get_if<std::int64_t>(&s);
      if (!vp) return mismatch();
      const std::string str = std::to_string(*vp);
      return opts.int64_as_string ? append_checked("\"" + str + "\"") : append_checked(str);
    }
    case FieldType::Uint64:
    case FieldType::Fixed64: {
      const auto* vp = std::get_if<std::uint64_t>(&s);
      if (!vp) return mismatch();
      const std::string str = std::to_string(*vp);
      return opts.int64_as_string ? append_checked("\"" + str + "\"") : append_checked(str);
    }
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32: {
      const auto* vp = std::get_if<std::int32_t>(&s);
      if (!vp) return mismatch();
      return append_checked(std::to_string(*vp));
    }
    case FieldType::Uint32:
    case FieldType::Fixed32: {
      const auto* vp = std::get_if<std::uint32_t>(&s);
      if (!vp) return mismatch();
      return append_checked(std::to_string(*vp));
    }
    case FieldType::Bool: {
      const auto* vp = std::get_if<bool>(&s);
      if (!vp) return mismatch();
      return append_checked(*vp ? "true" : "false");
    }
    case FieldType::String: {
      const auto* vp = std::get_if<std::string>(&s);
      if (!vp) return mismatch();
      const std::string quoted = json::quote(*vp);
      if (quoted.empty()) {
        err = {CodecErrorCode::InvalidUtf8, "invalid UTF-8 in string"};
        return false;
      }
      return append_checked(quoted);
    }
    case FieldType::Bytes: {
      const auto* bp = std::get_if<GrpcBytes>(&s);
      if (!bp) return mismatch();
      const auto& bytes = bp->data;
      std::string b64;
      // Standard padded base64 for ProtoJSON bytes
      static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
      b64.reserve(((bytes.size() + 2u) / 3u) * 4u);
      const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
      for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t c = (std::uint32_t{p[i]} << 16) |
                                (i + 1 < bytes.size() ? std::uint32_t{p[i + 1]} << 8 : 0u) |
                                (i + 2 < bytes.size() ? std::uint32_t{p[i + 2]} : 0u);
        b64.push_back(kAlpha[(c >> 18) & 63u]);
        b64.push_back(kAlpha[(c >> 12) & 63u]);
        b64.push_back(i + 1 < bytes.size() ? kAlpha[(c >> 6) & 63u] : '=');
        b64.push_back(i + 2 < bytes.size() ? kAlpha[c & 63u] : '=');
      }
      return append_checked("\"" + b64 + "\"");
    }
    case FieldType::Enum: {
      const auto* ep = std::get_if<GrpcEnumValue>(&s);
      if (!ep) return mismatch();
      const std::int32_t num = ep->number;
      const EnumDef* edef = desc.enum_def(static_cast<std::size_t>(fdef.type_index));
      if (opts.enums_as_strings && edef) {
        if (const auto name = edef->find_name(num)) {
          return append_checked(json::quote(*name));
        }
      }
      return append_checked(std::to_string(num));
    }
    case FieldType::Message: {
      const auto* mp = std::get_if<MessageBox>(&s);
      if (!mp) return mismatch();
      return write_json_message(desc, static_cast<std::size_t>(fdef.type_index),
                                mp->get(), opts, depth + 1, max_depth, w, err);
    }
  }
  return false;
}

}  // namespace

std::optional<CodecError> encode_message(const ValidatedGrpcDescriptor& descriptor,
                                         std::size_t message_index,
                                         const GrpcMessage& message,
                                         std::string& out,
                                         const CodecLimits& limits) {
  out.clear();
  std::size_t unknown_bytes_used = 0;
  auto err = encode_impl(descriptor, message_index, message, out, limits, 0, limits.max_message_bytes, unknown_bytes_used);
  if (err) out.clear();
  return err;
}

std::variant<GrpcMessage, CodecError> decode_message(const ValidatedGrpcDescriptor& descriptor,
                                                     std::size_t message_index,
                                                     std::string_view wire,
                                                     const CodecLimits& limits) {
  if (wire.size() > limits.max_message_bytes) {
    return CodecError{CodecErrorCode::ResourceLimit, "wire message exceeds max_message_bytes"};
  }
  GrpcMessage out;
  std::size_t fields_remaining = limits.max_field_count;
  std::size_t unknown_bytes_used = 0;
  if (auto err = decode_impl(descriptor, message_index, wire, out, limits, 0, fields_remaining, unknown_bytes_used)) {
    return std::move(*err);
  }
  return out;
}

std::variant<GrpcMessage, CodecError> message_from_json(const ValidatedGrpcDescriptor& descriptor,
                                                        std::size_t message_index,
                                                        json::Value object,
                                                        const CodecLimits& limits) {
  GrpcMessage out;
  CodecError err;
  if (!parse_json_message(descriptor, message_index, object, limits, 0, out, err)) return err;
  return out;
}

std::variant<std::string, CodecError> message_to_json(const ValidatedGrpcDescriptor& descriptor,
                                                      std::size_t message_index,
                                                      const GrpcMessage& message,
                                                      const JsonOptions& options,
                                                      std::size_t max_recursion_depth) {
  JsonWriter w(options.max_json_bytes);
  CodecError err;
  if (!write_json_message(descriptor, message_index, message, options, 0, max_recursion_depth, w, err)) {
    return err;
  }
  return w.take();
}

}  // namespace sp::grpc
