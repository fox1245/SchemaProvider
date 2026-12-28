#pragma once
// Token counting (D7): how many input tokens a chat request would use, without running it. Anthropic
// `/v1/messages/count_tokens` counts a Messages request, OpenAI `/v1/responses/input_tokens` a Responses request,
// Google `models/{model}:countTokens` a prompt or a Generate request. Each family encodes its own input, then the
// policy's `tokens` fact keeps the members the count takes (`keep`) and drops the rest (`max_tokens`, `stream`).
#include "codecs/endpoint.h"
#include "codecs/family_request.h"
#include "core/value.h"
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sp::reason { struct Reason; }
namespace sp::tokens {
struct Count { FamilyRequest request; };
// Send only top-level contents to Google. Use Count{gemini::Request} to include system instructions and tools.
struct GooglePrompt {
  std::string model;
  std::vector<Message> contents;
  gemini::HistoryMode history_mode = gemini::HistoryMode::NativeOnly;

  static GooglePrompt simple(std::string model, std::string text) {
    GooglePrompt prompt{std::move(model), {}};
    prompt.contents.push_back(Message::user_text(std::move(text)));
    return prompt;
  }
};
struct Result {
  std::uint64_t input = 0;
  // Google: tokens served from a cached content, and the count of each input modality.
  std::optional<std::uint64_t> cached{};
  std::vector<std::pair<std::string, std::uint64_t>> modalities{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events;
  // Google Cloud's totalBillableCharacters, when reported separately from the token count.
  std::optional<std::uint64_t> billable_characters{};
};
using Outcome = std::variant<Result, Failure>;

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Count&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, GooglePrompt);
// The operation of the tokens fact a request performs (`count`): the encoder sends the request to that operation's
// path, and the policy states its billing under it.
std::string_view operation(const Count&) noexcept;
std::string_view operation(const GooglePrompt&) noexcept;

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
}  // namespace sp::tokens
