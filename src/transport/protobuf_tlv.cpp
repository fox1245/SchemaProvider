#include "transport/protobuf_tlv.h"

#include <bit>
#include <limits>

namespace sp::transport::pb {
namespace {

std::size_t varint_encoded_size(std::uint64_t value) noexcept {
  std::size_t n = 1;
  while (value >= 0x80u) {
    value >>= 7;
    ++n;
  }
  return n;
}

}  // namespace

TlvError decode_varint64(std::string_view& input, std::uint64_t& out) noexcept {
  std::uint64_t result = 0;
  std::size_t count = 0;
  while (true) {
    if (count >= input.size()) return TlvError::Truncated;
    if (count == 10) return TlvError::VarintOverflow;
    const unsigned char byte = static_cast<unsigned char>(input[count]);
    if (count == 9 && byte > 0x01u) return TlvError::VarintOverflow;
    result |= static_cast<std::uint64_t>(byte & 0x7fu) << (count * 7);
    ++count;
    if ((byte & 0x80u) == 0u) {
      if (count > 1 && byte == 0x00u) return TlvError::OverlongVarint;
      input.remove_prefix(count);
      out = result;
      return TlvError::None;
    }
  }
}

TlvError decode_varint32_strict(std::string_view& input, std::uint32_t& out) noexcept {
  std::string_view tmp = input;
  std::uint64_t v = 0;
  const TlvError err = decode_varint64(tmp, v);
  if (err != TlvError::None) return err;
  if (v > std::numeric_limits<std::uint32_t>::max()) return TlvError::VarintOverflow;
  input = tmp;
  out = static_cast<std::uint32_t>(v);
  return TlvError::None;
}

void encode_varint64(std::uint64_t value, std::string& out) {
  while (value >= 0x80u) {
    out.push_back(static_cast<char>((value & 0x7fu) | 0x80u));
    value >>= 7;
  }
  out.push_back(static_cast<char>(value));
}

void encode_int32_varint(std::int32_t value, std::string& out) {
  const auto extended = static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
  encode_varint64(extended, out);
}

std::uint32_t zigzag_encode32(std::int32_t v) noexcept {
  const auto uv = static_cast<std::uint32_t>(v);
  return (uv << 1) ^ static_cast<std::uint32_t>(v >> 31);
}

std::int32_t zigzag_decode32(std::uint32_t v) noexcept {
  return static_cast<std::int32_t>((v >> 1) ^ (~(v & 1u) + 1u));
}

std::uint64_t zigzag_encode64(std::int64_t v) noexcept {
  const auto uv = static_cast<std::uint64_t>(v);
  return (uv << 1) ^ static_cast<std::uint64_t>(v >> 63);
}

std::int64_t zigzag_decode64(std::uint64_t v) noexcept {
  return static_cast<std::int64_t>((v >> 1) ^ (~(v & 1ull) + 1ull));
}

void encode_fixed32(std::uint32_t v, std::string& out) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
  }
}

bool decode_fixed32(std::string_view& input, std::uint32_t& out) noexcept {
  if (input.size() < 4) return false;
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<std::uint32_t>(static_cast<unsigned char>(input[static_cast<std::size_t>(i)])) << (i * 8);
  }
  input.remove_prefix(4);
  out = v;
  return true;
}

void encode_fixed64(std::uint64_t v, std::string& out) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<char>((v >> (i * 8)) & 0xffu));
  }
}

bool decode_fixed64(std::string_view& input, std::uint64_t& out) noexcept {
  if (input.size() < 8) return false;
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(static_cast<unsigned char>(input[static_cast<std::size_t>(i)])) << (i * 8);
  }
  input.remove_prefix(8);
  out = v;
  return true;
}

void encode_float(float v, std::string& out) {
  encode_fixed32(std::bit_cast<std::uint32_t>(v), out);
}

