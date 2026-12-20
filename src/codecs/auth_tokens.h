#pragma once
// Ephemeral Live Interactions auth tokens (D8-rev2): POST /v1beta/interactions/{id}/auth_tokens and
// DELETE /v1beta/interactions/{id}/auth_tokens/{token}. The raw `auth_token` string is held exclusively in
// Completion::secret (surfaced as Token::auth_token) and is redacted via `token_sha256` in raw events.
#include "codecs/endpoint.h"
#include "core/value.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::auth_tokens {
struct Create {
  std::string interaction_id;
  // Optional RFC 3339 expiration timestamp (`2026-12-21T04:00:00Z`).
  std::optional<std::string> expire_time{};
};
struct Delete {
  std::string interaction_id;
  // Either `auth_tokens/<hex>` or `<hex>`; the `auth_tokens/` prefix is stripped when building the DELETE path.
  std::string token_id;
};
struct Token {
  std::string auth_token;
  std::optional<std::uint64_t> expires_at{};
  std::string token_sha256;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
struct Deleted {
  std::string interaction_id;
  std::string token_sha256;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
using Outcome = std::variant<Token, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
// The operation of the `live_interactions` fact a request performs (`create_auth_token`, `delete_auth_token`).
std::string_view operation(const Create&) noexcept;
std::string_view operation(const Delete&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Create, Delete };
  Codec(const descriptor::ValidatedDescriptor&, Accumulator&, Kind, std::string subject, SemanticLimits = {});
  bool buffered(std::string_view body, Close close) override;
 private:
  bool fail(ErrorKind, const reason::Reason&);
  bool emit(const Event&);
  const descriptor::ValidatedDescriptor& descriptor_;
  Accumulator& accumulator_;
  Kind kind_;
  std::string subject_;
  SemanticLimits limits_;
};

namespace detail {
bool valid_token_segment(std::string_view value) noexcept;
}  // namespace detail
Outcome typed(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::auth_tokens
