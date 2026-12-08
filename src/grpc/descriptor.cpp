#include "grpc/descriptor.h"

#include "crypto/crypto.h"
#include "json/json.h"
#include "transport/protobuf_tlv.h"

#include <algorithm>
#include <fstream>
#include <limits>
#include <unordered_set>

namespace sp::grpc {
namespace {

using descriptor::ConfigError;
using json::Value;

[[noreturn]] void fail(std::string pointer, std::string expected, std::string message = {}) {
  if (message.empty()) message = "invalid gRPC schema bundle at " + (pointer.empty() ? "/" : pointer);
  throw ConfigError{std::move(pointer), std::move(expected), 1, std::move(message)};
}

void closed(Value obj, std::initializer_list<std::string_view> required, std::string_view pointer) {
  if (!obj.is_object()) fail(std::string(pointer), "JSON object");
  std::size_t seen = 0;
  for (const auto member : obj.members()) {
    bool found = false;
    for (const auto req : required) {
      if (member.key == req) {
        found = true;
        break;
      }
    }
    if (!found) fail(std::string(pointer), "closed object keys");
    ++seen;
  }
  if (seen != required.size()) {
    for (const auto req : required) {
      if (!obj.get(req).valid()) {
        fail(std::string(pointer) + "/" + std::string(req), "required member");
      }
    }
  }
}

std::string_view req_str(Value obj, std::string_view key, std::string_view pointer) {
  const Value v = obj.get(key);
  if (!v.is_string()) fail(std::string(pointer) + "/" + std::string(key), "string");
  return v.as_string();
}

bool req_bool(Value obj, std::string_view key, std::string_view pointer) {
  const Value v = obj.get(key);
  if (!v.is_bool()) fail(std::string(pointer) + "/" + std::string(key), "boolean");
  return v.as_bool();
}

std::int64_t req_int(Value obj, std::string_view key, std::string_view pointer) {
  const Value v = obj.get(key);
  if (v.is_uint()) {
    const std::uint64_t uv = v.as_uint();
    if (uv > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      fail(std::string(pointer) + "/" + std::string(key), "signed 64-bit integer");
    }
    return static_cast<std::int64_t>(uv);
  }
  if (!v.is_int()) fail(std::string(pointer) + "/" + std::string(key), "integer");
  return v.as_int();
}

std::uint64_t req_uint(Value obj, std::string_view key, std::string_view pointer) {
  const Value v = obj.get(key);
  if (!v.is_uint()) fail(std::string(pointer) + "/" + std::string(key), "unsigned integer");
  return v.as_uint();
}

std::string lower_hex(const std::array<std::uint8_t, 32>& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (const std::uint8_t b : digest) {
    out.push_back(kHex[(b >> 4) & 0x0fu]);
    out.push_back(kHex[b & 0x0fu]);
  }
  return out;
}

bool parse_sha256_hex(std::string_view hex, std::array<std::uint8_t, 32>& out) noexcept {
  if (hex.size() != 64) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < 32; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return true;
}

FieldType parse_field_type(std::string_view s, std::string_view pointer) {
  if (s == "double") return FieldType::Double;
  if (s == "float") return FieldType::Float;
  if (s == "int64") return FieldType::Int64;
  if (s == "uint64") return FieldType::Uint64;
  if (s == "int32") return FieldType::Int32;
  if (s == "fixed64") return FieldType::Fixed64;
  if (s == "fixed32") return FieldType::Fixed32;
  if (s == "bool") return FieldType::Bool;
  if (s == "string") return FieldType::String;
  if (s == "message") return FieldType::Message;
  if (s == "bytes") return FieldType::Bytes;
  if (s == "uint32") return FieldType::Uint32;
  if (s == "enum") return FieldType::Enum;
  if (s == "sfixed32") return FieldType::Sfixed32;
  if (s == "sfixed64") return FieldType::Sfixed64;
  if (s == "sint32") return FieldType::Sint32;
  if (s == "sint64") return FieldType::Sint64;
  fail(std::string(pointer), "supported non-group FieldType");
}

bool is_packable_type(FieldType t) noexcept {
  return t != FieldType::String && t != FieldType::Bytes && t != FieldType::Message;
}

bool is_valid_map_key_type(FieldType t) noexcept {
  switch (t) {
    case FieldType::Int32:
    case FieldType::Int64:
    case FieldType::Uint32:
    case FieldType::Uint64:
    case FieldType::Sint32:
    case FieldType::Sint64:
    case FieldType::Fixed32:
    case FieldType::Fixed64:
    case FieldType::Sfixed32:
    case FieldType::Sfixed64:
    case FieldType::Bool:
    case FieldType::String:
      return true;
    default:
      return false;
  }
}

bool is_valid_lower_header_name(std::string_view name) noexcept {
  if (name.empty() || name.size() > 128 || name.front() == ':') return false;
  for (const char ch : name) {
    const unsigned char c = static_cast<unsigned char>(ch);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '!' || c == '#' ||
                    c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' ||
                    c == '-' || c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
    if (!ok) return false;
  }
  static constexpr std::string_view kReserved[]{
      "connection", "content-length", "content-type", "grpc-accept-encoding",
      "grpc-encoding", "grpc-message", "grpc-status", "grpc-status-details-bin",
      "grpc-timeout", "host", "keep-alive", "proxy-connection", "te",
      "transfer-encoding", "upgrade",
  };
  for (const auto r : kReserved) {
    if (name == r) return false;
  }
  return true;
}

bool is_safe_method_path(std::string_view path, std::string_view svc, std::string_view method) noexcept {
  if (path.empty() || path.size() > 1024) return false;
  if (path != "/" + std::string(svc) + "/" + std::string(method)) return false;
  for (const char ch : path) {
    const unsigned char c = static_cast<unsigned char>(ch);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '/' || c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

}  // namespace

std::optional<std::int32_t> EnumDef::find_number(std::string_view value_name) const noexcept {
  for (const auto& v : values) {
    if (v.name == value_name) return v.number;
  }
  return std::nullopt;
}

std::optional<std::string_view> EnumDef::find_name(std::int32_t number) const noexcept {
  for (const auto& v : values) {
    if (v.number == number) return v.name;
  }
  return std::nullopt;
}

bool EnumDef::contains_number(std::int32_t number) const noexcept {
  for (const auto& v : values) {
    if (v.number == number) return true;
  }
  return false;
}

const FieldDef* MessageDef::find_field_by_number(std::uint32_t number) const noexcept {
  for (const auto& f : fields) {
    if (f.number == number) return &f;
  }
  return nullptr;
}

const FieldDef* MessageDef::find_field_by_name(std::string_view name) const noexcept {
  for (const auto& f : fields) {
    if (f.name == name) return &f;
  }
  return nullptr;
}

const FieldDef* MessageDef::find_field_by_json_or_proto_name(std::string_view name) const noexcept {
  for (const auto& f : fields) {
    if (f.json_name == name || f.name == name) return &f;
  }
  return nullptr;
}

RpcKind MethodDef::kind() const noexcept {
  if (!client_streaming && !server_streaming) return RpcKind::Unary;
  if (!client_streaming && server_streaming) return RpcKind::ServerStream;
  if (client_streaming && !server_streaming) return RpcKind::ClientStream;
  return RpcKind::BidiStream;
}

const EnumDef* ValidatedGrpcDescriptor::enum_def(std::size_t index) const noexcept {
  return index < enums_.size() ? &enums_[index] : nullptr;
}

const MessageDef* ValidatedGrpcDescriptor::message_def(std::size_t index) const noexcept {
  return index < messages_.size() ? &messages_[index] : nullptr;
}

std::optional<std::size_t> ValidatedGrpcDescriptor::find_message_index(std::string_view name) const noexcept {
  for (std::size_t i = 0; i < messages_.size(); ++i) {
    if (messages_[i].name == name) return i;
  }
  return std::nullopt;
}

const MethodDef* ValidatedGrpcDescriptor::find_method(std::string_view path) const noexcept {
  for (const auto& s : services_) {
    for (const auto& m : s.methods) {
      if (m.path == path) return &m;
    }
  }
  return nullptr;
}

bool ValidatedGrpcDescriptor::metadata_allowed(std::string_view lower_name) const noexcept {
  return std::binary_search(metadata_allowlist_.begin(), metadata_allowlist_.end(), lower_name);
}

BundleLoadResult load_schema_bundle(std::string_view bundle_json,
                                    std::string_view expected_sha256_hex,
                                    BundleLimits limits) {
  if (bundle_json.size() > limits.max_bundle_bytes) {
    return ConfigError{"", "gRPC schema bundle within byte limit", 0, "gRPC schema bundle exceeds max_bundle_bytes"};
  }

  const auto actual_digest = crypto::sha256(bundle_json);
  const std::string actual_hex = lower_hex(actual_digest);
  if (!expected_sha256_hex.empty()) {
    std::array<std::uint8_t, 32> expected_bytes{};
    if (!parse_sha256_hex(expected_sha256_hex, expected_bytes) ||
        !crypto::constant_time_equal(actual_digest.data(), expected_bytes.data(), actual_digest.size())) {
      return ConfigError{"/content_digest", "matching 64-character SHA-256 bundle digest", 0,
                         "gRPC schema bundle SHA-256 digest mismatch"};
    }
  }

  auto parsed = json::parse(bundle_json, json::Limits{limits.max_bundle_bytes, limits.max_json_depth});
  if (auto* err = std::get_if<json::ParseError>(&parsed)) {
    return ConfigError{err->pointer, "valid closed canonical JSON gRPC bundle", 0, err->message};
  }

  try {
    const Value root = std::get<json::Document>(parsed).root();
    closed(root, {"version", "enums", "messages", "services", "metadata_allowlist"}, "");
    if (!root.get("version").is_uint() || root.get("version").as_uint() != 1) {
      fail("/version", "integer version 1");
    }

    ValidatedGrpcDescriptor desc;
    desc.digest_ = actual_digest;
    desc.digest_hex_ = actual_hex;

    const Value enums_arr = root.get("enums");
    if (!enums_arr.is_array() || enums_arr.size() > limits.max_enums) {
      fail("/enums", "array of enums within limit");
    }
    desc.enums_.reserve(enums_arr.size());
    std::unordered_set<std::string> enum_names;
    for (std::size_t ei = 0; ei < enums_arr.size(); ++ei) {
      const std::string eptr = "/enums/" + std::to_string(ei);
      const Value ev = enums_arr.at(ei);
      closed(ev, {"name", "closed", "values"}, eptr);
      EnumDef def;
      def.name = std::string(req_str(ev, "name", eptr));
      if (def.name.empty() || !enum_names.insert(def.name).second) fail(eptr + "/name", "unique non-empty enum name");
      def.closed = req_bool(ev, "closed", eptr);
      const Value vals = ev.get("values");
      if (!vals.is_array() || vals.size() == 0) fail(eptr + "/values", "non-empty enum values array");
      std::unordered_set<std::string> val_names;
      for (std::size_t vi = 0; vi < vals.size(); ++vi) {
        const std::string vptr = eptr + "/values/" + std::to_string(vi);
        const Value vv = vals.at(vi);
        closed(vv, {"name", "number"}, vptr);
        const auto vname = req_str(vv, "name", vptr);
        const auto vnum = req_int(vv, "number", vptr);
        if (vname.empty() || !val_names.insert(std::string(vname)).second) {
          fail(vptr + "/name", "unique non-empty enum value name");
        }
        if (vnum < std::numeric_limits<std::int32_t>::min() || vnum > std::numeric_limits<std::int32_t>::max()) {
          fail(vptr + "/number", "32-bit signed integer");
        }
        def.values.push_back(EnumValueDef{std::string(vname), static_cast<std::int32_t>(vnum)});
      }
      desc.enums_.push_back(std::move(def));
    }

    const Value msgs_arr = root.get("messages");
    if (!msgs_arr.is_array() || msgs_arr.size() > limits.max_messages) {
      fail("/messages", "array of messages within limit");
    }
    desc.messages_.reserve(msgs_arr.size());
    std::unordered_set<std::string> msg_names;
    for (std::size_t mi = 0; mi < msgs_arr.size(); ++mi) {
      const std::string mptr = "/messages/" + std::to_string(mi);
      const Value mv = msgs_arr.at(mi);
      closed(mv, {"name", "syntax", "map_entry", "oneofs", "fields"}, mptr);
      MessageDef mdef;
      mdef.name = std::string(req_str(mv, "name", mptr));
      if (mdef.name.empty() || !msg_names.insert(mdef.name).second) {
        fail(mptr + "/name", "unique non-empty message name");
      }
      const auto syn = req_str(mv, "syntax", mptr);
      if (syn == "proto3") mdef.syntax = Syntax::Proto3;
      else if (syn == "proto2") mdef.syntax = Syntax::Proto2;
      else fail(mptr + "/syntax", "'proto3' or 'proto2'");
      mdef.map_entry = req_bool(mv, "map_entry", mptr);

      const Value oneofs = mv.get("oneofs");
      if (!oneofs.is_array()) fail(mptr + "/oneofs", "array of oneof names");
      std::unordered_set<std::string> oneof_names;
      for (std::size_t oi = 0; oi < oneofs.size(); ++oi) {
        const Value ov = oneofs.at(oi);
        if (!ov.is_string() || ov.as_string().empty() || !oneof_names.insert(std::string(ov.as_string())).second) {
          fail(mptr + "/oneofs/" + std::to_string(oi), "unique non-empty oneof name");
        }
        mdef.oneofs.emplace_back(ov.as_string());
      }

      const Value fields = mv.get("fields");
      if (!fields.is_array() || fields.size() > limits.max_fields_per_message) {
        fail(mptr + "/fields", "array of fields within limit");
      }
      std::unordered_set<std::uint32_t> fnumbers;
      std::unordered_set<std::string> fnames, fjnames;
      for (std::size_t fi = 0; fi < fields.size(); ++fi) {
        const std::string fptr = mptr + "/fields/" + std::to_string(fi);
        const Value fv = fields.at(fi);
        closed(fv, {"number", "name", "json_name", "type", "type_index", "cardinality", "presence", "packed", "oneof_index"}, fptr);

        FieldDef fdef;
        const auto raw_num = req_uint(fv, "number", fptr);
        if (raw_num > std::numeric_limits<std::uint32_t>::max() ||
            !transport::pb::is_valid_field_number(static_cast<std::uint32_t>(raw_num))) {
          fail(fptr + "/number", "valid protobuf field number (1..536870911, not 19000..19999)");
        }
        fdef.number = static_cast<std::uint32_t>(raw_num);
        if (!fnumbers.insert(fdef.number).second) fail(fptr + "/number", "unique field number");

        fdef.name = std::string(req_str(fv, "name", fptr));
        if (fdef.name.empty() || !fnames.insert(fdef.name).second) fail(fptr + "/name", "unique field name");
        fdef.json_name = std::string(req_str(fv, "json_name", fptr));
        if (fdef.json_name.empty() || !fjnames.insert(fdef.json_name).second) {
          fail(fptr + "/json_name", "unique json_name");
        }

        fdef.type = parse_field_type(req_str(fv, "type", fptr), fptr + "/type");
        const auto tidx = req_int(fv, "type_index", fptr);
        if (fdef.type == FieldType::Message) {
          if (tidx < 0 || static_cast<std::size_t>(tidx) >= msgs_arr.size()) {
            fail(fptr + "/type_index", "valid message type_index");
          }
        } else if (fdef.type == FieldType::Enum) {
          if (tidx < 0 || static_cast<std::size_t>(tidx) >= desc.enums_.size()) {
            fail(fptr + "/type_index", "valid enum type_index");
          }
        } else if (tidx != -1) {
          fail(fptr + "/type_index", "-1 for scalar field");
        }
        fdef.type_index = static_cast<std::int32_t>(tidx);

        const auto card = req_str(fv, "cardinality", fptr);
        if (card == "singular") fdef.cardinality = Cardinality::Singular;
        else if (card == "repeated") fdef.cardinality = Cardinality::Repeated;
        else if (card == "map") fdef.cardinality = Cardinality::Map;
        else fail(fptr + "/cardinality", "'singular', 'repeated', or 'map'");

        const auto pres = req_str(fv, "presence", fptr);
        if (pres == "implicit") fdef.presence = Presence::Implicit;
        else if (pres == "explicit") fdef.presence = Presence::Explicit;
        else if (pres == "required") fdef.presence = Presence::Required;
        else if (pres == "none") fdef.presence = Presence::None;
        else fail(fptr + "/presence", "'implicit', 'explicit', 'required', or 'none'");

        if (fdef.cardinality == Cardinality::Singular) {
          if (fdef.presence == Presence::None) fail(fptr + "/presence", "singular field presence");
          if (fdef.presence == Presence::Required && mdef.syntax != Syntax::Proto2) {
            fail(fptr + "/presence", "required field only allowed in proto2");
          }
          if (fdef.presence == Presence::Implicit &&
              (mdef.syntax != Syntax::Proto3 || fdef.type == FieldType::Message)) {
            fail(fptr + "/presence", "explicit presence required for proto2 or message fields");
          }
        } else {
          if (fdef.presence != Presence::None) fail(fptr + "/presence", "'none' for repeated/map field");
        }

        fdef.packed = req_bool(fv, "packed", fptr);
        if (fdef.packed && (fdef.cardinality != Cardinality::Repeated || !is_packable_type(fdef.type))) {
          fail(fptr + "/packed", "packed=true only on repeated packable scalar/enum fields");
        }

        const auto oidx = req_int(fv, "oneof_index", fptr);
        if (oidx != -1) {
          if (oidx < 0 || static_cast<std::size_t>(oidx) >= mdef.oneofs.size() ||
              fdef.cardinality != Cardinality::Singular || fdef.presence != Presence::Explicit) {
            fail(fptr + "/oneof_index", "valid oneof index on explicit singular field");
          }
        }
        fdef.oneof_index = static_cast<std::int32_t>(oidx);
        mdef.fields.push_back(std::move(fdef));
      }
      desc.messages_.push_back(std::move(mdef));
    }

    // Second pass: validate map / map_entry consistency across loaded messages.
    for (std::size_t mi = 0; mi < desc.messages_.size(); ++mi) {
      const auto& msg = desc.messages_[mi];
      if (msg.map_entry) {
        if (msg.fields.size() != 2) fail("/messages/" + std::to_string(mi), "map_entry with 2 fields");
        const FieldDef* kf = msg.find_field_by_number(1);
        const FieldDef* vf = msg.find_field_by_number(2);
        if (!kf || !vf || kf->cardinality != Cardinality::Singular || !is_valid_map_key_type(kf->type) ||
            vf->cardinality != Cardinality::Singular) {
          fail("/messages/" + std::to_string(mi), "valid map_entry key/value fields");
        }
      }
      for (const auto& f : msg.fields) {
        if (f.cardinality == Cardinality::Map) {
          if (f.type != FieldType::Message || f.type_index < 0 ||
              !desc.messages_[static_cast<std::size_t>(f.type_index)].map_entry) {
            fail("/messages/" + std::to_string(mi), "map field pointing to map_entry message");
          }
        }
      }
    }

    const Value svcs_arr = root.get("services");
    if (!svcs_arr.is_array() || svcs_arr.size() > limits.max_services) {
      fail("/services", "array of services within limit");
    }
    desc.services_.reserve(svcs_arr.size());
    std::unordered_set<std::string> svc_names, method_paths;
    for (std::size_t si = 0; si < svcs_arr.size(); ++si) {
      const std::string sptr = "/services/" + std::to_string(si);
      const Value sv = svcs_arr.at(si);
      closed(sv, {"name", "methods"}, sptr);
      ServiceDef sdef;
      sdef.name = std::string(req_str(sv, "name", sptr));
      if (sdef.name.empty() || !svc_names.insert(sdef.name).second) {
        fail(sptr + "/name", "unique non-empty service name");
      }
      const Value marr = sv.get("methods");
      if (!marr.is_array() || marr.size() > limits.max_methods_per_service) {
        fail(sptr + "/methods", "array of methods within limit");
      }
      std::unordered_set<std::string> mnames;
      for (std::size_t mi = 0; mi < marr.size(); ++mi) {
        const std::string mptr = sptr + "/methods/" + std::to_string(mi);
        const Value mv = marr.at(mi);
        closed(mv, {"name", "path", "input_index", "output_index", "client_streaming", "server_streaming"}, mptr);
        MethodDef mdef;
        mdef.name = std::string(req_str(mv, "name", mptr));
        if (mdef.name.empty() || !mnames.insert(mdef.name).second) {
          fail(mptr + "/name", "unique non-empty method name");
        }
        mdef.path = std::string(req_str(mv, "path", mptr));
        if (!is_safe_method_path(mdef.path, sdef.name, mdef.name) || !method_paths.insert(mdef.path).second) {
          fail(mptr + "/path", "unique '/<service>/<method>' path");
        }
        const auto in_idx = req_uint(mv, "input_index", mptr);
        const auto out_idx = req_uint(mv, "output_index", mptr);
        if (in_idx >= desc.messages_.size() || desc.messages_[in_idx].map_entry) {
          fail(mptr + "/input_index", "valid non-map-entry message index");
        }
        if (out_idx >= desc.messages_.size() || desc.messages_[out_idx].map_entry) {
          fail(mptr + "/output_index", "valid non-map-entry message index");
        }
        mdef.input_index = static_cast<std::size_t>(in_idx);
        mdef.output_index = static_cast<std::size_t>(out_idx);
        mdef.client_streaming = req_bool(mv, "client_streaming", mptr);
        mdef.server_streaming = req_bool(mv, "server_streaming", mptr);
        sdef.methods.push_back(std::move(mdef));
      }
      desc.services_.push_back(std::move(sdef));
    }

    const Value meta = root.get("metadata_allowlist");
    if (!meta.is_array() || meta.size() > limits.max_metadata_allowlist) {
      fail("/metadata_allowlist", "array of allowed metadata header names");
    }
    for (std::size_t i = 0; i < meta.size(); ++i) {
      const Value v = meta.at(i);
      if (!v.is_string() || !is_valid_lower_header_name(v.as_string())) {
        fail("/metadata_allowlist/" + std::to_string(i), "lowercase non-reserved HTTP/2 metadata header name");
      }
      desc.metadata_allowlist_.emplace_back(v.as_string());
    }
    std::sort(desc.metadata_allowlist_.begin(), desc.metadata_allowlist_.end());
    desc.metadata_allowlist_.erase(
        std::unique(desc.metadata_allowlist_.begin(), desc.metadata_allowlist_.end()),
        desc.metadata_allowlist_.end());

    return desc;
  } catch (ConfigError& err) {
    return std::move(err);
  }
}

BundleLoadResult load_schema_bundle_file(std::string_view bundle_path,
                                         std::string_view expected_sha256_hex,
                                         BundleLimits limits) {
  if (bundle_path.empty() || bundle_path.find('\0') != std::string_view::npos) {
    return ConfigError{"", "readable bounded gRPC schema bundle file", 0, "gRPC bundle file path is invalid"};
  }
  std::ifstream stream{std::string(bundle_path), std::ios::binary};
  if (!stream.is_open()) {
    return ConfigError{"", "readable bounded gRPC schema bundle file", 0, "gRPC bundle file could not be opened"};
  }
  std::string contents;
  char buffer[4096];
  while (stream.read(buffer, sizeof(buffer)) || stream.gcount() > 0) {
    const auto count = static_cast<std::size_t>(stream.gcount());
    if (count > limits.max_bundle_bytes || contents.size() > limits.max_bundle_bytes - count) {
      return ConfigError{"", "gRPC schema bundle file within byte limit", 0,
                         "gRPC bundle file exceeds max_bundle_bytes"};
    }
    contents.append(buffer, count);
  }
  if (stream.bad()) {
    return ConfigError{"", "readable bounded gRPC schema bundle file", 0, "gRPC bundle file read failed"};
  }
  return load_schema_bundle(contents, expected_sha256_hex, limits);
}

}  // namespace sp::grpc