bool decode_float(std::string_view& input, float& out) noexcept {
  std::uint32_t bits = 0;
  if (!decode_fixed32(input, bits)) return false;
  out = std::bit_cast<float>(bits);
  return true;
}

void encode_double(double v, std::string& out) {
  encode_fixed64(std::bit_cast<std::uint64_t>(v), out);
}

bool decode_double(std::string_view& input, double& out) noexcept {
  std::uint64_t bits = 0;
  if (!decode_fixed64(input, bits)) return false;
  out = std::bit_cast<double>(bits);
  return true;
}

TlvReader::NextStatus TlvReader::next(RawField& out) noexcept {
  if (error_ != TlvError::None) return NextStatus::Error;
  if (cursor_.empty()) return NextStatus::Eof;
  if (fields_read_ >= limits_.max_fields) {
    error_ = TlvError::LimitExceeded;
    return NextStatus::Error;
  }

  const char* const field_start = cursor_.data();
  std::uint32_t tag = 0;
  const TlvError tag_err = decode_varint32_strict(cursor_, tag);
  if (tag_err != TlvError::None) {
    error_ = tag_err;
    return NextStatus::Error;
  }

  const std::uint8_t raw_wire = static_cast<std::uint8_t>(tag & 0x07u);
  const std::uint32_t field_number = tag >> 3;
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return NextStatus::Error;
  }
  if (!is_supported_wire_type(raw_wire)) {
    error_ = TlvError::InvalidWireType;
    return NextStatus::Error;
  }

  out = RawField{};
  out.field_number = field_number;
  out.wire_type = static_cast<WireType>(raw_wire);

  switch (out.wire_type) {
    case WireType::Varint: {
      const char* const val_start = cursor_.data();
      std::uint64_t val = 0;
      const TlvError val_err = decode_varint64(cursor_, val);
      if (val_err != TlvError::None) {
        error_ = val_err;
        return NextStatus::Error;
      }
      out.varint = val;
      out.raw_value = std::string_view(val_start, static_cast<std::size_t>(cursor_.data() - val_start));
      break;
    }
    case WireType::Fixed64: {
      if (cursor_.size() < 8) {
        error_ = TlvError::Truncated;
        return NextStatus::Error;
      }
      out.raw_value = cursor_.substr(0, 8);
      (void)decode_fixed64(cursor_, out.varint);
      break;
    }
    case WireType::LengthDelimited: {
      std::uint32_t len = 0;
      const TlvError len_err = decode_varint32_strict(cursor_, len);
      if (len_err != TlvError::None) {
        error_ = len_err;
        return NextStatus::Error;
      }
      if (static_cast<std::size_t>(len) > kMaxLenFieldBytes) {
        error_ = TlvError::LimitExceeded;
        return NextStatus::Error;
      }
      if (static_cast<std::size_t>(len) > cursor_.size()) {
        error_ = TlvError::Truncated;
        return NextStatus::Error;
      }
      out.raw_value = cursor_.substr(0, len);
      cursor_.remove_prefix(len);
      break;
    }
    case WireType::Fixed32: {
      if (cursor_.size() < 4) {
        error_ = TlvError::Truncated;
        return NextStatus::Error;
      }
      out.raw_value = cursor_.substr(0, 4);
      std::uint32_t v32 = 0;
      (void)decode_fixed32(cursor_, v32);
      out.varint = v32;
      break;
    }
    case WireType::StartGroup:
    case WireType::EndGroup:
      error_ = TlvError::InvalidWireType;
      return NextStatus::Error;
  }

  out.raw_bytes = std::string_view(field_start, static_cast<std::size_t>(cursor_.data() - field_start));
  ++fields_read_;
  return NextStatus::HasField;
}

bool TlvWriter::reserve_additional(std::size_t need) noexcept {
  if (error_ != TlvError::None) return false;
  const std::size_t used = bytes_written();
  if (need > max_bytes_ - used) {
    error_ = TlvError::LimitExceeded;
    return false;
  }
  return true;
}

