#pragma once
// OpenAI Containers HTTP endpoints:
//   * POST   /v1/containers                          — create a container
//   * GET    /v1/containers/{id}                     — retrieve a container
//   * GET    /v1/containers                          — list containers
//   * DELETE /v1/containers/{id}                     — delete a container
//   * POST   /v1/containers/{id}/files               — create/upload a container file (JSON file_id or multipart)
//   * GET    /v1/containers/{id}/files/{file_id}     — retrieve container file metadata
//   * GET    /v1/containers/{id}/files               — list container files
//   * DELETE /v1/containers/{id}/files/{file_id}     — delete a container file
//   * GET    /v1/containers/{id}/files/{file_id}/content — download container file content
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
namespace sp::containers {
enum class Status : std::uint8_t { Unknown, Running, Expired, Deleted };
struct ExpiresAfter {
  std::string anchor = "last_active_at";
  std::uint32_t minutes = 0;
};
struct DomainSecret { std::string domain, name, value; };
struct NetworkPolicy {
  bool disabled = false;
  std::vector<std::string> allowed_domains{};
  std::vector<DomainSecret> domain_secrets{};
};
struct SkillReference {
  std::string skill_id;
  std::optional<std::string> version{};
};
struct InlineSkill {
  std::string name, description, data;
  std::string media_type = "application/zip";
};
struct Source {
  std::shared_ptr<const std::string> bytes{};
  endpoints::FileSlice file{};
};
struct Container {
  std::string origin, id;
  std::string name{};
  Status status = Status::Unknown;
  std::string raw_status{};
  std::optional<std::uint64_t> created_at{}, last_active_at{};
  std::optional<ExpiresAfter> expires_after{};
  std::string memory_limit{};
  std::shared_ptr<const json::Document> network_policy{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct ContainerFile {
  std::string origin, id, container_id;
  std::string path{}, source{};
  std::optional<std::uint64_t> bytes{}, created_at{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Page {
  std::vector<Container> containers;
  std::vector<ContainerFile> files;
  std::string next;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Deleted {
  std::string id;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
using ContainerOutcome = std::variant<Container, Failure>;
using FileOutcome = std::variant<ContainerFile, Failure>;
using PageOutcome = std::variant<Page, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

struct Create {
  std::string name;
  std::vector<std::string> file_ids{};
  std::optional<ExpiresAfter> expires_after{};
  std::optional<std::string> memory_limit{};
  std::optional<NetworkPolicy> network_policy{};
  std::vector<SkillReference> skills{};
  std::vector<InlineSkill> inline_skills{};
};
struct Get { std::string id; };
struct List {
  std::optional<std::uint32_t> limit{};
  std::string after{};
  std::string order{};
  std::string name{};
};
struct Delete { std::string id; };
struct CreateFile {
  std::string container_id;
  std::string file_id{};
  Source source{};
  std::string filename{};
  std::string mime = "application/octet-stream";
};
struct GetFile { std::string container_id, file_id; };
struct ListFiles {
  std::string container_id;
  std::optional<std::uint32_t> limit{};
  std::string after{};
  std::string order{};
};
struct DeleteFile { std::string container_id, file_id; };
struct DownloadFileContent {
  std::string container_id, file_id;
  std::string path{};
  std::uint64_t max_bytes = std::uint64_t{1} << 32;
};

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Get&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const List&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const CreateFile&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const GetFile&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const ListFiles&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DeleteFile&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DownloadFileContent&);

std::string_view operation(const Create&) noexcept;
std::string_view operation(const Get&) noexcept;
std::string_view operation(const List&) noexcept;
std::string_view operation(const Delete&) noexcept;
std::string_view operation(const CreateFile&) noexcept;
std::string_view operation(const GetFile&) noexcept;
std::string_view operation(const ListFiles&) noexcept;
std::string_view operation(const DeleteFile&) noexcept;
std::string_view operation(const DownloadFileContent&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Container, File, Containers, Files, Deleted };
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
ContainerOutcome typed_container(const sp::Outcome&);
FileOutcome typed_file(const sp::Outcome&);
PageOutcome typed_page(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::containers
