#include "codecs/tokens.h"
#include "codecs/reason.h"
#include "descriptor/policy.h"
#include "json/json.h"
#include <charconv>

namespace sp::tokens {
namespace {
// A count Google gives as a number or as a string of digits.
std::optional<std::uint64_t> count_of(json::Value value) {
  if (value.is_uint()) return value.as_uint();
  if (!value.is_string() || value.as_string().empty() || value.as_string().size() > 20) return std::nullopt;
  const auto text = value.as_string();
  std::uint64_t out = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return std::nullopt;
  return out;
}
std::optional<std::uint64_t> google_count(json::Value root) {
  if (root.get("input_tokens").valid()) return std::nullopt;
  const auto field = root.get("totalTokens");
  const auto details = root.get("promptTokensDetails");
  // Google can omit a zero total. Only accept that form on an empty response or a zero breakdown.
  if (!field.valid() && root.size() != 0 && !(root.size() == 1 && details.valid())) return std::nullopt;
  const auto total = field.valid() ? count_of(field) : 0;
  if (!total) return std::nullopt;
  if (const auto cached = root.get("cachedContentTokenCount"); cached.valid()) {
    const auto count = count_of(cached);
    if (!count || *count > *total) return std::nullopt;
  }
  if (const auto characters = root.get("totalBillableCharacters"); characters.valid() && !count_of(characters))
    return std::nullopt;
  if (details.valid()) {
    if (!details.is_array()) return std::nullopt;
    for (const auto item : details.elements()) {
      const auto modality = item.get("modality");
      const auto count = count_of(item.get("tokenCount"));
      if (!modality.is_string() || modality.as_string().empty() || !count || *count > *total)
        return std::nullopt;
    }
  }
  return total;
}
}  // namespace

Codec::Codec(const descriptor::ValidatedDescriptor& descriptor, Accumulator& accumulator, SemanticLimits limits)
    : descriptor_(descriptor), accumulator_(accumulator), limits_(limits) {}
bool Codec::emit(const Event& event) { return accumulator_.accept(event); }
bool Codec::fail(ErrorKind kind, const reason::Reason& text) {
  Error error = reason::error(kind, text);
  emit(Fail{std::move(error)});
  return false;
}
bool Codec::buffered(std::string_view body, Close close) {
  if (!close.normal) return fail(close.error, reason::transport::response_close);
  auto parsed = json::parse(body, {limits_.max_content_bytes, limits_.max_json_depth});
  if (auto* error = std::get_if<json::ParseError>(&parsed))
    return fail(error->code == json::ParseCode::SizeExceeded || error->code == json::ParseCode::DepthExceeded
                    ? ErrorKind::ResourceLimit : ErrorKind::ProtocolCorrupt, reason::tokens::response_json_invalid);
  auto wire = std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
  const auto root = wire->root();
  if (!root.is_object()) return fail(ErrorKind::ProtocolCorrupt, reason::tokens::response_not_object);
  if (!emit(RawWire{"tokens.response", wire})) return false;
  const auto* fact = descriptor_.policy()->endpoint("tokens", descriptor_.base_url());
  const bool google = fact && (fact->shape == "google" || fact->shape == "vertex");
  const auto input = google ? google_count(root) : count_of(root.get("input_tokens"));
  if (!input) return fail(ErrorKind::ProtocolCorrupt, reason::tokens::count_invalid);
  Usage usage;
  usage.input_total = sp::Count{*input, Evidence::Reported};
  usage.stage = UsageStage::Final;
  if (!emit(Begin{}) || !emit(MessageBegin{{0}, std::nullopt, Role::Assistant, nullptr})) return false;
  return emit(UsageUpdate{std::move(usage)}) && emit(Stop{StopReason{StopKind::EndTurn, "completed"}}) && emit(MessageSeal{{0}}) &&
         emit(Commit{"tokens.response+normal_close"});
}

Outcome typed(const sp::Outcome& internal) {
  if (const auto* failure = std::get_if<Failure>(&internal)) return *failure;
  const auto& completion = std::get<Completion>(internal);
  Result result;
  if (completion.usage.input_total) result.input = completion.usage.input_total->value;
  for (const auto& raw : completion.raw_events) {
    if (raw.type != "tokens.response" || !raw.payload) continue;
    const auto root = raw.payload->root();
    if (root.get("input_tokens").valid()) continue;
    result.cached = count_of(root.get("cachedContentTokenCount"));
    result.billable_characters = count_of(root.get("totalBillableCharacters"));
    if (const auto details = root.get("promptTokensDetails"); details.is_array())
      for (auto item : details.elements())
        if (const auto count = count_of(item.get("tokenCount")); count && item.get("modality").is_string())
          result.modalities.emplace_back(item.get("modality").as_string(), *count);
  }
  result.attempt = completion.attempt;
  result.raw_events = completion.raw_events;
  return result;
}
}  // namespace sp::tokens