bool TlvWriter::write_raw(std::string_view bytes) {
  if (!reserve_additional(bytes.size())) return false;
  out_.append(bytes.data(), bytes.size());
  return true;
}

bool TlvWriter::write_tag(std::uint32_t field_number, WireType wire_type) {
  const auto wt = static_cast<std::uint8_t>(wire_type);
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return false;
  }
  if (!is_supported_wire_type(wt)) {
    error_ = TlvError::InvalidWireType;
    return false;
  }
  const std::uint32_t tag = (field_number << 3) | wt;
  if (!reserve_additional(varint_encoded_size(tag))) return false;
  encode_varint64(tag, out_);
  return true;
}

bool TlvWriter::write_varint(std::uint32_t field_number, std::uint64_t value) {
  const std::size_t tag_bytes = varint_encoded_size((static_cast<std::uint32_t>(field_number) << 3) | 0u);
  const std::size_t val_bytes = varint_encoded_size(value);
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return false;
  }
  if (!reserve_additional(tag_bytes + val_bytes)) return false;
  encode_varint64((field_number << 3) | 0u, out_);
  encode_varint64(value, out_);
  return true;
}

bool TlvWriter::write_int32(std::uint32_t field_number, std::int32_t value) {
  return write_varint(field_number, static_cast<std::uint64_t>(static_cast<std::int64_t>(value)));
}

bool TlvWriter::write_sint32(std::uint32_t field_number, std::int32_t value) {
  return write_varint(field_number, zigzag_encode32(value));
}

bool TlvWriter::write_sint64(std::uint32_t field_number, std::int64_t value) {
  return write_varint(field_number, zigzag_encode64(value));
}

bool TlvWriter::write_fixed32(std::uint32_t field_number, std::uint32_t value) {
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return false;
  }
  const std::uint32_t tag = (field_number << 3) | static_cast<std::uint32_t>(WireType::Fixed32);
  if (!reserve_additional(varint_encoded_size(tag) + 4u)) return false;
  encode_varint64(tag, out_);
  encode_fixed32(value, out_);
  return true;
}

bool TlvWriter::write_fixed64(std::uint32_t field_number, std::uint64_t value) {
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return false;
  }
  const std::uint32_t tag = (field_number << 3) | static_cast<std::uint32_t>(WireType::Fixed64);
  if (!reserve_additional(varint_encoded_size(tag) + 8u)) return false;
  encode_varint64(tag, out_);
  encode_fixed64(value, out_);
  return true;
}

bool TlvWriter::write_float(std::uint32_t field_number, float value) {
  return write_fixed32(field_number, std::bit_cast<std::uint32_t>(value));
}

bool TlvWriter::write_double(std::uint32_t field_number, double value) {
  return write_fixed64(field_number, std::bit_cast<std::uint64_t>(value));
}

bool TlvWriter::write_length_delimited(std::uint32_t field_number, std::string_view payload) {
  if (!is_valid_field_number(field_number)) {
    error_ = TlvError::InvalidFieldNumber;
    return false;
  }
  if (payload.size() > kMaxLenFieldBytes) {
    error_ = TlvError::LimitExceeded;
    return false;
  }
  const std::uint32_t tag = (field_number << 3) | static_cast<std::uint32_t>(WireType::LengthDelimited);
  const std::size_t len_bytes = varint_encoded_size(payload.size());
  const std::size_t tag_bytes = varint_encoded_size(tag);
  if (payload.size() > std::numeric_limits<std::size_t>::max() - tag_bytes - len_bytes) {
    error_ = TlvError::LimitExceeded;
    return false;
  }
  if (!reserve_additional(tag_bytes + len_bytes + payload.size())) return false;
  encode_varint64(tag, out_);
  encode_varint64(payload.size(), out_);
  out_.append(payload.data(), payload.size());
  return true;
}

}  // namespace sp::transport::pb
