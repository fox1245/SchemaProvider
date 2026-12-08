#pragma once
// Generic typed Protobuf message model, bounded TLV encoder/decoder, and closed JSON helpers (sp_grpc).
// Public header: stdlib and installed SchemaProvider headers only.

#include "grpc/descriptor.h"
#include "json/json.h"
#include "transport/protobuf_tlv.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::grpc {

enum class UnknownFieldPolicy : std::uint8_t { Reject, PreserveOpaque };

struct UnknownField {
  std::uint32_t field_number = 0;
  transport::pb::WireType wire_type = transport::pb::WireType::Varint;
  // Exact `tag + [len] + value` wire slice preserved without re-encoding.
  std::string raw_bytes;
  bool operator==(const UnknownField&) const = default;
};

struct GrpcBytes {
  std::string data;
  bool operator==(const GrpcBytes&) const = default;
};

struct GrpcEnumValue {
  std::int32_t number = 0;
  bool operator==(const GrpcEnumValue&) const = default;
};

struct GrpcMessage;

// Value-semantic deep-copying box for nested GrpcMessage values.
class MessageBox {
 public:
  MessageBox();
  explicit MessageBox(GrpcMessage msg);
  MessageBox(const MessageBox& other);
  MessageBox& operator=(const MessageBox& other);
  MessageBox(MessageBox&&) noexcept = default;
  MessageBox& operator=(MessageBox&&) noexcept = default;
  ~MessageBox();

  const GrpcMessage& get() const noexcept { return *ptr_; }
  GrpcMessage& get() noexcept { return *ptr_; }
  const GrpcMessage* operator->() const noexcept { return ptr_.get(); }
  GrpcMessage* operator->() noexcept { return ptr_.get(); }
  bool operator==(const MessageBox& other) const;

 private:
  std::unique_ptr<GrpcMessage> ptr_;
};

using GrpcScalar = std::variant<
    bool,
    std::int32_t,
    std::int64_t,
    std::uint32_t,
    std::uint64_t,
    float,
    double,
    std::string,
    GrpcBytes,
    GrpcEnumValue,
    MessageBox>;

struct MapEntry {
  GrpcScalar key;
  GrpcScalar value;
  bool operator==(const MapEntry&) const = default;
};

using FieldValue = std::variant<GrpcScalar, std::vector<GrpcScalar>, std::vector<MapEntry>>;

struct GrpcMessage {
  std::map<std::uint32_t, FieldValue> fields;
  std::vector<UnknownField> unknown_fields;

  bool operator==(const GrpcMessage&) const = default;
};

struct CodecLimits {
  std::size_t max_message_bytes = 4u * 1024u * 1024u;
  std::size_t max_recursion_depth = 64;
  std::size_t max_field_count = 65536;
  std::size_t max_unknown_bytes = 1u * 1024u * 1024u;
  UnknownFieldPolicy unknown_fields = UnknownFieldPolicy::PreserveOpaque;
};

enum class CodecErrorCode : std::uint8_t {
  InvalidSchemaIndex,
  InvalidField,
  TypeMismatch,
  MissingRequiredField,
  OneofConflict,
  DuplicateMapKey,
  InvalidEnumValue,
  InvalidUtf8,
  InvalidUnknownField,
  ProtocolCorrupt,
  Truncated,
  ResourceLimit,
  InvalidJson,
};

struct CodecError {
  CodecErrorCode code = CodecErrorCode::ProtocolCorrupt;
  std::string message;
};

std::optional<CodecError> encode_message(const ValidatedGrpcDescriptor& descriptor,
                                         std::size_t message_index,
                                         const GrpcMessage& message,
                                         std::string& out,
                                         const CodecLimits& limits = {});

std::variant<GrpcMessage, CodecError> decode_message(const ValidatedGrpcDescriptor& descriptor,
                                                     std::size_t message_index,
                                                     std::string_view wire,
                                                     const CodecLimits& limits = {});

struct JsonOptions {
  bool int64_as_string = true;
  bool emit_defaults = false;
  bool use_proto_names = false;
  bool enums_as_strings = true;
  std::size_t max_json_bytes = 8u * 1024u * 1024u;
};

std::variant<GrpcMessage, CodecError> message_from_json(const ValidatedGrpcDescriptor& descriptor,
                                                        std::size_t message_index,
                                                        json::Value object,
                                                        const CodecLimits& limits = {});

std::variant<std::string, CodecError> message_to_json(const ValidatedGrpcDescriptor& descriptor,
                                                      std::size_t message_index,
                                                      const GrpcMessage& message,
                                                      const JsonOptions& options = {},
                                                      std::size_t max_recursion_depth = 64);

}  // namespace sp::grpc
