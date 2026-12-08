#pragma once
// Pure bounded Protobuf Tag-Length-Value (TLV) wire reader and writer.
// Standard-library only (zero dependency on libprotobuf, yyjson, or libcurl).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sp::transport::pb {

enum class WireType : std::uint8_t {
  Varint = 0,
  Fixed64 = 1,
  LengthDelimited = 2,
  StartGroup = 3,
  EndGroup = 4,
  Fixed32 = 5,
};

enum class TlvError : std::uint8_t {
  None,
  Truncated,
  OverlongVarint,
  VarintOverflow,
  InvalidFieldNumber,
  InvalidWireType,
  LimitExceeded,
};

inline constexpr std::uint32_t kMaxFieldNumber = (1u << 29) - 1u;
inline constexpr std::size_t kMaxLenFieldBytes = 0x7fffffffu;

constexpr bool is_valid_field_number(std::uint32_t field_number) noexcept {
  return field_number >= 1u && field_number <= kMaxFieldNumber &&
         !(field_number >= 19000u && field_number <= 19999u);
}

constexpr bool is_supported_wire_type(std::uint8_t wire_type) noexcept {
  return wire_type == 0u || wire_type == 1u || wire_type == 2u || wire_type == 5u;
}

// Strict Base-128 unsigned varint codec (rejects >10 bytes, 64-bit overflow, and non-canonical overlong encodings).
TlvError decode_varint64(std::string_view& input, std::uint64_t& out) noexcept;
TlvError decode_varint32_strict(std::string_view& input, std::uint32_t& out) noexcept;
void encode_varint64(std::uint64_t value, std::string& out);
// Protobuf encodes negative int32/enum values as 10-byte two's-complement 64-bit varints.
void encode_int32_varint(std::int32_t value, std::string& out);

std::uint32_t zigzag_encode32(std::int32_t v) noexcept;
std::int32_t zigzag_decode32(std::uint32_t v) noexcept;
std::uint64_t zigzag_encode64(std::int64_t v) noexcept;
std::int64_t zigzag_decode64(std::uint64_t v) noexcept;

void encode_fixed32(std::uint32_t v, std::string& out);
bool decode_fixed32(std::string_view& input, std::uint32_t& out) noexcept;
void encode_fixed64(std::uint64_t v, std::string& out);
bool decode_fixed64(std::string_view& input, std::uint64_t& out) noexcept;
void encode_float(float v, std::string& out);
bool decode_float(std::string_view& input, float& out) noexcept;
void encode_double(double v, std::string& out);
bool decode_double(std::string_view& input, double& out) noexcept;

struct RawField {
  std::uint32_t field_number = 0;
  WireType wire_type = WireType::Varint;
  std::uint64_t varint = 0;
  // For Varint/Fixed32/Fixed64: the encoded value bytes. For LengthDelimited: the payload slice (excluding length prefix).
  std::string_view raw_value;
  // Full `tag + [len] + value` wire slice for verbatim Opaque unknown-field preservation.
  std::string_view raw_bytes;
};

struct TlvReaderLimits {
  std::size_t max_fields = 65536;
};

class TlvReader {
 public:
  enum class NextStatus : std::uint8_t { HasField, Eof, Error };

  explicit TlvReader(std::string_view wire, TlvReaderLimits limits = {}) noexcept
      : cursor_(wire), limits_(limits) {}

  NextStatus next(RawField& out) noexcept;
  TlvError error() const noexcept { return error_; }
  std::size_t fields_read() const noexcept { return fields_read_; }
  bool eof() const noexcept { return cursor_.empty() && error_ == TlvError::None; }

 private:
  std::string_view cursor_;
  TlvReaderLimits limits_;
  std::size_t fields_read_ = 0;
  TlvError error_ = TlvError::None;
};

class TlvWriter {
 public:
  TlvWriter(std::string& out, std::size_t max_bytes) noexcept
      : out_(out), initial_size_(out.size()), max_bytes_(max_bytes) {}

  bool write_raw(std::string_view bytes);
  bool write_tag(std::uint32_t field_number, WireType wire_type);
  bool write_varint(std::uint32_t field_number, std::uint64_t value);
  bool write_int32(std::uint32_t field_number, std::int32_t value);
  bool write_sint32(std::uint32_t field_number, std::int32_t value);
  bool write_sint64(std::uint32_t field_number, std::int64_t value);
  bool write_fixed32(std::uint32_t field_number, std::uint32_t value);
  bool write_fixed64(std::uint32_t field_number, std::uint64_t value);
  bool write_float(std::uint32_t field_number, float value);
  bool write_double(std::uint32_t field_number, double value);
  bool write_length_delimited(std::uint32_t field_number, std::string_view payload);

  TlvError error() const noexcept { return error_; }
  std::size_t bytes_written() const noexcept { return out_.size() - initial_size_; }

 private:
  bool reserve_additional(std::size_t need) noexcept;

  std::string& out_;
  std::size_t initial_size_ = 0;
  std::size_t max_bytes_ = 0;
  TlvError error_ = TlvError::None;
};

}  // namespace sp::transport::pb
