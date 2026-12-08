#pragma once
// gRPC status codes, percent-encoding, base64 metadata, google.rpc.Status readers,
// grpc-timeout formatting, and RetrySafety classification.
// Public header: stdlib and installed SchemaProvider headers only.

#include "core/value.h"
#include "transport/http_transport.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sp::grpc {

enum class StatusCode : std::uint8_t {
  Ok = 0,
  Cancelled = 1,
  Unknown = 2,
  InvalidArgument = 3,
  DeadlineExceeded = 4,
  NotFound = 5,
  AlreadyExists = 6,
  PermissionDenied = 7,
  ResourceExhausted = 8,
  FailedPrecondition = 9,
  Aborted = 10,
  OutOfRange = 11,
  Unimplemented = 12,
  Internal = 13,
  Unavailable = 14,
  DataLoss = 15,
  Unauthenticated = 16,
};

std::string_view status_name(StatusCode code) noexcept;
std::optional<StatusCode> parse_status_code(std::string_view text) noexcept;

// Percent-encoding for `grpc-message` (UTF-8 strict on decode).
bool percent_decode_grpc_message(std::string_view encoded, std::string& out);
std::string percent_encode_grpc_message(std::string_view text);

// RFC 4648 base64 for `-bin` metadata and `grpc-status-details-bin`.
// Encode emits unpadded standard base64; decode accepts both unpadded and canonically padded values.
std::string encode_grpc_base64(std::string_view bytes);
bool decode_grpc_base64(std::string_view encoded, std::string& out, std::size_t max_decoded_bytes);

struct ErrorInfo {
  std::string reason;
  std::string domain;
  std::map<std::string, std::string> metadata;
};

struct RetryInfo {
  std::chrono::milliseconds retry_delay{0};
};

struct QuotaViolation {
  std::string subject;
  std::string description;
};

struct QuotaFailure {
  std::vector<QuotaViolation> violations;
};

struct OpaqueAny {
  std::string type_url;
  std::string value;
};

struct RpcStatus {
  std::int32_t code = 0;
  std::string message;
  std::vector<ErrorInfo> error_infos;
  std::vector<RetryInfo> retry_infos;
  std::vector<QuotaFailure> quota_failures;
  std::vector<OpaqueAny> other_details;
};

// Fixed TLV reader for `google.rpc.Status` (`grpc-status-details-bin` raw protobuf bytes).
bool decode_rpc_status(std::string_view wire, RpcStatus& out, std::size_t max_bytes = 65536);

// Formats a positive timeout into gRPC `grpc-timeout` header syntax (`<1..8 digits><n|u|m|S|M|H>`).
std::string format_grpc_timeout(std::chrono::nanoseconds remaining);

// Standard gRPC-over-HTTP/2 non-200 status mapping when `grpc-status` is absent.
StatusCode map_http_status_to_grpc(int http_status) noexcept;

// Maps gRPC status + decoded details + transport stage to SchemaProvider's Error & RetrySafety lattice.
sp::Error classify_grpc_error(StatusCode code,
                              const std::string& grpc_message,
                              const std::optional<RpcStatus>& details,
                              transport::Stage stage,
                              bool output_observed,
                              std::optional<int> http_status = std::nullopt);

}  // namespace sp::grpc
