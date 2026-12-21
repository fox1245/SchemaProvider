#pragma once
// OpenAI Realtime Translations client secrets: POST /v1/realtime/translations/client_secrets.
// The raw `value` (`ek_...`) ephemeral secret is stored exclusively in Completion::secret
// (surfaced as ClientSecret::value) and is redacted via `token_sha256` in raw events.
#include "codecs/endpoint.h"
#include "core/value.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::realtime_translations {
struct CreateClientSecret {
  std::optional<std::uint32_t> expires_after_seconds{};
  std::optional<std::string> model{};
  std::optional<std::string> target_language{};
  std::optional<std::string> voice{};
  std::optional<double> output_speed{};
  std::optional<std::string> input_audio{};
  std::optional<std::string> output_audio{};
  std::optional<std::string> noise_reduction{};
  std::optional<std::string> transcription_model{};
  std::shared_ptr<const json::Document> extensions{};
};
struct ClientSecret {
  std::string value;
  std::optional<std::uint64_t> expires_at{};
  std::string token_sha256;
  std::string session_id;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
using Outcome = std::variant<ClientSecret, Failure>;

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const CreateClientSecret&);
std::string_view operation(const CreateClientSecret&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  Codec(const descriptor::ValidatedDescriptor&, Accumulator&, SemanticLimits = {});
  bool buffered(std::string_view body, Close close) override;
 private:
  bool fail(ErrorKind, const reason::Reason&);
  bool emit(const Event&);
  const descriptor::ValidatedDescriptor& descriptor_;
  Accumulator& accumulator_;
  SemanticLimits limits_;
};

Outcome typed(const sp::Outcome&);
}  // namespace sp::realtime_translations
