#pragma once
// Closed, SHA-256-pinned gRPC schema bundle loader (sp_grpc).
// Public header: includes only C++20 stdlib and installed SchemaProvider headers.

#include "descriptor/descriptor.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::grpc {

enum class Syntax : std::uint8_t { Proto3, Proto2 };

enum class FieldType : std::uint8_t {
  Double,
  Float,
  Int64,
  Uint64,
  Int32,
  Fixed64,
  Fixed32,
  Bool,
  String,
  Message,
  Bytes,
  Uint32,
  Enum,
  Sfixed32,
  Sfixed64,
  Sint32,
  Sint64,
};

enum class Cardinality : std::uint8_t { Singular, Repeated, Map };
enum class Presence : std::uint8_t { Implicit, Explicit, Required, None };

struct EnumValueDef {
  std::string name;
  std::int32_t number = 0;
};

struct EnumDef {
  std::string name;
  bool closed = false;
  std::vector<EnumValueDef> values;

  std::optional<std::int32_t> find_number(std::string_view value_name) const noexcept;
  std::optional<std::string_view> find_name(std::int32_t number) const noexcept;
  bool contains_number(std::int32_t number) const noexcept;
};

struct FieldDef {
  std::uint32_t number = 0;
  std::string name;
  std::string json_name;
  FieldType type = FieldType::Int32;
  std::int32_t type_index = -1;
  Cardinality cardinality = Cardinality::Singular;
  Presence presence = Presence::Implicit;
  bool packed = false;
  std::int32_t oneof_index = -1;
};

struct MessageDef {
  std::string name;
  Syntax syntax = Syntax::Proto3;
  bool map_entry = false;
  std::vector<std::string> oneofs;
  std::vector<FieldDef> fields;

  const FieldDef* find_field_by_number(std::uint32_t number) const noexcept;
  const FieldDef* find_field_by_name(std::string_view name) const noexcept;
  const FieldDef* find_field_by_json_or_proto_name(std::string_view name) const noexcept;
};

enum class RpcKind : std::uint8_t { Unary, ServerStream, ClientStream, BidiStream };

struct MethodDef {
  std::string name;
  std::string path;
  std::size_t input_index = 0;
  std::size_t output_index = 0;
  bool client_streaming = false;
  bool server_streaming = false;

  RpcKind kind() const noexcept;
};

struct ServiceDef {
  std::string name;
  std::vector<MethodDef> methods;
};

struct BundleLimits {
  std::size_t max_bundle_bytes = 4u * 1024u * 1024u;
  std::size_t max_json_depth = 16;
  std::size_t max_enums = 4096;
  std::size_t max_messages = 4096;
  std::size_t max_fields_per_message = 4096;
  std::size_t max_services = 1024;
  std::size_t max_methods_per_service = 1024;
  std::size_t max_metadata_allowlist = 256;
};

class ValidatedGrpcDescriptor {
 public:
  const std::string& content_digest_hex() const noexcept { return digest_hex_; }
  const std::array<std::uint8_t, 32>& content_digest() const noexcept { return digest_; }

  const std::vector<EnumDef>& enums() const noexcept { return enums_; }
  const std::vector<MessageDef>& messages() const noexcept { return messages_; }
  const std::vector<ServiceDef>& services() const noexcept { return services_; }
  const std::vector<std::string>& metadata_allowlist() const noexcept { return metadata_allowlist_; }

  const EnumDef* enum_def(std::size_t index) const noexcept;
  const MessageDef* message_def(std::size_t index) const noexcept;
  std::optional<std::size_t> find_message_index(std::string_view name) const noexcept;
  const MethodDef* find_method(std::string_view path) const noexcept;
  bool metadata_allowed(std::string_view lower_name) const noexcept;

 private:
  std::array<std::uint8_t, 32> digest_{};
  std::string digest_hex_;
  std::vector<EnumDef> enums_;
  std::vector<MessageDef> messages_;
  std::vector<ServiceDef> services_;
  std::vector<std::string> metadata_allowlist_;

  friend std::variant<ValidatedGrpcDescriptor, descriptor::ConfigError> load_schema_bundle(
      std::string_view bundle_json, std::string_view expected_sha256_hex, BundleLimits limits);
};

using BundleLoadResult = std::variant<ValidatedGrpcDescriptor, descriptor::ConfigError>;

BundleLoadResult load_schema_bundle(std::string_view bundle_json,
                                    std::string_view expected_sha256_hex = {},
                                    BundleLimits limits = {});

BundleLoadResult load_schema_bundle_file(std::string_view bundle_path,
                                         std::string_view expected_sha256_hex = {},
                                         BundleLimits limits = {});

}  // namespace sp::grpc
