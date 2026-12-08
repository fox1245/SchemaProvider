#include "grpc/status.h"

#include "transport/protobuf_tlv.h"
#include "transport/ws_frame.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>

namespace sp::grpc {
namespace {

namespace pb = sp::transport::pb;

constexpr std::array<std::int8_t, 256> kB64Inv = [] {
  std::array<std::int8_t, 256> t{};
  for (auto& v : t) v = -1;
  for (int i = 0; i < 26; ++i) {
    t['A' + i] = static_cast<std::int8_t>(i);
    t['a' + i] = static_cast<std::int8_t>(26 + i);
  }
  for (int i = 0; i < 10; ++i) t['0' + i] = static_cast<std::int8_t>(52 + i);
  t['+'] = 62;
  t['/'] = 63;
  return t;
}();

constexpr char kB64Alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int hex_nibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool decode_string_entry(pb::RawField& f, std::string& out) {
  if (f.wire_type != pb::WireType::LengthDelimited) return false;
  if (!transport::ws_utf8_valid(f.raw_value)) return false;
  out.assign(f.raw_value.data(), f.raw_value.size());
  return true;
}

bool decode_kv_string(std::string_view wire, std::string& k, std::string& v) {
  k.clear();
  v.clear();
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (!decode_string_entry(f, k)) return false;
    } else if (f.field_number == 2) {
      if (!decode_string_entry(f, v)) return false;
    }
  }
  return true;
}

bool decode_error_info(std::string_view wire, ErrorInfo& out) {
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (!decode_string_entry(f, out.reason)) return false;
    } else if (f.field_number == 2) {
      if (!decode_string_entry(f, out.domain)) return false;
    } else if (f.field_number == 3) {
      if (f.wire_type != pb::WireType::LengthDelimited) return false;
      std::string k, v;
      if (!decode_kv_string(f.raw_value, k, v)) return false;
      out.metadata[std::move(k)] = std::move(v);
    }
  }
  return true;
}

bool decode_duration_ms(std::string_view wire, std::chrono::milliseconds& out) {
  std::int64_t seconds = 0;
  std::int32_t nanos = 0;
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (f.wire_type != pb::WireType::Varint) return false;
      seconds = static_cast<std::int64_t>(f.varint);
    } else if (f.field_number == 2) {
      if (f.wire_type != pb::WireType::Varint) return false;
      nanos = static_cast<std::int32_t>(f.varint);
    }
  }
  if (seconds < 0 || nanos < 0 || nanos >= 1000000000) return false;
  if (seconds > 86400LL * 365) return false;  // cap absurd delays
  out = std::chrono::milliseconds(seconds * 1000LL + nanos / 1000000LL);
  return true;
}

bool decode_retry_info(std::string_view wire, RetryInfo& out) {
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (f.wire_type != pb::WireType::LengthDelimited) return false;
      if (!decode_duration_ms(f.raw_value, out.retry_delay)) return false;
    }
  }
  return true;
}

bool decode_quota_failure(std::string_view wire, QuotaFailure& out) {
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (f.wire_type != pb::WireType::LengthDelimited) return false;
      QuotaViolation qv;
      pb::TlvReader vr(f.raw_value);
      pb::RawField vf;
      while (true) {
        const auto vst = vr.next(vf);
        if (vst == pb::TlvReader::NextStatus::Error) return false;
        if (vst == pb::TlvReader::NextStatus::Eof) break;
        if (vf.field_number == 1 && !decode_string_entry(vf, qv.subject)) return false;
        if (vf.field_number == 2 && !decode_string_entry(vf, qv.description)) return false;
      }
      out.violations.push_back(std::move(qv));
    }
  }
  return true;
}

