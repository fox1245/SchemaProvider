#pragma once
// Video generation (D6): OpenRouter `/api/v1/videos` and OpenAI `/v1/videos` start a job; poll it and download its
// output through `jobs::Poll` and `jobs::Download`. OpenAI also supports `List`, `Delete`, and `Remix`.
#include "codecs/jobs.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sp::videos {
struct Request {
  std::string model, prompt;
  // Reference images, inline (sent as data URLs on OpenRouter, multipart `input_reference` on OpenAI) or by URL
  // (OpenRouter only).
  std::vector<Media> references{};
  // Seconds of video.
  std::optional<std::uint32_t> duration{};
  // Tokens the provider defines (`16:9`, `480p`, `1280x720`).
  std::optional<std::string> aspect_ratio{}, resolution{}, size{};
  std::optional<bool> audio{};
  std::shared_ptr<const json::Document> extensions{};
};
struct List {
  std::optional<std::uint32_t> limit{};
  std::optional<std::string> after{};
  std::optional<std::string> order{};
};
struct Delete {
  std::string id;
};
struct Remix {
  std::string id, prompt;
};
struct Page {
  std::vector<jobs::State> items;
  std::string first_id, last_id;
  bool has_more = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
struct Deleted {
  std::string id;
  bool deleted = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
};
using PageOutcome = std::variant<Page, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Request&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const List&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Remix&);
// The operation of the videos fact a request performs (`submit`, `list`, `delete`, `remix`).
std::string_view operation(const Request&) noexcept;
std::string_view operation(const List&) noexcept;
std::string_view operation(const Delete&) noexcept;
std::string_view operation(const Remix&) noexcept;
// What a request bills by (core/endpoint_facts.h): the videos fact and `submit`, with the quantities `item:second`,
// `duration`, and not stated when it is unset; `item:input_image`, the references, as many as there are; `input`, the
// input tokens up to the model's input limit or the host's measured count, and `input_image`, the image tokens among
// them, bounded the same way, when the request has references; and `output`, the output tokens up to the model's output
// limit; and the dimensions `aspect_ratio`, `audio` (`true` or `false`), `resolution` and `size` when they are set, with
// the request's extensions (endpoints::dimensions).
EndpointFacts endpoint_facts(const descriptor::ValidatedDescriptor&, const Request&);

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Page, Deleted };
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
PageOutcome typed_page(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::videos
