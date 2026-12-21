#pragma once
// OpenAI Skills HTTP endpoints:
//   * POST   /v1/skills                              — create a skill (multipart zip or files[])
//   * GET    /v1/skills/{id}                         — retrieve a skill
//   * GET    /v1/skills                              — list skills
//   * POST   /v1/skills/{id}                         — update default_version
//   * DELETE /v1/skills/{id}                         — delete a skill (and all versions)
//   * GET    /v1/skills/{id}/content                 — download skill bundle content
//   * POST   /v1/skills/{id}/versions                — create a skill version
//   * GET    /v1/skills/{id}/versions/{version}      — retrieve a skill version
//   * GET    /v1/skills/{id}/versions                — list skill versions
//   * DELETE /v1/skills/{id}/versions/{version}      — delete a skill version
//   * GET    /v1/skills/{id}/versions/{version}/content — download version bundle content
// Dispatched via `runtime::Client::prepare(...)` / `complete(...)` / `start(...)`.
#include "codecs/endpoint.h"
#include "codecs/jobs.h"
#include "core/value.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::reason { struct Reason; }
namespace sp::skills {
struct Skill {
  std::string origin, id;
  std::string name{}, description{}, default_version{}, latest_version{};
  std::optional<std::uint64_t> created_at{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct SkillVersion {
  std::string origin, id, skill_id, version;
  std::string name{}, description{};
  std::optional<std::uint64_t> created_at{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Page {
  std::vector<Skill> skills;
  std::vector<SkillVersion> versions;
  std::string next;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Deleted {
  std::string id;
  std::string version{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
using SkillOutcome = std::variant<Skill, Failure>;
using VersionOutcome = std::variant<SkillVersion, Failure>;
using PageOutcome = std::variant<Page, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

struct UploadFile {
  std::string filename;
  std::string mime = "application/octet-stream";
  std::shared_ptr<const std::string> bytes{};
  endpoints::FileSlice file{};
};
struct Create { std::vector<UploadFile> files; };
struct Get { std::string id; };
struct List {
  std::optional<std::uint32_t> limit{};
  std::string after{};
  std::string order{};
};
struct Update { std::string id, default_version; };
struct Delete { std::string id; };
struct DownloadContent {
  std::string id;
  std::string path{};
  std::uint64_t max_bytes = std::uint64_t{1} << 32;
};
struct CreateVersion {
  std::string id;
  std::vector<UploadFile> files;
  std::optional<bool> set_default{};
};
struct GetVersion { std::string id, version; };
struct ListVersions {
  std::string id;
  std::optional<std::uint32_t> limit{};
  std::string after{};
  std::string order{};
};
struct DeleteVersion { std::string id, version; };
struct DownloadVersionContent {
  std::string id, version;
  std::string path{};
  std::uint64_t max_bytes = std::uint64_t{1} << 32;
};

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Get&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const List&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Update&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DownloadContent&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const CreateVersion&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const GetVersion&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const ListVersions&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DeleteVersion&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DownloadVersionContent&);

std::string_view operation(const Create&) noexcept;
std::string_view operation(const Get&) noexcept;
std::string_view operation(const List&) noexcept;
std::string_view operation(const Update&) noexcept;
std::string_view operation(const Delete&) noexcept;
std::string_view operation(const DownloadContent&) noexcept;
std::string_view operation(const CreateVersion&) noexcept;
std::string_view operation(const GetVersion&) noexcept;
std::string_view operation(const ListVersions&) noexcept;
std::string_view operation(const DeleteVersion&) noexcept;
std::string_view operation(const DownloadVersionContent&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Skill, Version, Skills, Versions, Deleted };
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
SkillOutcome typed_skill(const sp::Outcome&);
VersionOutcome typed_version(const sp::Outcome&);
PageOutcome typed_page(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::skills