bool decode_any(std::string_view wire, RpcStatus& status) {
  std::string type_url;
  std::string value;
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (!decode_string_entry(f, type_url)) return false;
    } else if (f.field_number == 2) {
      if (f.wire_type != pb::WireType::LengthDelimited) return false;
      value.assign(f.raw_value.data(), f.raw_value.size());
    }
  }
  if (type_url == "type.googleapis.com/google.rpc.ErrorInfo") {
    ErrorInfo info;
    if (!decode_error_info(value, info)) return false;
    status.error_infos.push_back(std::move(info));
  } else if (type_url == "type.googleapis.com/google.rpc.RetryInfo") {
    RetryInfo info;
    if (!decode_retry_info(value, info)) return false;
    status.retry_infos.push_back(std::move(info));
  } else if (type_url == "type.googleapis.com/google.rpc.QuotaFailure") {
    QuotaFailure info;
    if (!decode_quota_failure(value, info)) return false;
    status.quota_failures.push_back(std::move(info));
  } else {
    status.other_details.push_back(OpaqueAny{std::move(type_url), std::move(value)});
  }
  return true;
}

}  // namespace

std::string_view status_name(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::Ok: return "OK";
    case StatusCode::Cancelled: return "CANCELLED";
    case StatusCode::Unknown: return "UNKNOWN";
    case StatusCode::InvalidArgument: return "INVALID_ARGUMENT";
    case StatusCode::DeadlineExceeded: return "DEADLINE_EXCEEDED";
    case StatusCode::NotFound: return "NOT_FOUND";
    case StatusCode::AlreadyExists: return "ALREADY_EXISTS";
    case StatusCode::PermissionDenied: return "PERMISSION_DENIED";
    case StatusCode::ResourceExhausted: return "RESOURCE_EXHAUSTED";
    case StatusCode::FailedPrecondition: return "FAILED_PRECONDITION";
    case StatusCode::Aborted: return "ABORTED";
    case StatusCode::OutOfRange: return "OUT_OF_RANGE";
    case StatusCode::Unimplemented: return "UNIMPLEMENTED";
    case StatusCode::Internal: return "INTERNAL";
    case StatusCode::Unavailable: return "UNAVAILABLE";
    case StatusCode::DataLoss: return "DATA_LOSS";
    case StatusCode::Unauthenticated: return "UNAUTHENTICATED";
  }
  return "UNKNOWN";
}

std::optional<StatusCode> parse_status_code(std::string_view text) noexcept {
  if (text.empty() || text.size() > 2) return std::nullopt;
  if (text.size() == 2 && text.front() == '0') return std::nullopt;  // reject leading zero like "00"
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
  }
  unsigned val = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), val);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size() || val > 16u) return std::nullopt;
  return static_cast<StatusCode>(val);
}

bool percent_decode_grpc_message(std::string_view encoded, std::string& out) {
  std::string decoded;
  decoded.reserve(encoded.size());
  for (std::size_t i = 0; i < encoded.size(); ++i) {
    if (encoded[i] == '%') {
      if (i + 2 >= encoded.size()) return false;
      const int hi = hex_nibble(encoded[i + 1]);
      const int lo = hex_nibble(encoded[i + 2]);
      if (hi < 0 || lo < 0) return false;
      decoded.push_back(static_cast<char>((hi << 4) | lo));
      i += 2;
    } else {
      decoded.push_back(encoded[i]);
    }
  }
  if (!transport::ws_utf8_valid(decoded)) return false;
  out = std::move(decoded);
  return true;
}

std::string percent_encode_grpc_message(std::string_view text) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size());
  for (const unsigned char b : text) {
    if (b >= 0x20u && b <= 0x7eu && b != '%') {
      out.push_back(static_cast<char>(b));
    } else {
      out.push_back('%');
      out.push_back(kHex[(b >> 4) & 0x0fu]);
      out.push_back(kHex[b & 0x0fu]);
    }
  }
  return out;
}

std::string encode_grpc_base64(std::string_view bytes) {
  std::string out;
  out.reserve((bytes.size() * 4u + 2u) / 3u);
  const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
  for (std::size_t i = 0; i < bytes.size(); i += 3) {
    const std::size_t rem = bytes.size() - i;
    const std::uint32_t b0 = data[i];
    const std::uint32_t b1 = rem > 1 ? data[i + 1] : 0u;
    const std::uint32_t b2 = rem > 2 ? data[i + 2] : 0u;
    out.push_back(kB64Alpha[(b0 >> 2) & 0x3fu]);
    out.push_back(kB64Alpha[((b0 & 0x03u) << 4) | ((b1 >> 4) & 0x0fu)]);
    if (rem > 1) out.push_back(kB64Alpha[((b1 & 0x0fu) << 2) | ((b2 >> 6) & 0x03u)]);
    if (rem > 2) out.push_back(kB64Alpha[b2 & 0x3fu]);
  }
  return out;
}

