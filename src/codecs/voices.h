#pragma once
// OpenAI Voices & Voice Consents HTTP endpoints:
//   * POST   /v1/audio/voices                — create a custom voice (multipart audio_sample or JSON prompt)
//   * GET    /v1/audio/voices/{id}           — retrieve a voice
//   * GET    /v1/audio/voices                — list voices
//   * DELETE /v1/audio/voices/{id}           — delete a voice
//   * POST   /v1/audio/voice_consents        — create a voice consent (multipart recording)
//   * GET    /v1/audio/voice_consents/{id}   — retrieve a voice consent
//   * GET    /v1/audio/voice_consents        — list voice consents
//   * POST   /v1/audio/voice_consents/{id}   — update a voice consent name
//   * DELETE /v1/audio/voice_consents/{id}   — delete a voice consent
// Dispatched via `runtime::Client::prepare(...)` / `complete(...)` / `start(...)`.
#include "codecs/endpoint.h"
#include "core/value.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::reason { struct Reason; }
namespace sp::voices {
enum class Mode : std::uint8_t { AudioSample, Prompt };
struct Source {
  std::shared_ptr<const std::string> bytes{};
  endpoints::FileSlice file{};
};
struct Voice {
  std::string origin, id;
  std::string name{}, type{}, model{};
  std::optional<std::uint64_t> created_at{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct VoiceConsent {
  std::string origin, id;
  std::string name{}, language{};
  std::optional<std::uint64_t> created_at{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Page {
  std::vector<Voice> voices;
  std::vector<VoiceConsent> consents;
  std::string first_id{}, last_id{}, next{};
  bool has_more = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Deleted {
  std::string id;
  bool deleted = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
using VoiceOutcome = std::variant<Voice, Failure>;
using ConsentOutcome = std::variant<VoiceConsent, Failure>;
using PageOutcome = std::variant<Page, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

struct Create {
  Mode mode = Mode::AudioSample;
  std::string name;
  // AudioSample mode (`multipart/form-data`).
  std::string consent_id{};
  Source audio_sample{};
  std::string filename{};
  std::string mime = "audio/mpeg";
  // Prompt mode (`application/json`).
  std::string prompt{};
  std::optional<std::string> model{};
  std::optional<std::string> script_hint{};
};
struct Get { std::string id; };
struct List {
  std::optional<std::uint32_t> limit{};
  std::string after{};
};
struct Delete { std::string id; };
struct CreateConsent {
  std::string name;
  std::string language;
  Source recording{};
  std::string filename{};
  std::string mime = "audio/mpeg";
};
struct GetConsent { std::string id; };
struct ListConsents {
  std::optional<std::uint32_t> limit{};
  std::string after{};
};
struct UpdateConsent { std::string id, name; };
struct DeleteConsent { std::string id; };

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Get&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const List&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const CreateConsent&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const GetConsent&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const ListConsents&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const UpdateConsent&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DeleteConsent&);

std::string_view operation(const Create&) noexcept;
std::string_view operation(const Get&) noexcept;
std::string_view operation(const List&) noexcept;
std::string_view operation(const Delete&) noexcept;
std::string_view operation(const CreateConsent&) noexcept;
std::string_view operation(const GetConsent&) noexcept;
std::string_view operation(const ListConsents&) noexcept;
std::string_view operation(const UpdateConsent&) noexcept;
std::string_view operation(const DeleteConsent&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Voice, Consent, Voices, Consents, Deleted };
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
VoiceOutcome typed_voice(const sp::Outcome&);
ConsentOutcome typed_consent(const sp::Outcome&);
PageOutcome typed_page(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::voices