bool decode_grpc_base64(std::string_view encoded, std::string& out, std::size_t max_decoded_bytes) {
  out.clear();
  if (encoded.empty()) return true;

  std::size_t pad = 0;
  if (encoded.back() == '=') {
    if (encoded.size() % 4 != 0) return false;
    ++pad;
    if (encoded.size() >= 2 && encoded[encoded.size() - 2] == '=') ++pad;
  }
  const std::size_t unpadded_len = encoded.size() - pad;
  const std::size_t rem = unpadded_len % 4;
  if (rem == 1) return false;
  if (pad > 0 && ((rem == 2 && pad != 2) || (rem == 3 && pad != 1) || (rem == 0))) return false;

  const std::size_t decoded_len = (unpadded_len / 4) * 3 + (rem == 2 ? 1 : (rem == 3 ? 2 : 0));
  if (decoded_len > max_decoded_bytes) return false;

  std::string decoded;
  decoded.reserve(decoded_len);
  std::size_t i = 0;
  while (i + 4 <= unpadded_len) {
    const int a = kB64Inv[static_cast<unsigned char>(encoded[i])];
    const int b = kB64Inv[static_cast<unsigned char>(encoded[i + 1])];
    const int c = kB64Inv[static_cast<unsigned char>(encoded[i + 2])];
    const int d = kB64Inv[static_cast<unsigned char>(encoded[i + 3])];
    if (a < 0 || b < 0 || c < 0 || d < 0) return false;
    const std::uint32_t v = (static_cast<std::uint32_t>(a) << 18) |
                            (static_cast<std::uint32_t>(b) << 12) |
                            (static_cast<std::uint32_t>(c) << 6) |
                            static_cast<std::uint32_t>(d);
    decoded.push_back(static_cast<char>((v >> 16) & 0xffu));
    decoded.push_back(static_cast<char>((v >> 8) & 0xffu));
    decoded.push_back(static_cast<char>(v & 0xffu));
    i += 4;
  }
  if (rem == 2) {
    const int a = kB64Inv[static_cast<unsigned char>(encoded[i])];
    const int b = kB64Inv[static_cast<unsigned char>(encoded[i + 1])];
    if (a < 0 || b < 0 || (b & 0x0f) != 0) return false;
    decoded.push_back(static_cast<char>((a << 2) | (b >> 4)));
  } else if (rem == 3) {
    const int a = kB64Inv[static_cast<unsigned char>(encoded[i])];
    const int b = kB64Inv[static_cast<unsigned char>(encoded[i + 1])];
    const int c = kB64Inv[static_cast<unsigned char>(encoded[i + 2])];
    if (a < 0 || b < 0 || c < 0 || (c & 0x03) != 0) return false;
    decoded.push_back(static_cast<char>((a << 2) | (b >> 4)));
    decoded.push_back(static_cast<char>(((b & 0x0f) << 4) | (c >> 2)));
  }
  out = std::move(decoded);
  return true;
}

bool decode_rpc_status(std::string_view wire, RpcStatus& out, std::size_t max_bytes) {
  out = RpcStatus{};
  if (wire.size() > max_bytes) return false;
  pb::TlvReader r(wire);
  pb::RawField f;
  while (true) {
    const auto st = r.next(f);
    if (st == pb::TlvReader::NextStatus::Error) return false;
    if (st == pb::TlvReader::NextStatus::Eof) break;
    if (f.field_number == 1) {
      if (f.wire_type != pb::WireType::Varint) return false;
      out.code = static_cast<std::int32_t>(f.varint);
    } else if (f.field_number == 2) {
      if (!decode_string_entry(f, out.message)) return false;
    } else if (f.field_number == 3) {
      if (f.wire_type != pb::WireType::LengthDelimited) return false;
      if (!decode_any(f.raw_value, out)) return false;
    }
  }
  return true;
}

std::string format_grpc_timeout(std::chrono::nanoseconds remaining) {
  if (remaining.count() <= 0) return "1n";
  const auto ns = remaining.count();
  constexpr long long kMax8 = 99999999LL;
  if (ns <= kMax8) return std::to_string(ns) + "n";
  const long long us = (ns + 999LL) / 1000LL;
  if (us <= kMax8) return std::to_string(us) + "u";
  const long long ms = (us + 999LL) / 1000LL;
  if (ms <= kMax8) return std::to_string(ms) + "m";
  const long long sec = (ms + 999LL) / 1000LL;
  if (sec <= kMax8) return std::to_string(sec) + "S";
  const long long mins = (sec + 59LL) / 60LL;
  if (mins <= kMax8) return std::to_string(mins) + "M";
  const long long hrs = std::min(kMax8, (mins + 59LL) / 60LL);
  return std::to_string(hrs) + "H";
}

StatusCode map_http_status_to_grpc(int http_status) noexcept {
  switch (http_status) {
    case 400: return StatusCode::Internal;
    case 401: return StatusCode::Unauthenticated;
    case 403: return StatusCode::PermissionDenied;
    case 404: return StatusCode::Unimplemented;
    case 429:
    case 502:
    case 503:
    case 504: return StatusCode::Unavailable;
    default: return StatusCode::Unknown;
  }
}

sp::Error classify_grpc_error(StatusCode code,
                              const std::string& grpc_message,
                              const std::optional<RpcStatus>& details,
                              transport::Stage stage,
                              bool output_observed,
                              std::optional<int> http_status) {
  sp::Error err;
  err.vendor_code = std::string(status_name(code));
  if (http_status) err.http_status = *http_status;
  err.safe_message = grpc_message.empty() ? std::string(status_name(code)) : grpc_message;
  if (err.safe_message.size() > 512) err.safe_message.resize(512);

  switch (code) {
    case StatusCode::Ok:
      err.kind = ErrorKind::ProtocolCorrupt;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::Cancelled:
      err.kind = ErrorKind::Cancelled;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::DeadlineExceeded:
      err.kind = ErrorKind::DeadlineExceeded;
      err.retry_class = RetryClass::Transient;
      break;
    case StatusCode::InvalidArgument:
    case StatusCode::FailedPrecondition:
    case StatusCode::OutOfRange:
      err.kind = ErrorKind::InvalidRequest;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::NotFound:
      err.kind = ErrorKind::NotFound;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::AlreadyExists:
      err.kind = ErrorKind::InvalidRequest;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::PermissionDenied:
      err.kind = ErrorKind::Permission;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::Unauthenticated:
      err.kind = ErrorKind::Authentication;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::Unimplemented:
      err.kind = ErrorKind::Unsupported;
      err.retry_class = RetryClass::Never;
      break;
    case StatusCode::ResourceExhausted:
      if (details && !details->quota_failures.empty()) {
        err.kind = ErrorKind::QuotaExhausted;
        err.retry_class = RetryClass::Never;
      } else {
        err.kind = ErrorKind::RateLimited;
        err.retry_class = RetryClass::AfterReset;
      }
      break;
    case StatusCode::Unavailable:
      err.kind = ErrorKind::Overloaded;
      err.retry_class = RetryClass::Transient;
      break;
    case StatusCode::Aborted:
      err.kind = ErrorKind::RemoteFailure;
      err.retry_class = RetryClass::Transient;
      break;
    case StatusCode::Internal:
    case StatusCode::DataLoss:
    case StatusCode::Unknown:
      err.kind = ErrorKind::RemoteFailure;
      err.retry_class = RetryClass::Never;
      break;
  }

  if (details && !details->retry_infos.empty()) {
    err.retry_after = details->retry_infos.front().retry_delay;
  }
  if (details && !details->error_infos.empty() && !details->error_infos.front().reason.empty()) {
    err.reason = details->error_infos.front().reason;
  }

  if (output_observed) {
    err.retry_safety = RetrySafety::OutputObserved;
  } else if (stage < transport::Stage::RequestStarted) {
    err.retry_safety = RetrySafety::NotSent;
  } else if (http_status && *http_status >= 400 && *http_status < 500 &&
             *http_status != 408 && *http_status != 425 && *http_status != 429) {
    err.retry_safety = RetrySafety::RejectedBeforeOutput;
  } else {
    err.retry_safety = RetrySafety::PossiblyAccepted;
  }
  return err;
}

}  // namespace sp::grpc
