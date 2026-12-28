// The typed queries a host asks instead of restating provider facts, and the worst-case cost of a prepared request.
#include "codecs/batches.h"
#include "codecs/chat.h"
#include "codecs/embeddings.h"
#include "codecs/tokens.h"
#include "codecs/gemini_request.h"
#include "codecs/messages.h"
#include "codecs/interactions_request.h"
#include "codecs/messages_request.h"
#include "codecs/reason.h"
#include "codecs/responses_request.h"
#include "codecs/generations.h"
#include "core/enum_names.h"
#include "core/failure.h"
#include "core/native.h"
#include "core/pricing.h"
#include "descriptor/catalogue.h"
#include "descriptor/policy.h"
#include "descriptor/presets.h"
#include "json/json.h"
#include "runtime/client.h"
#include "runtime/cost.h"
#include "runtime/request_facts.h"
#include "sp/config_defaults.h"
#include "support/policy_edit.h"
#include <algorithm>
#include <iostream>
#include <set>
#include <source_location>
#include <stdexcept>
#include <string>

namespace {
using namespace sp;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while (false)
// The constant of a source whose text is `text` has `code`.
bool listed(std::span<const reason::Reason> source, std::string_view text, std::string_view code) {
  return std::any_of(source.begin(), source.end(), [&](const reason::Reason& r) { return r.message == text && r.code == code; });
}

// Every enumerator from zero has a distinct name that reads back, and the one past the last has none. `count` is the
// number of enumerators; a new enumerator makes it differ and fails here until the table and this count follow.
template <class Enum> void names_round_trip(std::size_t count) {
  std::set<std::string_view> seen;
  for (std::size_t ordinal = 0; ordinal < count; ++ordinal) {
    const auto value = static_cast<Enum>(ordinal);
    const auto name = to_string(value);
    CHECK(!name.empty() && seen.insert(name).second);
    const auto back = from_string<Enum>(name);
    CHECK(back && *back == value);
  }
  CHECK(to_string(static_cast<Enum>(count)).empty());
  CHECK(!from_string<Enum>("") && !from_string<Enum>("NoSuchEnumerator") && !from_string<Enum>(" "));
}

void enum_names() {
  names_round_trip<Role>(5); names_round_trip<ToolCallKind>(3); names_round_trip<InvalidReason>(6);
  names_round_trip<Evidence>(2); names_round_trip<UsageStage>(3); names_round_trip<UsageQuality>(2);
  names_round_trip<CostSource>(3); names_round_trip<CostStatus>(7); names_round_trip<CostRounding>(3);
  names_round_trip<StopKind>(12); names_round_trip<ErrorKind>(19); names_round_trip<RetryClass>(4);
  names_round_trip<RetrySafety>(4); names_round_trip<ServedRelation>(6); names_round_trip<ImageDetail>(4);
  names_round_trip<MediaKind>(4); names_round_trip<MediaSource>(3);
  names_round_trip<descriptor::StopKind>(11); names_round_trip<descriptor::ModelRelation>(4);
  names_round_trip<descriptor::EndpointBilling>(5);
  // The last enumerator of each is the one a host used to bound an ordinal by.
  CHECK(from_string<ErrorKind>("Overloaded") == ErrorKind::Overloaded);
  CHECK(from_string<RetrySafety>("RejectedBeforeOutput") == RetrySafety::RejectedBeforeOutput);
  CHECK(from_string<CostSource>("OpenRouterUsd") == CostSource::OpenRouterUsd);
  CHECK(from_string<StopKind>("Compaction") == StopKind::Compaction);
  // The two StopKinds order their enumerators differently, so the same name is a different ordinal.
  CHECK(from_string<StopKind>("ToolUse") == StopKind::ToolUse && from_string<descriptor::StopKind>("ToolUse") == descriptor::StopKind::ToolUse);
  CHECK(static_cast<int>(StopKind::ToolUse) != static_cast<int>(descriptor::StopKind::ToolUse));
  // Names are case-sensitive.
  CHECK(!from_string<ErrorKind>("overloaded"));
}

// ---- policy queries -------------------------------------------------------------------------------------------

constexpr std::string_view families[]{"openai.chat", "anthropic.messages", "openai.responses", "google.generate", "google.interactions"};
constexpr descriptor::Control all_controls[]{
    descriptor::Control::MaxOutputTokens, descriptor::Control::Temperature, descriptor::Control::TopP,
    descriptor::Control::ThinkingBudget, descriptor::Control::IncludeThoughts, descriptor::Control::ReasoningEffort,
    descriptor::Control::ReasoningSummary, descriptor::Control::ThinkingLevel, descriptor::Control::ThinkingSummaries,
    descriptor::Control::ServiceTier, descriptor::Control::RequiredTool, descriptor::Control::Store,
    descriptor::Control::MaxToolCalls, descriptor::Control::ToolChoice};
static_assert(std::size(all_controls) == descriptor::control_count);

std::string policy_text() { return std::string(config_defaults::descriptor_policy_json); }
descriptor::PolicySnapshot load(const std::string& family_json) {
  auto loaded = descriptor::load_policy(family_json, config_defaults::codec_defaults_json);
  if (const auto* error = std::get_if<descriptor::ConfigError>(&loaded))
    throw std::runtime_error("policy refused at " + error->pointer + ": " + error->expected);
  return std::get<descriptor::PolicySnapshot>(std::move(loaded));
}
bool refused(const std::string& family_json, std::string_view pointer) {
  const auto loaded = descriptor::load_policy(family_json, config_defaults::codec_defaults_json);
  const auto* error = std::get_if<descriptor::ConfigError>(&loaded);
  return error && error->pointer == pointer;
}
std::string replaced(std::string text, std::string_view from, std::string_view to) {
  const auto at = text.find(from);
  if (at == std::string::npos) throw std::runtime_error("policy text lacks: " + std::string(from));
  text.replace(at, from.size(), to);
  return text;
}
descriptor::ValidatedDescriptor descriptor_of(std::string_view family, descriptor::PolicySnapshot policy = {}) {
  namespace presets = descriptor::presets;
  presets::PresetOptions options;
  options.policy = std::move(policy);
  auto loaded = family == "openai.chat" ? presets::try_openai_chat(options)
      : family == "anthropic.messages" ? presets::try_anthropic_messages(options)
      : family == "openai.responses" ? presets::try_openai_responses(options)
      : family == "google.generate" ? presets::try_google_generate(options)
      : presets::try_google_interactions(options);
  if (auto* error = std::get_if<descriptor::ConfigError>(&loaded)) throw std::runtime_error("descriptor refused: " + error->pointer);
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}

// Whether the family's policy-level checks (validate_choices) take the control alone, with an otherwise valid request.
bool policy_accepts(const descriptor::ValidatedDescriptor& d, descriptor::Control control) {
  using descriptor::Control;
  const auto& f = d.family_policy();
  descriptor::EffectiveChoices choices{};
  choices.max_output_tokens = 4096;
  auto listed = [](const std::vector<std::string>& values) { return values.empty() ? std::string_view("unlisted") : std::string_view(values.front()); };
  switch (control) {
    case Control::MaxOutputTokens: break;
    case Control::Temperature: choices.temperature = 0.5; break;
    case Control::TopP: choices.top_p = 0.5; break;
    case Control::ThinkingBudget: choices.thinking_budget = 2048; break;
    case Control::IncludeThoughts: choices.include_thoughts = true; break;
    case Control::ReasoningEffort: choices.reasoning_effort = listed(f.reasoning_efforts); break;
    case Control::ReasoningSummary: choices.reasoning_summary = listed(f.reasoning_summaries); break;
    case Control::ThinkingLevel: choices.thinking_level = listed(f.thinking_levels); break;
    case Control::ThinkingSummaries: choices.thinking_summaries = true; break;
    case Control::ServiceTier: choices.service_tier = listed(f.service_tiers); break;
    default: throw std::runtime_error("not a policy-level control");
  }
  return !descriptor::validate_choices(d, "probe-model", choices);
}
// Whether the family's typed request has the member the control names; nullopt where the control is a nested member
// (Chat's reasoning effort, Responses' reasoning summary) that a presence check cannot see.
template <class Request> std::optional<bool> carries(descriptor::Control control) {
  using descriptor::Control;
  switch (control) {
    case Control::MaxOutputTokens: return requires(Request r) { r.max_output_tokens; } || requires(Request r) { r.max_tokens; };
    case Control::Temperature: return requires(Request r) { r.temperature; };
    case Control::TopP: return requires(Request r) { r.top_p; };
    case Control::ThinkingBudget: return requires(Request r) { r.thinking_budget; };
    case Control::IncludeThoughts: return requires(Request r) { r.include_thoughts; };
    case Control::ThinkingLevel: return requires(Request r) { r.thinking_level; };
    case Control::ThinkingSummaries: return requires(Request r) { r.thinking_summaries; };
    case Control::ServiceTier: return requires(Request r) { r.service_tier; };
    case Control::RequiredTool: return requires(Request r) { r.required_tool; };
    case Control::Store: return requires(Request r) { r.store; };
    case Control::MaxToolCalls: return requires(Request r) { r.max_tool_calls; };
    case Control::ToolChoice: return requires(Request r) { r.tool_choice; };
    case Control::ReasoningEffort: case Control::ReasoningSummary: return std::nullopt;
  }
  return std::nullopt;
}
std::optional<bool> structure(std::string_view family, descriptor::Control control) {
  if (family == "openai.chat") return carries<chat::Request>(control);
  if (family == "anthropic.messages") return carries<messages::Request>(control);
  if (family == "openai.responses") return carries<responses::Request>(control);
  if (family == "google.generate") return carries<gemini::Request>(control);
  return carries<interactions::Request>(control);
}
template <class Request> constexpr bool has_routing = requires(Request r) { r.provider; };
bool routing_member(std::string_view family) {
  if (family == "openai.chat") return has_routing<chat::Request>;
  if (family == "anthropic.messages") return has_routing<messages::Request>;
  if (family == "openai.responses") return has_routing<responses::Request>;
  if (family == "google.generate") return has_routing<gemini::Request>;
  return has_routing<interactions::Request>;
}

// Whether the policy's controls agree, for every family, with what the family's checks refuse and with the members its
// typed request has.
bool controls_agree(const descriptor::PolicySnapshot& policy) {
  for (const auto family : families) {
    const auto d = descriptor_of(family, policy);
    for (const auto control : all_controls) {
      const auto declared = policy->control_admitted(family, control);
      if (!declared) return false;
      if (control != descriptor::Control::RequiredTool && control != descriptor::Control::Store &&
          control != descriptor::Control::MaxToolCalls && control != descriptor::Control::ToolChoice &&
          policy_accepts(d, control) != *declared) return false;
      if (const auto member = structure(family, control); member && *member != *declared) return false;
    }
  }
  return true;
}

// The shipped controls agree with the checks and the request members. A new control, or a changed rule, fails here until
// the data follows; and the comparison does fail for a control the data gets wrong.
void controls_match_the_encoders() {
  const auto policy = descriptor::builtin_policy();
  CHECK(controls_agree(policy));
  const auto text = policy_text();
  const std::string chat_controls = R"("controls":["max_output_tokens","temperature","top_p","reasoning_effort","service_tier","tool_choice"])";
  CHECK(!controls_agree(load(replaced(text, chat_controls, R"("controls":["max_output_tokens","temperature","reasoning_effort","service_tier","tool_choice"])"))));
  // A list that names a control beyond the embedded list of its family does not load (controls_may_only_be_left_out).
  CHECK(refused(replaced(text, chat_controls, R"("controls":["max_output_tokens","temperature","top_p","reasoning_effort","service_tier","tool_choice","store"])"), "/controls"));
  // The request checks read the list, so a nested member the list leaves out is refused and agrees; the comparison with
  // the request members is what fails for a member the typed request has or lacks.
  CHECK(controls_agree(load(replaced(text, chat_controls, R"("controls":["max_output_tokens","temperature","top_p","service_tier","tool_choice"])"))));
  for (const auto control : all_controls) {
    const auto name = descriptor::control_name(control);
    CHECK(!name.empty() && descriptor::control_from_name(name) == control);
  }
  CHECK(!descriptor::control_from_name("") && !descriptor::control_from_name("max_tokens") && !descriptor::control_from_name("TopP"));
  CHECK(descriptor::control_name(static_cast<descriptor::Control>(descriptor::control_count)).empty());
  // The questions the hosts' reject lists ask.
  CHECK(policy->control_admitted("openai.chat", descriptor::Control::TopP) == true);
  CHECK(policy->control_admitted("google.generate", descriptor::Control::TopP) == false);
  CHECK(policy->control_admitted("google.interactions", descriptor::Control::Temperature) == false);
  CHECK(policy->control_admitted("anthropic.messages", descriptor::Control::ServiceTier) == false);
  CHECK(policy->control_admitted("openai.responses", descriptor::Control::MaxToolCalls) == true);
  CHECK(policy->control_admitted("openai.chat", descriptor::Control::MaxToolCalls) == false);
  // Every family's typed request carries a tool choice; a family whose list leaves it out answers false, and the
  // comparison with the request members fails until the data follows.
  for (const auto family : families) CHECK(policy->control_admitted(family, descriptor::Control::ToolChoice) == true);
  const std::string responses_controls = R"("controls":["max_output_tokens","temperature","top_p","reasoning_effort","reasoning_summary","service_tier","required_tool","store","max_tool_calls","tool_choice"])";
  const auto without_choice = load(replaced(text, responses_controls, R"("controls":["max_output_tokens","temperature","top_p","reasoning_effort","reasoning_summary","service_tier","required_tool","store","max_tool_calls"])"));
  CHECK(without_choice->control_admitted("openai.responses", descriptor::Control::ToolChoice) == false);
  CHECK(without_choice->control_admitted("openai.chat", descriptor::Control::ToolChoice) == true);
  CHECK(!controls_agree(without_choice));
  CHECK(descriptor::control_name(descriptor::Control::ToolChoice) == "tool_choice" && !descriptor::control_takes_values(descriptor::Control::ToolChoice));
}

// Removes every member `"key":[...]` from the minified policy text, with the comma that follows it.
std::string without_member(std::string text, std::string_view key) {
  const auto needle = "\"" + std::string(key) + "\":[";
  for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle)) {
    const auto close = text.find("],", at);
    if (close == std::string::npos) throw std::runtime_error("member not followed by another: " + std::string(key));
    text.erase(at, close + 2 - at);
  }
  return text;
}

void controls_data() {
  // The built-in text is minified with sorted keys, so a member is matched by its own text.
  const auto text = policy_text();
  // A family the policy does not have is unknown, not refused.
  CHECK(!descriptor::builtin_policy()->control_admitted("zz.unknown", descriptor::Control::Temperature));
  const std::string chat_controls = R"("controls":["max_output_tokens","temperature","top_p","reasoning_effort","service_tier","tool_choice"])";
  CHECK(refused(replaced(text, chat_controls, R"("controls":["max_tokens"])"), "/controls"));
  CHECK(refused(replaced(text, chat_controls, R"("controls":["temperature","temperature"])"), "/controls"));
  // A control that takes listed values needs values: Messages lists no reasoning efforts.
  CHECK(refused(replaced(text, R"("controls":["max_output_tokens","temperature","top_p","thinking_budget","tool_choice"])", R"("controls":["reasoning_effort"])"), "/controls"));
  CHECK(refused(replaced(text, R"("standard_service_tiers":["default"])", R"("standard_service_tiers":["nope"])"), "/standard_service_tiers"));
  // A policy written before the members: it loads, declares nothing, and a tier passes through.
  const auto old = without_member(without_member(text, "controls"), "standard_service_tiers");
  CHECK(old.find("\"controls\"") == std::string::npos && old.find("standard_service_tiers") == std::string::npos);
  const auto before = load(old);
  for (const auto family : families)
    for (const auto control : all_controls) CHECK(!before->control_admitted(family, control));
  CHECK(before->billing_tier("openai.chat", "default") == "default");
}

// ---- request checks by family -----------------------------------------------------------------------------------

// The answer of the policy-level request checks (validate_choices) for one family and one set of effective controls,
// with the text of the refusal and the reason code it carries; empty text for a request they admit. Each case starts
// from a 4096-token output cap and changes it.
using Choices = descriptor::EffectiveChoices;
struct ChoiceCase {
  std::string_view family, what;
  void (*change)(Choices&);
  std::string_view refusal;
};
constexpr std::string_view cap_required = "positive output cap required";
constexpr std::string_view int32_cap = "output cap is not representable as int32";
constexpr std::string_view out_of_range = "sampling parameter outside admitted range";
constexpr std::string_view budget_vs_cap = "thinking budget incompatible with output cap";
constexpr std::string_view budget_and_level = "thinking budget and level are mutually exclusive";
constexpr std::string_view manual_thinking = "manual thinking sampling parameters are incompatible";
constexpr std::string_view sampling = "sampling control unsupported by typed request";
constexpr std::string_view top_p_text = "top_p unsupported by typed Generate request";
constexpr std::string_view semantic = "unsupported typed semantic control";
constexpr std::string_view reasoning_object = "reasoning object unsupported for family";
constexpr std::string_view reasoning_options = "complete effective reasoning options required";
constexpr std::string_view include_thoughts_text = "includeThoughts unsupported for family";
constexpr std::string_view thinking_summaries_text = "thinking summaries unsupported for family";
constexpr std::string_view budget_text = "thinking budget unsupported for family";

const ChoiceCase choice_cases[] = {
    // ---- Messages: the output cap is required, a budget is strictly below the cap, a manual budget excludes sampling.
    {"anthropic.messages", "cap alone", [](Choices&) {}, ""},
    {"anthropic.messages", "no cap", [](Choices& c) { c.max_output_tokens.reset(); }, cap_required},
    {"anthropic.messages", "zero cap", [](Choices& c) { c.max_output_tokens = 0; }, cap_required},
    {"anthropic.messages", "cap above int32", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }, ""},
    {"anthropic.messages", "temperature", [](Choices& c) { c.temperature = 0.5; }, ""},
    {"anthropic.messages", "temperature at the top of its range", [](Choices& c) { c.temperature = 1.0; }, ""},
    {"anthropic.messages", "temperature above its range", [](Choices& c) { c.temperature = 1.01; }, out_of_range},
    {"anthropic.messages", "top_p", [](Choices& c) { c.top_p = 0.5; }, ""},
    {"anthropic.messages", "top_p above its range", [](Choices& c) { c.top_p = 1.5; }, out_of_range},
    {"anthropic.messages", "budget one below the minimum", [](Choices& c) { c.thinking_budget = 1023; }, budget_vs_cap},
    {"anthropic.messages", "budget at the minimum", [](Choices& c) { c.thinking_budget = 1024; }, ""},
    {"anthropic.messages", "budget one below the cap", [](Choices& c) { c.thinking_budget = 4095; }, ""},
    {"anthropic.messages", "budget equal to the cap", [](Choices& c) { c.thinking_budget = 4096; }, budget_vs_cap},
    {"anthropic.messages", "budget one above the cap", [](Choices& c) { c.thinking_budget = 4097; }, budget_vs_cap},
    {"anthropic.messages", "budget with temperature", [](Choices& c) { c.thinking_budget = 2048; c.temperature = 0.5; }, manual_thinking},
    {"anthropic.messages", "budget with top_p below the minimum", [](Choices& c) { c.thinking_budget = 2048; c.top_p = 0.94; }, manual_thinking},
    {"anthropic.messages", "budget with top_p at the minimum", [](Choices& c) { c.thinking_budget = 2048; c.top_p = 0.95; }, ""},
    {"anthropic.messages", "budget with top_p of one", [](Choices& c) { c.thinking_budget = 2048; c.top_p = 1.0; }, ""},
    {"anthropic.messages", "budget above the cap with temperature", [](Choices& c) { c.thinking_budget = 4097; c.temperature = 0.5; }, budget_vs_cap},
    {"anthropic.messages", "budget below the minimum with temperature", [](Choices& c) { c.thinking_budget = 1023; c.temperature = 0.5; }, budget_vs_cap},
    {"anthropic.messages", "budget with temperature out of range", [](Choices& c) { c.thinking_budget = 2048; c.temperature = 1.5; }, out_of_range},
    {"anthropic.messages", "include_thoughts", [](Choices& c) { c.include_thoughts = true; }, include_thoughts_text},
    {"anthropic.messages", "thinking_summaries", [](Choices& c) { c.thinking_summaries = true; }, thinking_summaries_text},
    {"anthropic.messages", "reasoning_effort", [](Choices& c) { c.reasoning_effort = "low"; }, semantic},
    {"anthropic.messages", "reasoning_summary", [](Choices& c) { c.reasoning_summary = "auto"; }, semantic},
    {"anthropic.messages", "thinking_level", [](Choices& c) { c.thinking_level = "low"; }, semantic},
    {"anthropic.messages", "service_tier", [](Choices& c) { c.service_tier = "default"; }, semantic},
    {"anthropic.messages", "reasoning object", [](Choices& c) { c.reasoning_enabled = true; }, reasoning_object},
    // ---- Chat: no rule binds the members; reasoning effort and a service tier are carried, a thinking budget is not.
    {"openai.chat", "cap alone", [](Choices&) {}, ""},
    {"openai.chat", "no cap", [](Choices& c) { c.max_output_tokens.reset(); }, ""},
    {"openai.chat", "zero cap", [](Choices& c) { c.max_output_tokens = 0; }, cap_required},
    {"openai.chat", "cap above int32", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }, ""},
    {"openai.chat", "temperature at the top of its range", [](Choices& c) { c.temperature = 2.0; }, ""},
    {"openai.chat", "temperature above its range", [](Choices& c) { c.temperature = 2.01; }, out_of_range},
    {"openai.chat", "temperature below its range", [](Choices& c) { c.temperature = -0.1; }, out_of_range},
    {"openai.chat", "top_p", [](Choices& c) { c.top_p = 1.0; }, ""},
    {"openai.chat", "top_p above its range", [](Choices& c) { c.top_p = 1.01; }, out_of_range},
    {"openai.chat", "reasoning_effort", [](Choices& c) { c.reasoning_effort = "xhigh"; }, ""},
    {"openai.chat", "reasoning_effort outside the list", [](Choices& c) { c.reasoning_effort = "bogus"; }, semantic},
    {"openai.chat", "service_tier", [](Choices& c) { c.service_tier = "flex"; }, ""},
    {"openai.chat", "service_tier outside the list", [](Choices& c) { c.service_tier = "standard"; }, semantic},
    {"openai.chat", "reasoning_summary", [](Choices& c) { c.reasoning_summary = "auto"; }, semantic},
    {"openai.chat", "thinking_level", [](Choices& c) { c.thinking_level = "low"; }, semantic},
    {"openai.chat", "budget below the cap", [](Choices& c) { c.thinking_budget = 100; }, budget_text},
    {"openai.chat", "budget equal to the cap", [](Choices& c) { c.thinking_budget = 4096; }, budget_text},
    {"openai.chat", "budget one above the cap", [](Choices& c) { c.thinking_budget = 4097; }, budget_vs_cap},
    {"openai.chat", "budget with temperature", [](Choices& c) { c.thinking_budget = 100; c.temperature = 0.5; }, budget_text},
    {"openai.chat", "budget with a thinking level", [](Choices& c) { c.thinking_budget = 100; c.thinking_level = "low"; }, semantic},
    {"openai.chat", "include_thoughts", [](Choices& c) { c.include_thoughts = true; }, include_thoughts_text},
    {"openai.chat", "thinking_summaries", [](Choices& c) { c.thinking_summaries = true; }, thinking_summaries_text},
    {"openai.chat", "reasoning object", [](Choices& c) { c.reasoning_enabled = true; }, reasoning_object},
    {"openai.chat", "reasoning object with options", [](Choices& c) { c.reasoning_enabled = true; c.reasoning_effort = "low"; c.reasoning_summary = "auto"; }, semantic},
    // ---- Responses: the reasoning object needs an effort and a summary.
    {"openai.responses", "cap alone", [](Choices&) {}, ""},
    {"openai.responses", "no cap", [](Choices& c) { c.max_output_tokens.reset(); }, ""},
    {"openai.responses", "cap above int32", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }, ""},
    {"openai.responses", "temperature at the top of its range", [](Choices& c) { c.temperature = 2.0; }, ""},
    {"openai.responses", "top_p", [](Choices& c) { c.top_p = 0.5; }, ""},
    {"openai.responses", "top_p above its range", [](Choices& c) { c.top_p = 1.5; }, out_of_range},
    {"openai.responses", "reasoning_effort", [](Choices& c) { c.reasoning_effort = "high"; }, ""},
    {"openai.responses", "reasoning_summary", [](Choices& c) { c.reasoning_summary = "detailed"; }, ""},
    {"openai.responses", "reasoning_summary outside the list", [](Choices& c) { c.reasoning_summary = "bogus"; }, semantic},
    {"openai.responses", "service_tier", [](Choices& c) { c.service_tier = "priority"; }, ""},
    {"openai.responses", "thinking_level", [](Choices& c) { c.thinking_level = "low"; }, semantic},
    {"openai.responses", "reasoning object alone", [](Choices& c) { c.reasoning_enabled = true; }, reasoning_options},
    {"openai.responses", "reasoning object with an effort", [](Choices& c) { c.reasoning_enabled = true; c.reasoning_effort = "low"; }, reasoning_options},
    {"openai.responses", "reasoning object with a summary", [](Choices& c) { c.reasoning_enabled = true; c.reasoning_summary = "auto"; }, reasoning_options},
    {"openai.responses", "reasoning object with both", [](Choices& c) { c.reasoning_enabled = true; c.reasoning_effort = "low"; c.reasoning_summary = "auto"; }, ""},
    {"openai.responses", "budget below the cap", [](Choices& c) { c.thinking_budget = 100; }, budget_text},
    {"openai.responses", "budget one above the cap", [](Choices& c) { c.thinking_budget = 4097; }, budget_vs_cap},
    {"openai.responses", "include_thoughts", [](Choices& c) { c.include_thoughts = true; }, include_thoughts_text},
    {"openai.responses", "thinking_summaries", [](Choices& c) { c.thinking_summaries = true; }, thinking_summaries_text},
    // ---- Generate: a budget may equal the cap and excludes a level; top_p is not carried.
    {"google.generate", "cap alone", [](Choices&) {}, ""},
    {"google.generate", "no cap", [](Choices& c) { c.max_output_tokens.reset(); }, ""},
    {"google.generate", "cap above int32", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }, ""},
    {"google.generate", "temperature at the top of its range", [](Choices& c) { c.temperature = 2.0; }, ""},
    {"google.generate", "temperature above its range", [](Choices& c) { c.temperature = 2.1; }, out_of_range},
    {"google.generate", "top_p", [](Choices& c) { c.top_p = 0.5; }, top_p_text},
    {"google.generate", "top_p above its range", [](Choices& c) { c.top_p = 1.5; }, out_of_range},
    {"google.generate", "top_p with temperature", [](Choices& c) { c.temperature = 0.5; c.top_p = 0.5; }, top_p_text},
    {"google.generate", "budget below the cap", [](Choices& c) { c.thinking_budget = 100; }, ""},
    {"google.generate", "budget equal to the cap", [](Choices& c) { c.thinking_budget = 4096; }, ""},
    {"google.generate", "budget one above the cap", [](Choices& c) { c.thinking_budget = 4097; }, budget_vs_cap},
    {"google.generate", "budget with a level", [](Choices& c) { c.thinking_budget = 100; c.thinking_level = "low"; }, budget_and_level},
    {"google.generate", "level", [](Choices& c) { c.thinking_level = "high"; }, ""},
    {"google.generate", "top level", [](Choices& c) { c.thinking_level = "xhigh"; }, ""},
    {"google.generate", "level outside the list", [](Choices& c) { c.thinking_level = "extreme"; }, semantic},
    {"google.generate", "budget with temperature", [](Choices& c) { c.thinking_budget = 100; c.temperature = 0.5; }, ""},
    {"google.generate", "budget above the cap with a level", [](Choices& c) { c.thinking_budget = 4097; c.thinking_level = "low"; }, budget_vs_cap},
    {"google.generate", "budget with a level and top_p", [](Choices& c) { c.thinking_budget = 100; c.thinking_level = "low"; c.top_p = 0.5; }, budget_and_level},
    {"google.generate", "budget with top_p", [](Choices& c) { c.thinking_budget = 100; c.top_p = 0.5; }, top_p_text},
    {"google.generate", "level outside the list with top_p", [](Choices& c) { c.thinking_level = "extreme"; c.top_p = 0.5; }, top_p_text},
    {"google.generate", "include_thoughts", [](Choices& c) { c.include_thoughts = true; }, ""},
    {"google.generate", "thinking_summaries", [](Choices& c) { c.thinking_summaries = true; }, thinking_summaries_text},
    {"google.generate", "reasoning_effort", [](Choices& c) { c.reasoning_effort = "low"; }, semantic},
    {"google.generate", "reasoning_summary", [](Choices& c) { c.reasoning_summary = "auto"; }, semantic},
    {"google.generate", "service_tier", [](Choices& c) { c.service_tier = "default"; }, semantic},
    {"google.generate", "reasoning object", [](Choices& c) { c.reasoning_enabled = true; }, reasoning_object},
    // ---- Interactions: the output cap fits 32 bits; neither sampling control is carried; a budget is not carried.
    {"google.interactions", "cap alone", [](Choices&) {}, ""},
    {"google.interactions", "no cap", [](Choices& c) { c.max_output_tokens.reset(); }, ""},
    {"google.interactions", "zero cap", [](Choices& c) { c.max_output_tokens = 0; }, cap_required},
    {"google.interactions", "cap at the largest 32-bit value", [](Choices& c) { c.max_output_tokens = 2147483647ULL; }, ""},
    {"google.interactions", "cap one above the largest 32-bit value", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }, int32_cap},
    {"google.interactions", "cap above 32 bits with temperature out of range", [](Choices& c) { c.max_output_tokens = 2147483648ULL; c.temperature = 2.5; }, int32_cap},
    {"google.interactions", "temperature", [](Choices& c) { c.temperature = 0.5; }, sampling},
    {"google.interactions", "top_p", [](Choices& c) { c.top_p = 0.5; }, sampling},
    {"google.interactions", "temperature and top_p", [](Choices& c) { c.temperature = 0.5; c.top_p = 0.5; }, sampling},
    {"google.interactions", "temperature out of range", [](Choices& c) { c.temperature = 2.5; }, out_of_range},
    {"google.interactions", "top_p out of range", [](Choices& c) { c.top_p = 1.5; }, out_of_range},
    {"google.interactions", "temperature with a service tier outside the list", [](Choices& c) { c.temperature = 0.5; c.service_tier = "flex"; }, sampling},
    {"google.interactions", "level", [](Choices& c) { c.thinking_level = "high"; }, ""},
    {"google.interactions", "level outside the list", [](Choices& c) { c.thinking_level = "extreme"; }, semantic},
    {"google.interactions", "thinking_summaries", [](Choices& c) { c.thinking_summaries = true; }, ""},
    {"google.interactions", "service_tier", [](Choices& c) { c.service_tier = "standard"; }, ""},
    {"google.interactions", "service_tier outside the list", [](Choices& c) { c.service_tier = "flex"; }, semantic},
    {"google.interactions", "budget below the cap", [](Choices& c) { c.thinking_budget = 100; }, budget_text},
    {"google.interactions", "budget equal to the cap", [](Choices& c) { c.thinking_budget = 4096; }, budget_text},
    {"google.interactions", "budget one above the cap", [](Choices& c) { c.thinking_budget = 4097; }, budget_vs_cap},
    {"google.interactions", "budget with a level", [](Choices& c) { c.thinking_budget = 100; c.thinking_level = "low"; }, budget_text},
    {"google.interactions", "include_thoughts", [](Choices& c) { c.include_thoughts = true; }, include_thoughts_text},
    {"google.interactions", "reasoning_effort", [](Choices& c) { c.reasoning_effort = "low"; }, semantic},
    {"google.interactions", "reasoning object", [](Choices& c) { c.reasoning_enabled = true; }, reasoning_object},
};
// The reason code of each refusal text the cases above produce, as the shared request table gives it.
const std::pair<std::string_view, std::string_view> choice_codes[] = {
    {cap_required, "request.choice.positive_output_cap_required"},
    {int32_cap, "request.choice.output_cap_is_not_representable_as_int32"},
    {out_of_range, "request.choice.sampling_parameter_outside_admitted_range"},
    {budget_vs_cap, "request.choice.thinking_budget_incompatible_with_output_cap"},
    {budget_and_level, "request.choice.thinking_budget_and_level_are_mutually"},
    {manual_thinking, "request.choice.manual_thinking_sampling_parameters_are"},
    {sampling, "request.choice.sampling_control_unsupported_by_typed_request"},
    {top_p_text, "request.choice.top_p_unsupported_by_typed_generate_request"},
    {semantic, "request.choice.unsupported_typed_semantic_control"},
    {reasoning_object, "request.choice.reasoning_object_unsupported_for_family"},
    {reasoning_options, "request.choice.complete_effective_reasoning_options_required"},
    {include_thoughts_text, "request.choice.includethoughts_unsupported_for_family"},
    {thinking_summaries_text, "request.choice.thinking_summaries_unsupported_for_family"},
    {budget_text, "request.choice.thinking_budget_unsupported_for_family"},
};

// The cases whose answer differs from the expected one under `policy`, one line each; empty when all agree.
std::string choice_mismatches(const descriptor::PolicySnapshot& policy) {
  std::string out;
  for (const auto& entry : choice_cases) {
    const auto d = descriptor_of(entry.family, policy);
    Choices choices{};
    choices.max_output_tokens = 4096;
    entry.change(choices);
    const auto refusal = descriptor::validate_choices(d, "probe-model", choices);
    const std::string got = refusal ? *refusal : std::string();
    if (got != entry.refusal) out += std::string(entry.family) + " " + std::string(entry.what) + ": expected \"" + std::string(entry.refusal) + "\" got \"" + got + "\"\n";
  }
  return out;
}
// Every family's request checks answer as they always did, with the built-in policy and with a policy written before
// `controls` and the rule members: the same refusal text, the same reason code, in the same order of checks.
void request_checks_by_family() {
  const auto mismatches = choice_mismatches(descriptor::builtin_policy());
  if (!mismatches.empty()) throw std::runtime_error("built-in policy:\n" + mismatches);
  for (const auto& [text, code] : choice_codes) CHECK(listed(reason::shared_request::all, text, code));
  for (const auto& entry : choice_cases)
    if (!entry.refusal.empty()) {
      bool known = false;
      for (const auto& [text, code] : choice_codes) known = known || text == entry.refusal;
      CHECK(known);
    }
}

// The embedded policy text with `key` of the family set to `raw` (the family's own member is replaced, or added), or
// removed when `raw` is empty; an empty `family` edits every family.
std::string edited(std::string_view text, std::string_view family, std::string_view key, std::string_view raw) {
  auto parsed = json::parse(text);
  const auto root = std::get<json::Document>(parsed).root();
  auto with_key = [&](json::Value entry) {
    std::string out = "{";
    bool present = false;
    for (auto member : entry.members()) {
      if (member.key == key) {
        present = true;
        if (raw.empty()) continue;
      }
      if (out.size() > 1) out += ',';
      out += json::quote(member.key) + ':' + (member.key == key ? std::string(raw) : member.value.dump());
    }
    if (!present && !raw.empty()) out += std::string(out.size() > 1 ? "," : "") + json::quote(key) + ':' + std::string(raw);
    return out + '}';
  };
  std::string families = "[";
  for (auto entry : root.get("families").elements()) {
    if (families.size() > 1) families += ',';
    families += family.empty() || entry.get("family").as_string() == family ? with_key(entry) : entry.dump();
  }
  families += ']';
  std::string out = "{";
  for (auto member : root.members()) {
    if (out.size() > 1) out += ',';
    out += json::quote(member.key) + ':' + (member.key == "families" ? families : member.value.dump());
  }
  return out + '}';
}
constexpr std::string_view rule_members[]{"output_cap_maximum", "thinking_budget_below_cap", "thinking_budget_excludes_level",
                                          "thinking_budget_excludes_temperature"};
// A policy written before `controls` and the rule members.
std::string without_request_rules(std::string text) {
  text = edited(text, "", "controls", "");
  for (const auto key : rule_members) text = edited(text, "", key, "");
  return text;
}
std::string refusal_of(const descriptor::PolicySnapshot& policy, std::string_view family, void (*change)(Choices&)) {
  Choices choices{};
  choices.max_output_tokens = 4096;
  change(choices);
  const auto refusal = descriptor::validate_choices(descriptor_of(family, policy), "probe-model", choices);
  return refusal ? *refusal : std::string();
}

// What a policy's load says about a document: the pointer and the expected text of its refusal, empty when it loads.
std::string load_outcome(const std::string& family_json) {
  const auto loaded = descriptor::load_policy(family_json, config_defaults::codec_defaults_json);
  if (const auto* error = std::get_if<descriptor::ConfigError>(&loaded)) return error->pointer + " " + error->expected;
  return {};
}
// The embedded lists state what the encoders write, so a list may only leave controls out: a control beyond the
// embedded list of its family is refused at load.
void controls_may_only_be_left_out() {
  const auto text = policy_text();
  const std::string widened = "/controls controls of the family's embedded list; a list may only leave controls out";
  // The embedded policy loads, and so does every narrowing of a list.
  CHECK(load_outcome(text).empty());
  CHECK(load_outcome(edited(text, "openai.chat", "controls", R"(["max_output_tokens","temperature","tool_choice"])")).empty());
  CHECK(load_outcome(edited(text, "google.interactions", "controls", R"(["max_output_tokens","thinking_level","thinking_summaries","service_tier","required_tool","tool_choice"])")).empty());
  // A control the embedded list of the family does not name is refused, whatever the family.
  CHECK(load_outcome(edited(text, "google.interactions", "controls", R"(["max_output_tokens","temperature","thinking_level","thinking_summaries","service_tier","required_tool","store","tool_choice"])")) == widened);
  CHECK(load_outcome(edited(text, "google.generate", "controls", R"(["max_output_tokens","temperature","top_p","thinking_budget","include_thoughts","thinking_level","required_tool","tool_choice"])")) == widened);
  CHECK(load_outcome(edited(text, "openai.chat", "controls", R"(["max_output_tokens","temperature","top_p","reasoning_effort","service_tier","tool_choice","store"])")) == widened);
  // The same control in a family whose embedded list names it is not widening.
  CHECK(load_outcome(edited(text, "openai.responses", "controls", R"(["max_output_tokens","temperature","top_p","reasoning_effort","reasoning_summary","service_tier","required_tool","store","max_tool_calls","tool_choice"])")).empty());
}

// A policy whose data differs from the built-in one is answered by its data: a control a family does not list is
// refused, one it lists is admitted, and a rule that is stated is the rule in force. The replay identity does not move.
void request_checks_follow_the_data() {
  const auto text = policy_text();
  const auto builtin = descriptor::builtin_policy();
  // Controls: removed from Chat, Responses and Messages.
  const auto no_top_p = load(edited(text, "openai.chat", "controls", R"(["max_output_tokens","temperature","reasoning_effort","service_tier","tool_choice"])"));
  CHECK(refusal_of(no_top_p, "openai.chat", [](Choices& c) { c.top_p = 0.5; }) == top_p_text);
  CHECK(refusal_of(no_top_p, "openai.chat", [](Choices& c) { c.temperature = 0.5; }).empty());
  CHECK(refusal_of(builtin, "openai.chat", [](Choices& c) { c.top_p = 0.5; }).empty());
  const auto no_effort = load(edited(text, "openai.chat", "controls", R"(["max_output_tokens","temperature","top_p","service_tier","tool_choice"])"));
  CHECK(refusal_of(no_effort, "openai.chat", [](Choices& c) { c.reasoning_effort = "low"; }) == "reasoning effort unsupported for family");
  const auto no_tier = load(edited(text, "openai.responses", "controls", R"(["max_output_tokens","temperature","top_p","reasoning_effort","reasoning_summary","required_tool","store","max_tool_calls","tool_choice"])"));
  CHECK(refusal_of(no_tier, "openai.responses", [](Choices& c) { c.service_tier = "flex"; }) == "service tier unsupported for family");
  CHECK(refusal_of(no_tier, "openai.responses", [](Choices& c) { c.reasoning_summary = "auto"; }).empty());
  // The family's own defaults are checked against its list: Responses defaults a reasoning summary.
  CHECK(refused(edited(text, "openai.responses", "controls", R"(["max_output_tokens","temperature","top_p","reasoning_effort","service_tier","required_tool","store","max_tool_calls","tool_choice"])"), "/defaults"));
  CHECK(refusal_of(builtin, "openai.responses", [](Choices& c) { c.reasoning_enabled = true; c.reasoning_effort = "low"; c.reasoning_summary = "auto"; }).empty());
  CHECK(refusal_of(builtin, "google.interactions", [](Choices& c) { c.temperature = 0.5; }) == sampling);
  // The temperature rule is about the budget too, so a family that drops the budget drops the rule.
  const auto no_budget = load(edited(edited(text, "anthropic.messages", "controls", R"(["max_output_tokens","temperature","top_p","tool_choice"])"),
                                     "anthropic.messages", "thinking_budget_excludes_temperature", "false"));
  CHECK(refusal_of(no_budget, "anthropic.messages", [](Choices& c) { c.thinking_budget = 2048; }) == budget_text);
  CHECK(refusal_of(builtin, "anthropic.messages", [](Choices& c) { c.thinking_budget = 2048; }).empty());
  // A catalogue entry's defaults are checked against the family's list too.
  CHECK(refused(edited(text, "google.generate", "controls", R"(["max_output_tokens","temperature","thinking_budget","thinking_level","required_tool","tool_choice"])"),
                "/model_catalogue/models/gemini-2.5-flash-lite/defaults/google.generate"));
  // A family that carries neither sampling control refuses either; one that carries top_p only refuses temperature.
  const auto top_p_only = load(edited(text, "openai.chat", "controls", R"(["max_output_tokens","top_p","reasoning_effort","service_tier","tool_choice"])"));
  CHECK(refusal_of(top_p_only, "openai.chat", [](Choices& c) { c.temperature = 0.5; }) == sampling);
  CHECK(refusal_of(top_p_only, "openai.chat", [](Choices& c) { c.top_p = 0.5; }).empty());
  const auto neither = load(edited(text, "openai.chat", "controls", R"(["max_output_tokens","reasoning_effort","service_tier","tool_choice"])"));
  CHECK(refusal_of(neither, "openai.chat", [](Choices& c) { c.top_p = 0.5; }) == sampling);
  // Rules: each is the rule in force when stated, and turning one off changes the answer.
  const auto loose_budget = load(edited(text, "anthropic.messages", "thinking_budget_below_cap", "false"));
  CHECK(refusal_of(loose_budget, "anthropic.messages", [](Choices& c) { c.thinking_budget = 4096; }).empty());
  CHECK(refusal_of(loose_budget, "anthropic.messages", [](Choices& c) { c.thinking_budget = 4097; }) == budget_vs_cap);
  CHECK(refusal_of(builtin, "anthropic.messages", [](Choices& c) { c.thinking_budget = 4096; }) == budget_vs_cap);
  const auto strict_budget = load(edited(text, "google.generate", "thinking_budget_below_cap", "true"));
  CHECK(refusal_of(strict_budget, "google.generate", [](Choices& c) { c.thinking_budget = 4096; }) == budget_vs_cap);
  CHECK(refusal_of(strict_budget, "google.generate", [](Choices& c) { c.thinking_budget = 4095; }).empty());
  const auto free_sampling = load(edited(text, "anthropic.messages", "thinking_budget_excludes_temperature", "false"));
  CHECK(refusal_of(free_sampling, "anthropic.messages", [](Choices& c) { c.thinking_budget = 2048; c.temperature = 0.5; c.top_p = 0.5; }).empty());
  const auto level_and_budget = load(edited(text, "google.generate", "thinking_budget_excludes_level", "false"));
  CHECK(refusal_of(level_and_budget, "google.generate", [](Choices& c) { c.thinking_budget = 100; c.thinking_level = "low"; }).empty());
  // The temperature rule, stated for a family that lists both controls it is about.
  const auto generate_sampling = load(edited(text, "google.generate", "thinking_budget_excludes_temperature", "true"));
  CHECK(refusal_of(generate_sampling, "google.generate", [](Choices& c) { c.thinking_budget = 100; c.temperature = 0.5; }) == manual_thinking);
  CHECK(refusal_of(builtin, "google.generate", [](Choices& c) { c.thinking_budget = 100; c.temperature = 0.5; }).empty());
  // The output cap bound is a number: the largest cap a request may carry.
  const auto wide_cap = load(edited(text, "google.interactions", "output_cap_maximum", "4294967295"));
  CHECK(refusal_of(wide_cap, "google.interactions", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }).empty());
  CHECK(refusal_of(wide_cap, "google.interactions", [](Choices& c) { c.max_output_tokens = 4294967296ULL; }) == int32_cap);
  const auto narrow_cap = load(edited(text, "openai.chat", "output_cap_maximum", "4096"));
  CHECK(refusal_of(narrow_cap, "openai.chat", [](Choices& c) { c.max_output_tokens = 4096; }).empty());
  CHECK(refusal_of(narrow_cap, "openai.chat", [](Choices& c) { c.max_output_tokens = 4097; }) == int32_cap);
  // The data is admission data: the replay identity is the built-in one and the content digest is another.
  for (const auto& policy : {no_top_p, loose_budget, level_and_budget, wide_cap}) {
    CHECK(policy->identity_hex() == builtin->identity_hex());
    CHECK(policy->content_digest_hex() != builtin->content_digest_hex());
  }
  // The family's defaults are checked against its own controls when the policy loads.
  CHECK(refused(edited(text, "google.interactions", "controls", R"(["max_output_tokens","thinking_level","thinking_summaries","required_tool","store","tool_choice"])"), "/defaults"));
}

// A policy written before `controls` and the rule members answers every case as the built-in policy does: a family
// without them has the embedded policy's, and a member left out is the embedded one for that family.
void older_policies_keep_the_checks() {
  const auto text = policy_text();
  const auto builtin = descriptor::builtin_policy();
  const auto bare = load(without_request_rules(text));
  for (const auto family : families)
    for (const auto control : all_controls) CHECK(!bare->control_admitted(family, control));
  const auto bare_mismatches = choice_mismatches(bare);
  if (!bare_mismatches.empty()) throw std::runtime_error("policy without controls and rules:\n" + bare_mismatches);
  CHECK(bare->identity_hex() == builtin->identity_hex());
  // What it takes from the embedded policy is part of its content digest.
  CHECK(bare->content_digest_hex() != builtin->content_digest_hex());
  // Each member alone, left out of its family, is the embedded one.
  for (const auto key : rule_members) {
    const auto without = load(edited(text, "", key, ""));
    const auto mismatches = choice_mismatches(without);
    if (!mismatches.empty()) throw std::runtime_error("policy without " + std::string(key) + ":\n" + mismatches);
  }
  const auto without_controls = load(edited(text, "", "controls", ""));
  const auto control_mismatches = choice_mismatches(without_controls);
  if (!control_mismatches.empty()) throw std::runtime_error("policy without controls:\n" + control_mismatches);
  // A policy that states the built-in rules itself answers the same and borrows nothing: it has the built-in digest.
  CHECK(load(text)->content_digest_hex() == builtin->content_digest_hex());
  // A member that is stated beats the embedded one, in a policy that states others.
  const auto mixed = load(edited(without_request_rules(text), "anthropic.messages", "thinking_budget_below_cap", "false"));
  CHECK(refusal_of(mixed, "anthropic.messages", [](Choices& c) { c.thinking_budget = 4096; }).empty());
  CHECK(refusal_of(mixed, "anthropic.messages", [](Choices& c) { c.thinking_budget = 2048; c.temperature = 0.5; }) == manual_thinking);
  CHECK(refusal_of(mixed, "google.interactions", [](Choices& c) { c.max_output_tokens = 2147483648ULL; }) == int32_cap);
}

// The embedded policy states the controls of every family, and each rule member for the families it applies to;
// a policy that leaves them out has them from here.
void embedded_policy_states_the_request_rules() {
  auto parsed = json::parse(policy_text());
  const auto root = std::get<json::Document>(parsed).root();
  std::size_t seen = 0;
  for (auto entry : root.get("families").elements()) {
    const auto family = entry.get("family").as_string();
    CHECK(entry.get("controls").valid());
    const auto stated = [&](std::string_view key) { return entry.get(key).valid(); };
    CHECK(stated("output_cap_maximum") == (family == "google.interactions"));
    CHECK(stated("thinking_budget_below_cap") == (family == "anthropic.messages"));
    CHECK(stated("thinking_budget_excludes_level") == (family == "google.generate"));
    CHECK(stated("thinking_budget_excludes_temperature") == (family == "anthropic.messages"));
    if (family == "google.interactions") CHECK(entry.get("output_cap_maximum").as_uint() == 2147483647ULL);
    if (stated("thinking_budget_below_cap")) CHECK(entry.get("thinking_budget_below_cap").as_bool());
    if (stated("thinking_budget_excludes_level")) CHECK(entry.get("thinking_budget_excludes_level").as_bool());
    if (stated("thinking_budget_excludes_temperature")) CHECK(entry.get("thinking_budget_excludes_temperature").as_bool());
    ++seen;
  }
  CHECK(seen == std::size(families));
}

// A member that is malformed is refused with a pointer to it.
void request_rules_are_validated() {
  const auto text = policy_text();
  CHECK(refused(edited(text, "openai.chat", "output_cap_maximum", "0"), "/output_cap_maximum"));
  CHECK(refused(edited(text, "openai.chat", "output_cap_maximum", R"("big")"), "/output_cap_maximum"));
  CHECK(refused(edited(text, "openai.chat", "output_cap_maximum", "-1"), "/output_cap_maximum"));
  CHECK(refused(edited(text, "openai.chat", "output_cap_maximum", "1.5"), "/output_cap_maximum"));
  CHECK(refused(edited(text, "openai.chat", "output_cap_maximum", "9223372036854775808"), "/output_cap_maximum"));
  CHECK(!refused(edited(text, "openai.chat", "output_cap_maximum", "9223372036854775807"), "/output_cap_maximum"));
  CHECK(load(edited(text, "openai.chat", "output_cap_maximum", "9223372036854775807")) != nullptr);
  for (const auto key : {"thinking_budget_below_cap", "thinking_budget_excludes_level", "thinking_budget_excludes_temperature"}) {
    CHECK(refused(edited(text, "openai.chat", key, "1"), std::string("/") + key));
    CHECK(refused(edited(text, "openai.chat", key, R"("true")"), std::string("/") + key));
    CHECK(refused(edited(text, "openai.chat", key, "null"), std::string("/") + key));
  }
  // The temperature rule is about two controls the family must list.
  CHECK(refused(edited(text, "openai.chat", "thinking_budget_excludes_temperature", "true"), "/thinking_budget_excludes_temperature"));
  CHECK(refused(edited(text, "google.interactions", "thinking_budget_excludes_temperature", "true"), "/thinking_budget_excludes_temperature"));
  CHECK(load(edited(text, "google.generate", "thinking_budget_excludes_temperature", "true")) != nullptr);
  CHECK(load(edited(text, "openai.chat", "thinking_budget_excludes_temperature", "false")) != nullptr);
  const auto no_temperature = edited(text, "anthropic.messages", "controls", R"(["max_output_tokens","top_p","thinking_budget","tool_choice"])");
  CHECK(refused(edited(no_temperature, "anthropic.messages", "thinking_budget_excludes_temperature", "true"), "/thinking_budget_excludes_temperature"));
  // The same policy without the member takes the embedded one and loads.
  CHECK(load(edited(no_temperature, "anthropic.messages", "thinking_budget_excludes_temperature", "")) != nullptr);
  // A member the policy does not know is still refused.
  CHECK(refused(edited(text, "openai.chat", "thinking_budget_requires_level", "true"), "/families"));
}

void billing_tiers() {
  const auto policy = descriptor::builtin_policy();
  // The standard tier prices as no tier; any other tier is the catalogue's to price, or it has no price.
  CHECK(policy->billing_tier("openai.chat", "default").empty() && policy->billing_tier("openai.responses", "default").empty());
  CHECK(policy->billing_tier("google.interactions", "standard").empty());
  CHECK(policy->billing_tier("openai.chat", "flex") == "flex" && policy->billing_tier("openai.responses", "priority") == "priority");
  CHECK(policy->billing_tier("openai.chat", "auto") == "auto" && policy->billing_tier("openai.chat", "standard") == "standard");
  CHECK(policy->billing_tier("google.interactions", "default") == "default");
  CHECK(policy->billing_tier("anthropic.messages", "default") == "default" && policy->billing_tier("zz.unknown", "default") == "default");
  CHECK(policy->billing_tier("openai.chat", "").empty());
}

void routing_and_tools() {
  const auto policy = descriptor::builtin_policy();
  for (const auto family : families) {
    const auto* declared = policy->family(family);
    CHECK(declared);
    CHECK(descriptor::family_admits_routing(*declared) == routing_member(family));
  }
  CHECK(descriptor::tool_fee_unit("web_search") == "tool:web_search");
  const auto& messages = *policy->family("anthropic.messages");
  const auto memory = descriptor::tool_facts(messages, "memory_20250818");
  CHECK(memory.known && memory.client && !memory.admits_max_uses && memory.fee_unit == "tool:memory_20250818");
  const auto search = descriptor::tool_facts(messages, "web_search_20250305");
  CHECK(search.known && !search.client && search.admits_max_uses && search.fee_unit == "tool:web_search_20250305");
  const auto code = descriptor::tool_facts(messages, "code_execution_20250825");
  CHECK(code.known && !code.client && !code.admits_max_uses);
  // Every Messages client tool the policy lists reads as a client tool; the rest do not.
  for (const auto& tool : messages.server_tools) {
    const auto facts = descriptor::tool_facts(messages, tool.type);
    CHECK(facts.known && facts.client == tool.client && facts.admits_max_uses == tool.max_uses);
  }
  const auto& responses = *policy->family("openai.responses");
  const auto image = descriptor::tool_facts(responses, "image_generation");
  CHECK(image.known && !image.client && !image.admits_max_uses && image.fee_unit == "tool:image_generation");
  CHECK(descriptor::tool_facts(responses, "openrouter:web_search").known);
  // A type the policy does not list is unknown, not a client tool and not free; the unit is still named.
  const auto unknown = descriptor::tool_facts(messages, "zz_future_tool_20300101");
  CHECK(!unknown.known && !unknown.client && !unknown.admits_max_uses && unknown.fee_unit == "tool:zz_future_tool_20300101");
  CHECK(!descriptor::tool_facts(responses, "memory_20250818").known);
}

// A synthetic policy with a tool, a client tool and a model the shipped data does not know, through the queries
// unchanged. A host that asks the queries needs no change for them.
void synthetic_policy() {
  auto text = policy_text();
  const std::string memory = R"({"client":true,"max_uses":false,"name":"memory","type":"memory_20250818"},)";
  text = replaced(text, memory,
                  R"({"client":true,"max_uses":false,"name":"zz_local","type":"zz_local_tool_20300101"},)"
                  R"({"max_uses":true,"name":"zz_search","type":"zz_search_20300101"},)" + memory);
  const auto policy = load(text);
  const auto& messages = *policy->family("anthropic.messages");
  const auto local = descriptor::tool_facts(messages, "zz_local_tool_20300101");
  CHECK(local.known && local.client && !local.admits_max_uses && local.fee_unit == "tool:zz_local_tool_20300101");
  const auto remote = descriptor::tool_facts(messages, "zz_search_20300101");
  CHECK(remote.known && !remote.client && remote.admits_max_uses);
  // The shipped tools answer as before.
  CHECK(descriptor::tool_facts(messages, "memory_20250818").client);
  // A family the policy does not have answers "unknown" to every question, without throwing.
  for (const auto control : all_controls) CHECK(!policy->control_admitted("zz.family", control));
  CHECK(policy->billing_tier("zz.family", "turbo") == "turbo");
  CHECK(policy->family("zz.family") == nullptr);
  CHECK(!policy->model("zz.family", "https://zz.example", "zz-model-1").entry);
}

// ---- the refusal predicate ------------------------------------------------------------------------------------

Failure declined_failure() {
  Failure failure;
  failure.error.kind = ErrorKind::InvalidRequest;
  failure.error.retry_safety = RetrySafety::RejectedBeforeOutput;
  failure.error.http_status = 400;
  failure.error.attempt = AttemptEvidence{true, 271, true, 0, 1, false};
  failure.partial.raw_events.push_back(RawWire{std::string(http_error_event), nullptr});
  return failure;
}

void refusal_predicate() {
  CHECK(request_declined(declined_failure()));
  // No raw event at all is still a refusal; the diagnostic body is optional.
  auto bare = declined_failure(); bare.partial.raw_events.clear();
  CHECK(request_declined(bare));
  // Each piece of evidence the rule rests on, taken away or contradicted, ends it.
  auto changed = [](auto&& edit) { auto failure = declined_failure(); edit(failure); return request_declined(failure); };
  CHECK(!changed([](Failure& f) { f.error.retry_safety = RetrySafety::PossiblyAccepted; }));
  CHECK(!changed([](Failure& f) { f.error.retry_safety = RetrySafety::NotSent; }));
  CHECK(!changed([](Failure& f) { f.error.retry_safety = RetrySafety::OutputObserved; }));
  CHECK(!changed([](Failure& f) { f.error.attempt.request_may_have_left = false; }));
  CHECK(!changed([](Failure& f) { f.error.attempt.response_head_seen = false; }));
  CHECK(!changed([](Failure& f) { f.error.attempt.transport_internal_resends = 1; }));
  CHECK(!changed([](Failure& f) { f.error.attempt.prior_usage_unknown = true; }));
  CHECK(!changed([](Failure& f) { f.partial.messages.push_back(Message::assistant_text("partial")); }));
  CHECK(!changed([](Failure& f) { f.partial.stop = StopReason{}; }));
  CHECK(!changed([](Failure& f) { f.partial.raw_events.push_back(RawWire{"response.created", nullptr}); }));
  CHECK(!changed([](Failure& f) { f.partial.usage.stage = UsageStage::Partial; }));
  CHECK(!changed([](Failure& f) { f.partial.usage.input_total = Count{1, Evidence::Reported}; }));
  CHECK(!changed([](Failure& f) { f.partial.usage.extra["iterations.0.input_tokens"] = Count{1, Evidence::Reported}; }));
  CHECK(!changed([](Failure& f) { f.partial.usage.conflicts.push_back({"total", "x"}); }));
  CHECK(!changed([](Failure& f) { f.partial.usage.provider_cost.source = CostSource::OpenRouterUsd; }));
  CHECK(!changed([](Failure& f) { f.partial.usage.provider_cost.status[2] = CostStatus::Malformed; }));
  CHECK(!changed([](Failure& f) { f.partial.usage.provider_cost.is_byok = false; }));
  // Usage that reported zero is not usage that reported nothing.
  Usage zero; zero.input_total = Count{0, Evidence::Reported};
  CHECK(usage_reported_nothing(Usage{}) && !usage_reported_nothing(zero));
  CHECK(http_error_event == "http.error");
}

// ---- the facts of a prepared request --------------------------------------------------------------------------

using namespace std::chrono_literals;
runtime::RunOptions run_with(std::uint32_t attempts) {
  runtime::RunOptions run;
  run.streaming = false;
  run.retry = runtime::RetryPolicy{attempts > 1, false, attempts, 0ms, 0ms};
  return run;
}
runtime::Client client_of(descriptor::ValidatedDescriptor d) { return runtime::Client(std::move(d), "sk-not-a-real-key"); }
runtime::PreparedRequest prepared_ok(runtime::Client& client, runtime::Request request, std::uint32_t attempts = 1) {
  auto prepared = client.prepare(std::move(request), run_with(attempts));
  if (!prepared.valid() || prepared.error()) throw std::runtime_error("request did not prepare: " + (prepared.error() ? prepared.error()->safe_message + " / " + prepared.error()->reason : std::string("invalid")));
  return prepared;
}
descriptor::ValidatedDescriptor openrouter_chat(descriptor::PolicySnapshot policy = {}) {
  descriptor::presets::PresetOptions options;
  options.policy = std::move(policy);
  auto loaded = descriptor::presets::try_openrouter_chat(options);
  if (auto* error = std::get_if<descriptor::ConfigError>(&loaded)) throw std::runtime_error("descriptor refused: " + error->pointer);
  return std::get<descriptor::ValidatedDescriptor>(std::move(loaded));
}
chat::Request chat_request(std::string model, std::optional<std::uint64_t> cap) {
  chat::Request request;
  request.model = std::move(model);
  request.messages.push_back({Role::User, "hello"});
  request.max_output_tokens = cap;
  return request;
}
messages::ToolDefinition messages_tool(std::string type, std::string name, std::optional<std::uint64_t> max_uses = std::nullopt) {
  messages::ToolDefinition tool;
  tool.type = std::move(type);
  tool.name = std::move(name);
  tool.max_uses = max_uses;
  return tool;
}

void facts_of_prepared_requests() {
  using runtime::PreparedRequest;
  // Messages: the caller's tools are left out; a service tool carries its own cap; code execution admits none.
  auto messages = client_of(descriptor_of("anthropic.messages"));
  {
    auto request = messages::Request::simple("zz-model-1", "hi", 1000);
    request.tools.push_back(messages_tool("memory_20250818", "memory"));
    request.tools.push_back(messages_tool("web_search_20250305", "web_search", 2));
    auto prepared = prepared_ok(messages, request);
    const auto& facts = prepared.facts();
    CHECK(facts.tools.size() == 1 && facts.tools[0].types == std::vector<std::string>{"web_search_20250305"});
    CHECK(facts.tools[0].uses == 2u && facts.tools[0].member == "max_uses" && facts.tools[0].cap_admitted);
    CHECK(!facts.plugins && !facts.routing && facts.fallback_models.empty() && facts.service_tier.empty());
  }
  {
    auto request = messages::Request::simple("zz-model-1", "hi", 1000);
    request.tools.push_back(messages_tool("code_execution_20250825", "code_execution"));
    auto prepared = prepared_ok(messages, request);
    const auto& facts = prepared.facts();
    CHECK(facts.tools.size() == 1 && !facts.tools[0].uses && !facts.tools[0].cap_admitted && facts.tools[0].member == "max_uses");
  }
  // Responses: one cap, `max_tool_calls`, for all the hosted tools; the tier is the request's or the policy's default.
  auto responses = client_of(descriptor_of("openai.responses"));
  {
    auto request = responses::Request::simple("zz-model-1", "hi", 1000);
    request.hosted_tools.push_back(responses::WebSearchTool{});
    request.hosted_tools.push_back(responses::ImageGenerationTool{});
    request.max_tool_calls = 3;
    request.service_tier = "flex";
    auto prepared = prepared_ok(responses, request);
    const auto& facts = prepared.facts();
    CHECK(facts.tools.size() == 1 && facts.tools[0].types == (std::vector<std::string>{"web_search", "image_generation"}));
    CHECK(facts.tools[0].uses == 3u && facts.tools[0].member == "max_tool_calls" && facts.tools[0].cap_admitted);
    CHECK(facts.service_tier == "flex");
    CHECK(prepared.model_invocation_limit() == 4u);
  }
  CHECK(prepared_ok(responses, responses::Request::simple("zz-model-1", "hi", 1000)).facts().tools.empty());
  // Interactions: no tier named, so the policy's default tier, which bills at the standard rates.
  auto interactions = client_of(descriptor_of("google.interactions"));
  {
    auto request = interactions::Request::simple("zz-model-1", "hi", 1000);
    request.builtin_tools.push_back(interactions::GoogleSearchTool{});
    auto prepared = prepared_ok(interactions, request);
    const auto& facts = prepared.facts();
    CHECK(facts.service_tier == "standard" && prepared.descriptor()->policy()->billing_tier("google.interactions", facts.service_tier).empty());
    CHECK(facts.tools.size() == 1 && facts.tools[0].types == std::vector<std::string>{"google_search"} && !facts.tools[0].uses && facts.tools[0].member.empty());
  }
  // Generate: built-in tools and MCP servers, none capped.
  auto generate = client_of(descriptor_of("google.generate"));
  {
    auto request = gemini::Request::simple("zz-model-1", "hi", 1000);
    request.builtin_tools.push_back(gemini::GoogleSearchTool{});
    request.builtin_tools.push_back(gemini::UrlContextTool{});
    gemini::McpServer server;
    server.name = "docs";
    server.url = "https://mcp.example.com/mcp";
    request.mcp_servers.push_back(server);
    auto prepared = prepared_ok(generate, request);
    const auto& facts = prepared.facts();
    CHECK(facts.tools.size() == 3 && facts.tools[0].types == std::vector<std::string>{"google_search"} &&
          facts.tools[1].types == std::vector<std::string>{"url_context"} && facts.tools[2].types == std::vector<std::string>{"mcp:docs"});
    for (const auto& cap : facts.tools) CHECK(!cap.uses && cap.member.empty() && !cap.cap_admitted);
  }
  // Chat at a routing gateway: fallback models, plugins and the routing the request sends, which the body carries too.
  auto gateway = client_of(openrouter_chat());
  {
    auto request = chat_request("vendor/zz-routed", 500);
    request.models = {"vendor/zz-second"};
    request.plugins.push_back(OpenRouterPlugin{"moderation", nullptr});
    request.provider = OpenRouterRouting{};
    request.provider->only = {"zz-host"};
    request.provider->max_price = OpenRouterMaxPrice{1'500'000'000u, 3'000'000'000u, std::nullopt, std::nullopt, std::nullopt};
    auto prepared = prepared_ok(gateway, request);
    const auto& facts = prepared.facts();
    CHECK(facts.fallback_models == std::vector<std::string>{"vendor/zz-second"} && facts.plugins);
    CHECK(facts.routing && facts.routing->only == std::vector<std::string>{"zz-host"});
    CHECK(facts.routing->max_price && facts.routing->max_price->prompt_nano_usd == 1'500'000'000u && facts.routing->max_price->completion_nano_usd == 3'000'000'000u);
    CHECK(prepared.encoded_body().find(R"("max_price":{"prompt":1.5,"completion":3})") != std::string_view::npos);
    CHECK(prepared.encoded_body().find(R"("only":["zz-host"])") != std::string_view::npos);
  }
  // A request that sets a tier names it; a call that is not a chat request has no facts.
  {
    auto request = chat_request("zz-model-1", 100);
    request.service_tier = "flex";
    auto chat = client_of(descriptor_of("openai.chat"));
    CHECK(prepared_ok(chat, request).facts().service_tier == "flex");
    CHECK(prepared_ok(chat, chat_request("zz-model-1", 100)).facts().service_tier.empty());
  }
  CHECK(PreparedRequest{}.facts().tools.empty() && PreparedRequest{}.facts().service_tier.empty());
}

// ---- the worst-case cost ---------------------------------------------------------------------------------------

descriptor::CatalogueSnapshot catalogue_of(std::string_view json) {
  auto loaded = descriptor::load_catalogue(json);
  if (const auto* error = std::get_if<descriptor::ConfigError>(&loaded)) throw std::runtime_error("catalogue refused at " + error->pointer + ": " + error->expected);
  return std::get<descriptor::CatalogueSnapshot>(std::move(loaded));
}
// Prices in USD per token. 1e-6 is 1000 nano-USD a token. The models and the tools are not in the shipped data. zz-model-1
// bills cache writes dearer than input, so its input is bounded at 1250 nano-USD a token.
constexpr std::uint64_t zz_input = 1250, zz_output = 4000;
const auto priced = catalogue_of(R"({"version":1,"models":[
  {"id":"zz-model-1","input_limit":100000,"context_window":120000,
   "pricing":{"input":"0.000001","output":"0.000004","cache_read":"0.0000001","cache_write":"0.00000125",
              "tool:web_search_20250305":"0.01","tool:zz_search_20300101":"0.02","tool:web_search":"0.01","tool:image_generation":"0.04"}},
  {"id":"zz-flex","input_limit":1000,"pricing":{"input":"0.000001","output":"0.000001","input/flex":"0.0000005","output/flex":"0.0000005"}},
  {"id":"zz-dear","input_limit":50000,"pricing":{"input":"0.000003","output":"0.000009"}},
  {"id":"zz-unpriced","input_limit":50000},
  {"id":"zz-nolimit","pricing":{"input":"0.000001","output":"0.000001"}},
  {"id":"zz-band","input_limit":300000,"pricing":{"input":"0.000001","output":"0.000001","input+200000":"0.000002"}},
  {"id":"zz-big","input_limit":4000000000000,"pricing":{"input":"1000","output":"1000"}},
  {"id":"vendor/zz-routed","input_limit":10000,"origins":["https://openrouter.ai"],
   "pricing":{"input":"0.000001","output":"0.000002","ceiling_input":"0.000002","ceiling_output":"0.000004"}},
  {"id":"vendor/zz-second","input_limit":10000,"origins":["https://openrouter.ai"],
   "pricing":{"input":"0.000001","output":"0.000001","ceiling_input":"0.000003","ceiling_output":"0.000003"}},
  {"id":"vendor/zz-requested","input_limit":10000,"origins":["https://openrouter.ai"],
   "pricing":{"input":"0.000001","output":"0.000001","request":"0.0001","ceiling_input":"0.000002","ceiling_output":"0.000002","ceiling_request":"0.0003"}},
  {"id":"vendor/zz-fee-only","input_limit":10000,"origins":["https://openrouter.ai"],
   "pricing":{"input":"0.000001","output":"0.000001","request":"0.0002","ceiling_input":"0.000002","ceiling_output":"0.000002"}},
  {"id":"vendor/zz-unceilinged","input_limit":10000,"origins":["https://openrouter.ai"],"pricing":{"input":"0.000001","output":"0.000001"}},
  {"id":"vendor/zz-flat","input_limit":10000,"pricing":{"input":"0.000001","output":"0.000001","ceiling_input":"0.000002","ceiling_output":"0.000002"}}]})");

std::string dump(const pricing::WorstCase& wc) {
  std::string out = wc.total ? "total " + std::to_string(wc.total->nano_usd) : "no total";
  for (const auto& reason : wc.unbounded) out += "\n  " + std::string(pricing::to_string(reason.by)) + " [" + reason.subject + "] " + reason.detail;
  return out;
}
std::string detail_of(const pricing::WorstCase& wc, pricing::UnboundedBy by, std::string_view subject) {
  for (const auto& reason : wc.unbounded)
    if (reason.by == by && reason.subject == subject) return reason.detail;
  return "(none)";
}
bool has(const pricing::WorstCase& wc, pricing::UnboundedBy by, std::string_view subject = {}) {
  for (const auto& reason : wc.unbounded)
    if (reason.by == by && (subject.empty() || reason.subject == subject)) return true;
  return false;
}
std::uint64_t nano(const pricing::WorstCase& wc) {
  if (!wc.total) throw std::runtime_error("no bound: " + (wc.unbounded.empty() ? std::string("(no reason)") : std::string(pricing::to_string(wc.unbounded[0].by)) + " " + wc.unbounded[0].subject + " " + wc.unbounded[0].detail));
  return wc.total->nano_usd;
}
pricing::WorstCase bound(runtime::Client& client, runtime::Request request, std::optional<std::uint64_t> measured = std::nullopt,
                         std::uint32_t attempts = 1) {
  auto prepared = prepared_ok(client, std::move(request), attempts);
  runtime::WorstCaseOptions options;
  options.measured_input_tokens = measured;
  return runtime::worst_case_cost(prepared, *priced, options);
}

void worst_case_tokens() {
  auto chat = client_of(descriptor_of("openai.chat"));
  // Measured input and the output cap, at the dearest input rate and the output rate.
  auto wc = bound(chat, chat_request("zz-model-1", 1000), 2000);
  CHECK(nano(wc) == 2000u * zz_input + 1000u * zz_output && wc.unbounded.empty() && wc.entry == "zz-model-1" && wc.model == "zz-model-1");
  CHECK(wc.input_tokens == 2000u && wc.output_tokens == 1000u && wc.invocations == 1u && wc.attempts == 1u && wc.tool_uses.empty());
  CHECK(wc.total->evidence == Evidence::Derived && wc.total->rounding == CostRounding::CeilingCatalogueProduct);
  CHECK(!wc.route_ceiling && !wc.pin && !wc.pinned);
  // Without a count, the catalogue's input limit bounds the input; a count above the limit is bounded by it.
  CHECK(nano(bound(chat, chat_request("zz-model-1", 1000))) == 100'000u * zz_input + 1000u * zz_output);
  CHECK(nano(bound(chat, chat_request("zz-model-1", 1000), 5'000'000)) == 100'000u * zz_input + 1000u * zz_output);
  // The attempts the retry policy allows multiply the bound.
  CHECK(nano(bound(chat, chat_request("zz-model-1", 1000), 2000, 3)) == 3 * (2000u * zz_input + 1000u * zz_output));
  CHECK(bound(chat, chat_request("zz-model-1", 1000), 2000, 3).attempts == 3u);
  // The dearest rate over the counters an input may bill (cache writes here), and over the bands: a request that
  // may pass 200000 input tokens is bounded at the long-context rate.
  CHECK(nano(bound(chat, chat_request("zz-band", 10), 1000)) == 1000u * 1000u + 10u * 1000u);
  CHECK(nano(bound(chat, chat_request("zz-band", 10))) == 300'000u * 2000u + 10u * 1000u);
  // A count the host measured for a model with no limit stands in for the limit.
  CHECK(nano(bound(chat, chat_request("zz-nolimit", 10), 500)) == 500u * 1000u + 10u * 1000u);
}

void worst_case_unbounded() {
  auto chat = client_of(descriptor_of("openai.chat"));
  // No output cap: the reason names it, and no total.
  auto wc = bound(chat, chat_request("zz-model-1", std::nullopt), 2000);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::OutputCap) && wc.unbounded.size() == 1);
  // A model the catalogue does not price, at all or for the figure the bound needs.
  wc = bound(chat, chat_request("zz-not-in-the-catalogue", 100), 100);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::ModelPrice, "zz-not-in-the-catalogue"));
  CHECK(has(bound(chat, chat_request("zz-unpriced", 100), 100), pricing::UnboundedBy::ModelPrice, "zz-unpriced"));
  // Neither a count nor a limit: nothing bounds the input.
  CHECK(has(bound(chat, chat_request("zz-nolimit", 100)), pricing::UnboundedBy::InputBound, "zz-nolimit"));
  // Several reasons are all named.
  wc = bound(chat, chat_request("zz-nolimit", std::nullopt));
  CHECK(has(wc, pricing::UnboundedBy::OutputCap) && has(wc, pricing::UnboundedBy::InputBound) && wc.unbounded.size() == 2);
  // Tokens past 64 bits.
  CHECK(has(bound(chat, chat_request("zz-big", 100), 4'000'000'000'000u), pricing::UnboundedBy::Overflow, "zz-big"));
  // The reasons have names.
  CHECK(pricing::to_string(pricing::UnboundedBy::ToolCap) == "ToolCap" && pricing::to_string(pricing::UnboundedBy::OutputCap) == "OutputCap");
  // A request that did not prepare, a handle with nothing, an endpoint call and plugins have no bound either.
  runtime::PreparedRequest none;
  CHECK(!runtime::worst_case_cost(none, *priced).total && has(runtime::worst_case_cost(none, *priced), pricing::UnboundedBy::Unmodeled));
  CHECK(!runtime::worst_case_cost(none).total);
  auto gateway = client_of(openrouter_chat());
  auto request = chat_request("vendor/zz-routed", 100);
  request.plugins.push_back(OpenRouterPlugin{"moderation", nullptr});
  wc = bound(gateway, request, 100);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::Unmodeled, "OpenRouter plugins"));
  // A generation statistics read is not billed: its bound is zero, though its result carries another call's cost.
  auto generations = client_of(openrouter_chat());
  auto endpoint = generations.prepare(generations::Get{"gen-1"});
  CHECK(endpoint.valid());
  wc = runtime::worst_case_cost(endpoint.prepared(), *priced);
  CHECK(wc.total && wc.total->nano_usd == 0 && wc.unbounded.empty());
}

void worst_case_tools() {
  // Messages server tools: three invocations (the request and two uses); each later one is re-prompted with the
  // tool results, so it is bounded at the limit. 2000 + 2 x 100000 input tokens, 3 x 1000 output tokens, 2 uses.
  auto messages = client_of(descriptor_of("anthropic.messages"));
  auto request = messages::Request::simple("zz-model-1", "hi", 1000);
  request.tools.push_back(messages_tool("memory_20250818", "memory"));
  request.tools.push_back(messages_tool("web_search_20250305", "web_search", 2));
  auto wc = bound(messages, request, 2000);
  CHECK(wc.invocations == 3u && wc.input_tokens == 202'000u && wc.output_tokens == 3000u && wc.invocation_input_tokens == 100'000u);
  CHECK(nano(wc) == 202'000u * zz_input + 3000u * zz_output + 2u * 10'000'000u);
  CHECK(wc.tool_fees_nano_usd == 20'000'000u && wc.tool_uses.size() == 1 && wc.tool_uses[0].first == "web_search_20250305" && wc.tool_uses[0].second == 2u);
  // Several invocations need the limit, even with a count.
  CHECK(has(bound(messages, [] { auto r = messages::Request::simple("zz-nolimit", "hi", 10); r.tools.push_back(messages_tool("web_search_20250305", "web_search", 1)); return r; }(), 100),
            pricing::UnboundedBy::InputBound, "zz-nolimit"));
  // The tools' fees are once per attempt; the tokens are per invocation.
  CHECK(nano(bound(messages, request, 2000, 2)) == 2 * nano(wc));
  // No cap on a tool that takes one, and a tool that takes none: the reasons differ.
  request.tools[1].max_uses.reset();
  wc = bound(messages, request, 2000);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::ToolCap, "web_search_20250305").find("sets no max_uses") != std::string::npos);
  auto code = messages::Request::simple("zz-model-1", "hi", 1000);
  code.tools.push_back(messages_tool("code_execution_20250825", "code_execution"));
  wc = bound(messages, code, 2000);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::ToolCap, "code_execution_20250825").find("admits no max_uses") != std::string::npos);
  // A tool the entry lists no fee for.
  auto unfeed = messages::Request::simple("zz-dear", "hi", 100);
  unfeed.tools.push_back(messages_tool("web_search_20250305", "web_search", 1));
  wc = bound(messages, unfeed, 100);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::ToolFee, "web_search_20250305").find("tool:web_search_20250305") != std::string::npos);

  // Responses: one cap for the hosted tools, bounded at the dearest fee of the group.
  auto responses = client_of(descriptor_of("openai.responses"));
  auto hosted = responses::Request::simple("zz-model-1", "hi", 100);
  hosted.hosted_tools.push_back(responses::WebSearchTool{});
  hosted.hosted_tools.push_back(responses::ImageGenerationTool{});
  hosted.max_tool_calls = 3;
  wc = bound(responses, hosted, 1000);
  CHECK(wc.invocations == 4u && wc.tool_uses.size() == 1 && wc.tool_uses[0].first == "image_generation" && wc.tool_uses[0].second == 3u);
  CHECK(nano(wc) == (1000u + 3u * 100'000u) * zz_input + 4u * 100u * zz_output + 3u * 40'000'000u);
  hosted.max_tool_calls.reset();
  wc = bound(responses, hosted, 1000);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::ToolCap, "web_search").find("sets no max_tool_calls") != std::string::npos);
  // Without the cap the request does not bound its invocations either; both are named.
  CHECK(has(wc, pricing::UnboundedBy::Invocations) && wc.unbounded.size() == 2);
  // Google's built-in tools take no cap.
  auto interactions = client_of(descriptor_of("google.interactions"));
  auto search = interactions::Request::simple("zz-model-1", "hi", 100);
  search.builtin_tools.push_back(interactions::GoogleSearchTool{});
  wc = bound(interactions, search, 100);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::ToolCap, "google_search").find("no cap") != std::string::npos);
  // Without server tools the same Interactions request is bounded: the standard tier bills at the unlabelled rates.
  CHECK(nano(bound(interactions, interactions::Request::simple("zz-model-1", "hi", 100), 100)) == 100u * zz_input + 100u * zz_output);
}

void worst_case_tiers_and_fallbacks() {
  auto chat = client_of(descriptor_of("openai.chat"));
  auto flex = chat_request("zz-flex", 100);
  flex.service_tier = "flex";
  CHECK(nano(bound(chat, flex, 100)) == 100u * 500u + 100u * 500u);
  // The standard tier's own name is the unlabelled rates; a tier the entry does not price has no price.
  auto standard = chat_request("zz-flex", 100);
  standard.service_tier = "default";
  CHECK(nano(bound(chat, standard, 100)) == 100u * 1000u + 100u * 1000u);
  auto priority = chat_request("zz-flex", 100);
  priority.service_tier = "priority";
  auto wc = bound(chat, priority, 100);
  CHECK(!wc.total && detail_of(wc, pricing::UnboundedBy::TierPrice, "zz-flex").find("'priority'") != std::string::npos);
  auto automatic = chat_request("zz-flex", 100);
  automatic.service_tier = "auto";
  CHECK(has(bound(chat, automatic, 100), pricing::UnboundedBy::TierPrice, "zz-flex"));
  // Fallback models: the dearest candidate sets the bound, and an unpriced one has none. The count is the requested
  // model's; a fallback is bounded by its own limit.
  auto gateway = client_of(openrouter_chat());
  auto request = chat_request("vendor/zz-routed", 100);
  request.models = {"vendor/zz-second", "vendor/zz-routed"};
  request.provider = OpenRouterRouting{};
  request.provider->max_price = OpenRouterMaxPrice{3'000'000'000u, 4'000'000'000u, std::nullopt, std::nullopt, std::nullopt};
  wc = bound(gateway, request, 500);
  // Routed: priced at the route ceiling, the dearest over the candidates (3 USD and 4 USD per million tokens).
  CHECK(wc.route_ceiling && wc.pin && wc.pin->prompt_nano_usd == 3'000'000'000u && wc.pin->completion_nano_usd == 4'000'000'000u && wc.pinned);
  // The requested model, counted at 500 tokens, costs less than the fallback at its own limit of 10000.
  CHECK(nano(wc) == 10'000u * 3000u + 100u * 4000u && wc.model == "vendor/zz-second" && wc.entry == "vendor/zz-second");
  request.models = {"vendor/zz-second", "vendor/zz-nowhere"};
  CHECK(has(bound(gateway, request, 500), pricing::UnboundedBy::ModelPrice, "vendor/zz-nowhere"));
}

void worst_case_route_ceiling() {
  auto gateway = client_of(openrouter_chat());
  auto request = chat_request("vendor/zz-routed", 100);
  // The ceiling is the price; the request must carry it as provider.max_price, which it does not yet.
  auto wc = bound(gateway, request, 1000);
  CHECK(wc.route_ceiling && nano(wc) == 1000u * 2000u + 100u * 4000u);
  CHECK(wc.pin && wc.pin->prompt_nano_usd == 2'000'000'000u && wc.pin->completion_nano_usd == 4'000'000'000u && !wc.pin->image_nano_usd && !wc.pinned);
  // The request's own cap below the ceiling lowers the pin, field by field; it is pinned when it already says so.
  request.provider = OpenRouterRouting{};
  request.provider->max_price = OpenRouterMaxPrice{1'000'000'000u, std::nullopt, std::nullopt, std::nullopt, 7'000'000'000u};
  wc = bound(gateway, request, 1000);
  CHECK(wc.pin && wc.pin->prompt_nano_usd == 1'000'000'000u && wc.pin->completion_nano_usd == 4'000'000'000u && wc.pin->request_nano_usd == 7'000'000'000u && !wc.pinned);
  request.provider->max_price = OpenRouterMaxPrice{1'000'000'000u, 4'000'000'000u, std::nullopt, std::nullopt, 7'000'000'000u};
  wc = bound(gateway, request, 1000);
  CHECK(wc.pinned && wc.pin->prompt_nano_usd == 1'000'000'000u);
  // A cap above the ceiling does not raise it.
  request.provider->max_price = OpenRouterMaxPrice{9'000'000'000u, 9'000'000'000u, std::nullopt, std::nullopt, std::nullopt};
  wc = bound(gateway, request, 1000);
  CHECK(wc.pin->prompt_nano_usd == 2'000'000'000u && !wc.pinned);
  // A gateway entry without a ceiling: the router may pick any price.
  wc = bound(gateway, chat_request("vendor/zz-unceilinged", 100), 1000);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::RouteCeiling, "vendor/zz-unceilinged"));
  // An entry with a ceiling at an origin that is not a routing gateway cannot be pinned there.
  auto direct = client_of(descriptor_of("openai.chat"));
  wc = bound(direct, chat_request("vendor/zz-flat", 100), 1000);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::RouteCeiling, "vendor/zz-flat"));
  // A non-OpenRouter routed gateway (declared in routed_origins only) does not require OpenRouter route ceilings.
  auto custom_gw_text = policy_edit::edited(
      policy_text(), "openai.chat", "routed_origins", R"(["https://gateway.example"])");
  {
    auto parsed_gw = json::parse(custom_gw_text);
    const auto root_gw = std::get<json::Document>(parsed_gw).root();
    std::string eps = "[";
    for (auto ep : root_gw.get("endpoints").elements()) {
      if (eps.size() > 1) eps += ',';
      if (ep.get("endpoint").as_string() == "embeddings" && ep.get("shape").as_string() == "openai") {
        eps += R"({"billing":{"embed":"model"},"charge_on_accept":true,"endpoint":"embeddings","options":{"properties":{"user":{"max_length":256,"type":"string"}},"type":"object"},"origins":["https://api.openai.com","https://gateway.example"],"paths":{"embed":"/v1/embeddings"},"shape":"openai"})";
      } else {
        eps += ep.dump();
      }
    }
    eps += ']';
    custom_gw_text = policy_edit::edited(custom_gw_text, {}, "endpoints", eps);
  }
  const auto custom_gw_policy = load(custom_gw_text);
  descriptor::presets::PresetOptions gw_options;
  gw_options.id = "custom-gw";
  gw_options.base_url = "https://gateway.example";
  gw_options.policy = custom_gw_policy;
  const auto custom_gw_loaded = descriptor::presets::try_openai_chat(gw_options);
  CHECK(std::holds_alternative<descriptor::ValidatedDescriptor>(custom_gw_loaded));
  const auto& custom_gw_d = std::get<descriptor::ValidatedDescriptor>(custom_gw_loaded);
  CHECK(descriptor::routed_gateway(custom_gw_d) && !descriptor::openrouter_gateway(custom_gw_d));
  auto custom_gw = client_of(custom_gw_d);
  const auto gw_cat = catalogue_of(
      R"({"version":1,"models":[)"
      R"({"id":"vendor/zz-gw","input_limit":10000,"origins":["https://gateway.example"],"pricing":{"input":"0.000001","output":"0.000002"}},)"
      R"({"id":"vendor/zz-gw-embed","input_limit":1000,"origins":["https://gateway.example"],"pricing":{"input":"0.000001"}}]})");
  runtime::WorstCaseOptions gw_wc_opts;
  gw_wc_opts.measured_input_tokens = 1000;
  const auto gw_wc = runtime::worst_case_cost(prepared_ok(custom_gw, chat_request("vendor/zz-gw", 100)), *gw_cat, gw_wc_opts);
  CHECK(gw_wc.total && gw_wc.total->nano_usd == 1000u * 1000u + 100u * 2000u && !gw_wc.route_ceiling &&
        !has(gw_wc, pricing::UnboundedBy::RouteCeiling));
  const auto gw_embed_call = custom_gw.prepare(embeddings::Request{"vendor/zz-gw-embed", {{"hello"}}});
  const auto& gw_embed = gw_embed_call.prepared();
  CHECK(!gw_embed.error() && !gw_embed.endpoint_facts().routed_gateway);
  runtime::EndpointCostOptions gw_ep_opts;
  gw_ep_opts.measured_input_tokens = 10;
  const auto gw_eb = runtime::endpoint_worst_case_cost(gw_embed, *gw_cat, gw_ep_opts);
  CHECK(gw_eb.total && !gw_eb.route_ceiling && gw_eb.unbounded.empty());
  // A listed per-request ceiling is pinned like the token ceilings and charged once. 0.0003 USD is 300000 nano-USD.
  auto fee = bound(gateway, chat_request("vendor/zz-requested", 100), 1000);
  CHECK(nano(fee) == 1000u * 2000u + 100u * 2000u + 300'000u);
  CHECK(fee.pin && fee.pin->request_nano_usd == 300'000u && fee.pin->prompt_nano_usd == 2'000'000'000u && !fee.pinned);
  // The request's own cap lowers it, field by field, and it is pinned once the request says so.
  request = chat_request("vendor/zz-requested", 100);
  request.provider = OpenRouterRouting{};
  request.provider->max_price = OpenRouterMaxPrice{2'000'000'000u, 2'000'000'000u, std::nullopt, std::nullopt, 100'000u};
  fee = bound(gateway, request, 1000);
  CHECK(fee.pin && fee.pin->request_nano_usd == 100'000u && fee.pinned && nano(fee) == 1000u * 2000u + 100u * 2000u + 300'000u);
  request.provider->max_price->request_nano_usd = 900'000u;
  fee = bound(gateway, request, 1000);
  CHECK(fee.pin->request_nano_usd == 300'000u && !fee.pinned);
  // One pin covers every candidate: a fallback that lists no per-request ceiling is bounded at the pinned one too, and
  // at the dearest token ceilings (3 USD a million), on its own limit of 10000 input tokens.
  request = chat_request("vendor/zz-requested", 100);
  request.models = {"vendor/zz-second"};
  fee = bound(gateway, request, 1000);
  CHECK(nano(fee) == 10'000u * 3000u + 100u * 3000u + 300'000u && fee.model == "vendor/zz-second");
  CHECK(fee.pin && fee.pin->request_nano_usd == 300'000u && fee.pin->prompt_nano_usd == 3'000'000'000u);
  // A request fee without a ceiling is charged and pinned as well, and an entry with no request fee pins none.
  fee = bound(gateway, chat_request("vendor/zz-fee-only", 100), 1000);
  CHECK(nano(fee) == 1000u * 2000u + 100u * 2000u + 200'000u && fee.pin && fee.pin->request_nano_usd == 200'000u && !fee.pinned);
  CHECK(!bound(gateway, chat_request("vendor/zz-routed", 100), 1000).pin->request_nano_usd);
  // The route ceiling over the largest max_price amount: 10 USD a token is 10^16 nano-USD a million, above 2^53.
  const auto huge = catalogue_of(R"({"version":1,"models":[{"id":"vendor/zz-huge","input_limit":10,"pricing":{"input":"1","output":"1","ceiling_input":"10","ceiling_output":"1"}}]})");
  auto prepared = prepared_ok(gateway, chat_request("vendor/zz-huge", 1), 1);
  auto huge_bound = runtime::worst_case_cost(prepared, *huge);
  CHECK(has(huge_bound, pricing::UnboundedBy::RouteCeiling, "vendor/zz-huge") && huge_bound.unbounded.size() == 1 &&
        huge_bound.unbounded[0].detail.find("max_price") != std::string::npos);
  // A ceiling past 64 bits is no fixed amount: the ceiling row is named, as a variable one is.
  const auto past = catalogue_of(R"({"version":1,"models":[{"id":"vendor/zz-huge","input_limit":10,"pricing":{"input":"1","output":"1","ceiling_input":"10000000","ceiling_output":"1"}}]})");
  huge_bound = runtime::worst_case_cost(prepared, *past);
  CHECK(has(huge_bound, pricing::UnboundedBy::ModelPrice, "vendor/zz-huge") && huge_bound.unbounded.size() == 1 &&
        huge_bound.unbounded[0].detail.find("ceiling_input") != std::string::npos);
}

// The bound never falls under what the catalogue would charge for usage that reaches the caps, counter by counter.
void worst_case_covers_usage() {
  auto messages = client_of(descriptor_of("anthropic.messages"));
  auto request = messages::Request::simple("zz-model-1", "hi", 1000);
  request.tools.push_back(messages_tool("web_search_20250305", "web_search", 2));
  const auto wc = bound(messages, request, 2000);
  const ServedModel served{"zz-model-1", "zz-model-1", ServedRelation::Exact};
  // The dearest mix of input counters: all of the bound's input as cache writes (the dearest input rate).
  for (const bool writes : {false, true}) {
    Usage usage;
    usage.input_total = Count{wc.input_tokens, Evidence::Reported};
    usage.output_total = Count{wc.output_tokens, Evidence::Reported};
    if (writes) usage.cache_write = Count{wc.input_tokens, Evidence::Reported};
    const auto estimate = pricing::estimate(*priced, "anthropic.messages", "https://api.anthropic.com", served, usage);
    CHECK(estimate.total && estimate.total->nano_usd + wc.tool_fees_nano_usd <= wc.total->nano_usd);
    if (writes) CHECK(estimate.total->nano_usd > wc.input_tokens * 1000u);
  }
}

// The synthetic policy (an extra tool, an unknown model) through the estimator unchanged.
void worst_case_synthetic_policy() {
  auto text = policy_text();
  const std::string memory = R"({"client":true,"max_uses":false,"name":"memory","type":"memory_20250818"},)";
  text = replaced(text, memory, R"({"max_uses":true,"name":"zz_search","type":"zz_search_20300101"},)" + memory);
  const auto policy = load(text);
  auto with_priced = policy->with_catalogue(priced);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(with_priced));
  auto snapshot = std::get<descriptor::PolicySnapshot>(with_priced);
  auto messages = client_of(descriptor_of("anthropic.messages", snapshot));
  auto request = messages::Request::simple("zz-model-1", "hi", 1000);
  request.tools.push_back(messages_tool("zz_search_20300101", "zz_search", 4));
  auto prepared = prepared_ok(messages, request);
  // The policy's own catalogue answers when none is passed, and the new tool is priced under its own unit.
  const auto wc = runtime::worst_case_cost(prepared, runtime::WorstCaseOptions{2000});
  CHECK(wc.invocations == 5u && wc.tool_uses.size() == 1 && wc.tool_uses[0].first == "zz_search_20300101" && wc.tool_fees_nano_usd == 4u * 20'000'000u);
  // Without a fee for the new tool in the catalogue, the unit is named.
  const auto bare = catalogue_of(R"({"version":1,"models":[{"id":"zz-model-1","input_limit":1000,"pricing":{"input":"0.000001","output":"0.000001"}}]})");
  const auto without = runtime::worst_case_cost(prepared, *bare);
  CHECK(!without.total && detail_of(without, pricing::UnboundedBy::ToolFee, "zz_search_20300101").find("tool:zz_search_20300101") != std::string::npos);
  // The shipped catalogue knows no zz-model-1 at all.
  const auto shipped = runtime::worst_case_cost(prepared, *descriptor::builtin_catalogue());
  CHECK(!shipped.total && has(shipped, pricing::UnboundedBy::ModelPrice, "zz-model-1"));
}

// ---- model facts from the catalogue --------------------------------------------------------------------------

// What the catalogue states about a model's temperature and control values, the questions a host's reject list asks.
void model_facts() {
  using descriptor::Control;
  const auto policy = descriptor::builtin_policy();
  CHECK(policy->temperature_admitted("openai.chat", "https://api.openai.com", "gpt-6-luna") == false);
  CHECK(policy->temperature_admitted("openai.responses", "https://api.openai.com", "o3-mini") == false);
  CHECK(policy->temperature_admitted("anthropic.messages", "https://api.anthropic.com", "claude-opus-4-8") == false);
  // Nothing stated: send it, and the provider answers.
  CHECK(!policy->temperature_admitted("openai.chat", "https://api.example.test", "gpt-6-luna"));
  CHECK(!policy->temperature_admitted("anthropic.messages", "https://api.anthropic.com", "claude-haiku-4-5-20251001"));
  CHECK(!policy->temperature_admitted("anthropic.messages", "https://openrouter.ai", "anthropic/claude-opus-4.7"));
  CHECK(!policy->temperature_admitted("zz.family", "https://zz.example", "zz-model-1"));
  for (const auto family : families)
    for (const auto control : all_controls) CHECK(!policy->control_value_admitted(family, "https://api.openai.com", "gpt-6-luna", control, "low"));
  // The retired members say nothing.
  CHECK(!policy->temperature_forbidden_by_generation("anthropic.messages", "claude-opus-4-8"));
  for (const auto family : families) CHECK(policy->family(family)->temperature_forbidden_model_prefixes.empty());
  for (const auto control : all_controls)
    CHECK(descriptor::control_takes_values(control) == (control == Control::ReasoningEffort || control == Control::ReasoningSummary ||
                                                         control == Control::ThinkingLevel || control == Control::ServiceTier));

  // A model whose entry narrows the family's thinking levels.
  const auto facts = catalogue_of(R"({"version":1,"models":[{"id":"x-model","families":["google.interactions"],"control_values":{"thinking_level":["low","high"]}}]})");
  auto attached = policy->with_catalogue(facts);
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(attached));
  const auto snapshot = std::get<descriptor::PolicySnapshot>(attached);
  const auto d = descriptor_of("google.interactions", snapshot);
  const auto origin = d.base_url();
  CHECK(snapshot->control_value_admitted("google.interactions", origin, "x-model", Control::ThinkingLevel, "high") == true);
  CHECK(snapshot->control_value_admitted("google.interactions", origin, "x-model", Control::ThinkingLevel, "medium") == false);
  CHECK(!snapshot->control_value_admitted("google.interactions", origin, "x-model", Control::ServiceTier, "flex"));
  CHECK(!snapshot->control_value_admitted("google.interactions", origin, "x-model", Control::Temperature, "low"));
  CHECK(!snapshot->control_value_admitted("google.interactions", origin, "zz-model-1", Control::ThinkingLevel, "medium"));
  CHECK(!snapshot->control_value_admitted("google.generate", origin, "x-model", Control::ThinkingLevel, "medium"));
  auto client = client_of(d);
  auto request = interactions::Request::simple("x-model", "hi", 1000);
  request.thinking_level = "high";
  prepared_ok(client, request);
  auto reason_of = [&](const interactions::Request& value) {
    auto prepared = client.prepare(value, run_with(1));
    CHECK(prepared.error() && prepared.error()->kind == ErrorKind::InvalidRequest);
    return prepared.error() ? prepared.error()->reason : std::string();
  };
  request.thinking_level = "medium";
  CHECK(reason_of(request) == "request.choice.control_value_not_admitted_for_the_model");
  // A value the family does not list keeps its own refusal; a model no entry names takes any value the family lists.
  request.thinking_level = "ultra";
  CHECK(reason_of(request) == "request.choice.unsupported_typed_semantic_control");
  auto other = interactions::Request::simple("zz-model-1", "hi", 1000);
  other.thinking_level = "medium";
  prepared_ok(client, other);

  // An entry's defaults, over each family, must take a value the deciding list admits. The family's default counts:
  // Responses summarizes at "auto" and reasons at "low" by default.
  auto pointer = [&](std::string_view models) {
    const auto loaded = policy->with_catalogue(catalogue_of(std::string(R"({"version":1,"models":[)") + std::string(models) + "]}"));
    const auto* error = std::get_if<descriptor::ConfigError>(&loaded);
    return error ? error->pointer : std::string("attached");
  };
  CHECK(pointer(R"({"id":"x-model","families":["google.interactions"],"control_values":{"thinking_level":["low","high"]},"defaults":{"google.interactions":{"thinking_level":"medium"}}})") ==
        "/model_catalogue/models/x-model/defaults/google.interactions");
  CHECK(pointer(R"({"id":"x-model","families":["openai.responses"],"control_values":{"reasoning_summary":["concise"]}})") ==
        "/model_catalogue/models/x-model/defaults/openai.responses");
  // A list that shares no value with a family that lists values for the control.
  CHECK(pointer(R"({"id":"x-model","families":["google.interactions"],"control_values":{"service_tier":["flex"]}})") ==
        "/model_catalogue/models/x-model/control_values/service_tier");
  CHECK(pointer(R"({"id":"x-model","control_values":{"reasoning_effort":["high"]}})") == "/model_catalogue/models/x-model/defaults/openai.responses");
  CHECK(pointer(R"({"id":"x-model","control_values":{"reasoning_effort":["high"]},"defaults":{"openai.responses":{"reasoning_effort":"high"}}})") == "attached");
  CHECK(pointer(R"({"id":"x-model","families":["openai.chat"],"control_values":{"reasoning_effort":["high"]}})") == "attached");
  // Across entries: a profile's list that leaves out an exact entry's default is refused when attached; with the
  // default inside the list the request that inherits it is sent, and an explicit value outside it is refused.
  const std::string profile = R"({"id":"x-","match":"prefix","families":["google.interactions"],"control_values":{"thinking_level":["low"]}})";
  CHECK(pointer(profile + R"(,{"id":"x-model","families":["google.interactions"],"defaults":{"google.interactions":{"thinking_level":"high"}}})") ==
        "/model_catalogue/models/x-model/defaults/google.interactions");
  auto inherited = policy->with_catalogue(catalogue_of(R"({"version":1,"models":[)" + profile +
      R"(,{"id":"x-model","families":["google.interactions"],"defaults":{"google.interactions":{"thinking_level":"low"}}}]})"));
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(inherited));
  auto inheriting = client_of(descriptor_of("google.interactions", std::get<descriptor::PolicySnapshot>(inherited)));
  prepared_ok(inheriting, interactions::Request::simple("x-model", "hi", 1000));
  auto explicit_level = interactions::Request::simple("x-model", "hi", 1000);
  explicit_level.thinking_level = "high";
  auto prepared = inheriting.prepare(explicit_level, run_with(1));
  CHECK(prepared.error() && prepared.error()->reason == "request.choice.control_value_not_admitted_for_the_model");
}

// The embedded temperature profiles take part in the lookup that prices a call. A host's shorter profile with prices,
// merged under the embedded catalogue, is shadowed for the ids an embedded profile covers at that profile's origin, so
// the bound there names the model; at another origin, and for an id no embedded profile covers, the host's prices bound it.
void worst_case_shadowed_profile() {
  const auto host = catalogue_of(R"({"version":1,"models":[{"id":"gpt-","match":"prefix","input_limit":1000,"pricing":{"input":"0.000001","output":"0.000001"}}]})");
  const descriptor::CatalogueSnapshot layers[]{host, descriptor::builtin_catalogue()};
  auto merged = descriptor::merge_catalogues(layers);
  CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(merged));
  const auto& catalogue = *std::get<descriptor::CatalogueSnapshot>(merged);
  runtime::WorstCaseOptions options;
  options.measured_input_tokens = 100;
  auto direct = client_of(descriptor_of("openai.chat"));
  const auto shadowed = runtime::worst_case_cost(prepared_ok(direct, chat_request("gpt-5-mini", 100)), catalogue, options);
  CHECK(!shadowed.total && detail_of(shadowed, pricing::UnboundedBy::ModelPrice, "gpt-5-mini") == "the catalogue has no price for the model at the origin");
  CHECK(nano(runtime::worst_case_cost(prepared_ok(direct, chat_request("gpt-4o", 100)), catalogue, options)) == 100u * 1000u + 100u * 1000u);
  auto local = client_of(descriptor::presets::loopback_chat());
  CHECK(nano(runtime::worst_case_cost(prepared_ok(local, chat_request("gpt-5-mini", 100)), catalogue, options)) == 100u * 1000u + 100u * 1000u);
}

// ---- endpoint billing ----------------------------------------------------------------------------------------

using Billing = descriptor::EndpointBilling;
// The built-in policy text with `endpoints` in place of its endpoint facts.
std::string policy_with_endpoints(std::string_view endpoints) {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  const auto root = std::get<json::Document>(parsed).root();
  std::string text = "{";
  for (auto member : root.members()) {
    if (text.size() > 1) text += ',';
    text += json::quote(member.key) + ":" + (member.key == "endpoints" ? std::string(endpoints) : member.value.dump());
  }
  return text + "}";
}
// The built-in endpoint facts without `billing` and `carried_tier`, as a policy written before they existed states them.
std::string facts_without_billing() {
  auto parsed = json::parse(config_defaults::descriptor_policy_json);
  const auto root = std::get<json::Document>(parsed).root();
  std::string out = "[";
  for (auto fact : root.get("endpoints").elements()) {
    if (out.size() > 1) out += ',';
    std::string members;
    for (auto member : fact.members()) {
      if (member.key == "billing" || member.key == "carried_tier") continue;
      members += (members.empty() ? "" : ",") + json::quote(member.key) + ":" + member.value.dump();
    }
    out += "{" + members + "}";
  }
  return out + "]";
}
// One endpoint fact: `fact` (its text without the closing brace) and `members`.
std::string one_fact(std::string_view fact, std::string_view members = {}) {
  return policy_with_endpoints("[" + std::string(fact) + std::string(members) + "}]");
}
constexpr std::string_view openai = "https://api.openai.com", anthropic = "https://api.anthropic.com",
                           google = "https://generativelanguage.googleapis.com", openrouter = "https://openrouter.ai";
const std::string images_fact = R"({"endpoint":"images","shape":"openai","origins":["https://api.openai.com"],"paths":{"generate":"/v1/images/generations","edit":"/v1/images/edits"},"charge_on_accept":true)";
const std::string videos_fact = R"({"endpoint":"videos","shape":"openrouter","origins":["https://openrouter.ai"],"paths":{"submit":"/api/v1/videos","poll":"/api/v1/videos/{id}","download":"/api/v1/videos/{id}/content"},"charge_on_accept":true)";
const std::string files_fact = R"({"endpoint":"files","shape":"google","origins":["https://generativelanguage.googleapis.com"],"paths":{"upload":"/upload/v1beta/files","get":"/v1beta/{id}","start":"/upload/v1beta/files"},"auth":"x-goog-api-key")";
const std::string batches_fact = R"({"endpoint":"batches","shape":"anthropic","origins":["https://api.anthropic.com"],"paths":{"submit":"/v1/messages/batches","get":"/v1/messages/batches/{id}"},"auth":"x-api-key","charge_on_accept":true)";
const std::string moderation_fact = R"({"endpoint":"moderation","shape":"openai","origins":["https://api.openai.com"],"paths":{"check":"/v1/moderations"})";

void endpoint_billing_forms() {
  // One value for the whole endpoint: every call, a Google upload step that has no path of its own included.
  auto policy = load(one_fact(files_fact, R"(,"billing":"none")"));
  for (const auto operation : {"upload", "get", "start", "list", "content", "part", "query", "cancel"})
    CHECK(policy->endpoint_billing("files", google, operation) == Billing::None);
  CHECK(policy->carried_tier("files", google).empty());
  // At another origin, or for another endpoint, the policy says nothing.
  CHECK(policy->endpoint_billing("files", openai, "get") == Billing::Unstated && policy->endpoint_billing("batches", google, "get") == Billing::Unstated);
  // Per operation.
  policy = load(one_fact(images_fact, R"(,"billing":{"generate":"model","edit":"model"})"));
  CHECK(policy->endpoint_billing("images", openai, "generate") == Billing::Model && policy->endpoint_billing("images", openai, "edit") == Billing::Model);
  CHECK(policy->endpoint_billing("images", openai, "") == Billing::Unstated && policy->endpoint_billing("images", openai, "zz") == Billing::Unstated);
  policy = load(one_fact(videos_fact, R"(,"billing":{"submit":"model","poll":"none","download":"none"})"));
  CHECK(policy->endpoint_billing("videos", openrouter, "submit") == Billing::Model && policy->endpoint_billing("videos", openrouter, "poll") == Billing::None &&
        policy->endpoint_billing("videos", openrouter, "download") == Billing::None);
  // Carried requests, priced under the fact's tier. An operation of the shape without a path may be named, and one the
  // statement leaves out is unstated.
  policy = load(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"none","delete":"none"},"carried_tier":"batch")"));
  CHECK(policy->endpoint_billing("batches", anthropic, "submit") == Billing::Carried && policy->endpoint_billing("batches", anthropic, "get") == Billing::None &&
        policy->endpoint_billing("batches", anthropic, "delete") == Billing::None && policy->endpoint_billing("batches", anthropic, "cancel") == Billing::Unstated);
  CHECK(policy->carried_tier("batches", anthropic) == "batch" && policy->carried_tier("batches", openai).empty());
  // A fact without charge_on_accept may state any admitted value.
  CHECK(load(one_fact(moderation_fact, R"(,"billing":"none")"))->endpoint_billing("moderation", openai, "check") == Billing::None);
  CHECK(load(one_fact(moderation_fact, R"(,"billing":"model")"))->endpoint_billing("moderation", openai, "check") == Billing::Model);
  // Without the member, every operation is unstated.
  policy = load(one_fact(images_fact));
  CHECK(policy->endpoint_billing("images", openai, "generate") == Billing::Unstated && policy->endpoint_billing("images", openai, "edit") == Billing::Unstated &&
        policy->carried_tier("images", openai).empty());
  // The statement survives another catalogue.
  auto recatalogued = descriptor::builtin_policy()->with_catalogue(descriptor::builtin_catalogue());
  CHECK(std::holds_alternative<descriptor::PolicySnapshot>(recatalogued));
  const auto& other = std::get<descriptor::PolicySnapshot>(recatalogued);
  CHECK(other->endpoint_billing("videos", openrouter, "poll") == Billing::None && other->endpoint_billing("videos", openrouter, "submit") == Billing::Model &&
        other->carried_tier("batches", openai) == "batch");
  // The names.
  CHECK(to_string(Billing::Unstated) == "Unstated" && to_string(Billing::Carried) == "Carried" && from_string<Billing>("None") == Billing::None);
}

void endpoint_billing_refusals() {
  constexpr auto billing = "/endpoints/billing", tier = "/endpoints/carried_tier";
  // An operation the shape does not have, and a statement that leaves out an operation of `paths`.
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"model","edit":"model","speak":"model"})"), billing));
  CHECK(refused(one_fact(R"({"endpoint":"images","shape":"openrouter","origins":["https://openrouter.ai"],"paths":{"generate":"/api/v1/images"},"charge_on_accept":true)",
                         R"(,"billing":{"generate":"model","edit":"model"})"), billing));
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"model"})"), billing));
  CHECK(refused(one_fact(images_fact, R"(,"billing":{})"), billing));
  // A value other than none, model, carried or unpriced.
  for (const auto value : {R"("free")", R"("Model")", R"("unstated")", "1", "null", "true", R"(["none"])", R"("")"})
    CHECK(refused(one_fact(moderation_fact, std::string(R"(,"billing":)") + value), billing));
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"model","edit":"free"})"), billing));
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"model","edit":null})"), billing));
  // `carried` only for a batch submit, `model` only where the request names a model.
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"carried","edit":"model"},"carried_tier":"batch")"), billing));
  CHECK(refused(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"carried"},"carried_tier":"batch")"), billing));
  CHECK(refused(one_fact(batches_fact, R"(,"billing":"carried","carried_tier":"batch")"), billing));
  CHECK(refused(one_fact(batches_fact, R"(,"billing":{"submit":"model","get":"none"})"), billing));
  CHECK(refused(one_fact(files_fact, R"(,"billing":{"upload":"model","get":"none","start":"none"})"), billing));
  CHECK(refused(one_fact(files_fact, R"(,"billing":"model")"), billing));
  CHECK(refused(one_fact(videos_fact, R"(,"billing":{"submit":"model","poll":"model","download":"none"})"), billing));
  CHECK(refused(one_fact(videos_fact, R"(,"billing":"model")"), billing));
  // A fact that charges once it accepts a call bills one of its operations.
  CHECK(refused(one_fact(images_fact, R"(,"billing":{"generate":"none","edit":"none"})"), billing));
  CHECK(refused(one_fact(videos_fact, R"(,"billing":"none")"), billing));
  CHECK(refused(one_fact(batches_fact, R"(,"billing":{"submit":"none","get":"none"})"), billing));
  // The tier: with carried requests only, and a tier name.
  CHECK(refused(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"none"})"), tier));
  CHECK(refused(one_fact(moderation_fact, R"(,"billing":"none","carried_tier":"batch")"), tier));
  CHECK(refused(one_fact(batches_fact, R"(,"carried_tier":"batch")"), tier));
  for (const auto value : {R"("")", R"("a/b")", R"("a+b")", R"("a b")", "7", "null"})
    CHECK(refused(one_fact(batches_fact, std::string(R"(,"billing":{"submit":"carried","get":"none"},"carried_tier":)") + value), tier));
  // An empty tier is refused by the text check every policy string passes: a tier is 1 to 64 bytes.
  const auto empty_tier = descriptor::load_policy(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"none"},"carried_tier":"")"),
                                                  config_defaults::codec_defaults_json);
  CHECK(std::holds_alternative<descriptor::ConfigError>(empty_tier) && std::get<descriptor::ConfigError>(empty_tier).pointer == tier &&
        std::get<descriptor::ConfigError>(empty_tier).expected == "bounded nonempty string");
  CHECK(load(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"none"},"carried_tier":"b")"))->carried_tier("batches", anthropic) == "b");
  CHECK(refused(one_fact(batches_fact, R"(,"billing":{"submit":"carried","get":"none"},"carried_tier":")" + std::string(65, 'b') + "\""), tier));
  // A statement that names an operation twice never reaches the loader: the JSON reader refuses a repeated member,
  // so the policy fails to load as a whole.
  const auto repeated = one_fact(batches_fact, R"(,"billing":{"submit":"none","submit":"carried"},"carried_tier":"batch")");
  {
    const auto parsed = json::parse(repeated);
    const auto* error = std::get_if<json::ParseError>(&parsed);
    CHECK(error && error->code == json::ParseCode::DuplicateKey && error->pointer == "/endpoints/0/billing/submit");
    const auto loaded = descriptor::load_policy(repeated, config_defaults::codec_defaults_json);
    CHECK(std::holds_alternative<descriptor::ConfigError>(loaded) && std::get<descriptor::ConfigError>(loaded).pointer.empty() &&
          std::get<descriptor::ConfigError>(loaded).expected == "strict bounded JSON policy");
  }
  // A fact whose endpoint or shape has no operation table cannot load, with or without a statement, so no value is kept
  // for it.
  for (const auto& unknown : {std::string(R"({"endpoint":"zz","shape":"openai","origins":["https://api.openai.com"],"paths":{"check":"/v1/zz"})"),
                              std::string(R"({"endpoint":"moderation","shape":"google","origins":["https://api.openai.com"],"paths":{"check":"/v1/moderations"})")}) {
    CHECK(refused(one_fact(unknown), "/endpoints/shape"));
    CHECK(refused(one_fact(unknown, R"(,"billing":"none")"), "/endpoints/shape"));
    CHECK(refused(one_fact(unknown, R"(,"billing":{"check":"none"})"), "/endpoints/shape"));
  }
}

// What the built-in policy states, per endpoint, shape and operation. Every operation of every fact's `paths` is here,
// and so are the steps of Google's resumable upload, which have no path of their own.
struct BuiltinBilling { std::string_view endpoint, shape, operation; Billing billing; };
constexpr BuiltinBilling builtin_billing[]{
    {"images", "openai", "generate", Billing::Model}, {"images", "openai", "edit", Billing::Model},
    {"images", "openrouter", "generate", Billing::Model},
    {"decisions", "openai", "decide", Billing::Model}, {"decisions", "openrouter", "decide", Billing::Model},
    {"embeddings", "openai", "embed", Billing::Model}, {"embeddings", "openrouter", "embed", Billing::Model},
    {"embeddings", "google", "embed", Billing::Model},
    {"rerank", "openrouter", "rank", Billing::Model},
    {"moderation", "openai", "check", Billing::None},
    {"speech", "openai", "speak", Billing::Model}, {"speech", "openrouter", "speak", Billing::Model},
    {"transcription", "openai", "transcribe", Billing::Model}, {"transcription", "openai", "translate", Billing::Model},
    {"transcription", "openrouter", "transcribe", Billing::Model},
    {"videos", "openrouter", "submit", Billing::Model}, {"videos", "openrouter", "poll", Billing::None},
    {"videos", "openrouter", "download", Billing::None},
    {"videos", "openai", "submit", Billing::Model}, {"videos", "openai", "poll", Billing::None},
    {"videos", "openai", "download", Billing::None}, {"videos", "openai", "list", Billing::None},
    {"videos", "openai", "delete", Billing::None}, {"videos", "openai", "remix", Billing::Unpriced},
    {"files", "openai", "upload", Billing::None}, {"files", "openai", "get", Billing::None}, {"files", "openai", "list", Billing::None},
    {"files", "openai", "delete", Billing::None}, {"files", "openai", "content", Billing::None}, {"files", "openai", "start", Billing::None},
    {"files", "openai", "part", Billing::None}, {"files", "openai", "complete", Billing::None}, {"files", "openai", "cancel", Billing::None},
    {"files", "anthropic", "upload", Billing::None}, {"files", "anthropic", "get", Billing::None}, {"files", "anthropic", "list", Billing::None},
    {"files", "anthropic", "delete", Billing::None}, {"files", "anthropic", "content", Billing::None},
    {"files", "google", "upload", Billing::None}, {"files", "google", "get", Billing::None}, {"files", "google", "list", Billing::None},
    {"files", "google", "delete", Billing::None}, {"files", "google", "content", Billing::None}, {"files", "google", "start", Billing::None},
    {"files", "google", "part", Billing::None}, {"files", "google", "query", Billing::None}, {"files", "google", "cancel", Billing::None},
    {"files", "openrouter", "upload", Billing::None}, {"files", "openrouter", "get", Billing::None}, {"files", "openrouter", "list", Billing::None},
    {"files", "openrouter", "delete", Billing::None}, {"files", "openrouter", "content", Billing::None},
    {"batches", "openai", "submit", Billing::Carried}, {"batches", "openai", "get", Billing::None}, {"batches", "openai", "cancel", Billing::None},
    {"batches", "anthropic", "submit", Billing::Carried}, {"batches", "anthropic", "get", Billing::None},
    {"batches", "anthropic", "cancel", Billing::None}, {"batches", "anthropic", "delete", Billing::None},
    {"batches", "anthropic", "results", Billing::None},
    {"batches", "google", "submit", Billing::Carried}, {"batches", "google", "get", Billing::None}, {"batches", "google", "cancel", Billing::None},
    {"batches", "google", "delete", Billing::None},
    {"batches", "openrouter", "submit", Billing::Carried}, {"batches", "openrouter", "get", Billing::None},
    {"batches", "openrouter", "list", Billing::None}, {"batches", "openrouter", "delete", Billing::None},
    {"tokens", "openai", "count", Billing::None}, {"tokens", "anthropic", "count", Billing::None}, {"tokens", "google", "count", Billing::None},
    {"tokens", "vertex", "count", Billing::None},
    {"generations", "openrouter", "get", Billing::None},
    {"stores", "openai", "create", Billing::Unpriced}, {"stores", "openai", "get", Billing::None}, {"stores", "openai", "list", Billing::None},
    {"stores", "openai", "update", Billing::None}, {"stores", "openai", "delete", Billing::None},
    {"stores", "openai", "search", Billing::Unpriced}, {"stores", "openai", "file_add", Billing::Unpriced},
    {"stores", "openai", "file_get", Billing::None}, {"stores", "openai", "file_list", Billing::None},
    {"stores", "openai", "file_update", Billing::None}, {"stores", "openai", "file_delete", Billing::None},
    {"stores", "openai", "file_content", Billing::None}, {"stores", "openai", "batch_create", Billing::Unpriced},
    {"stores", "openai", "batch_get", Billing::None}, {"stores", "openai", "batch_cancel", Billing::None},
    {"stores", "openai", "batch_files", Billing::None},
    {"stores", "google", "create", Billing::None}, {"stores", "google", "get", Billing::None}, {"stores", "google", "list", Billing::None},
    {"stores", "google", "delete", Billing::None}, {"stores", "google", "import", Billing::Unpriced},
    {"stores", "google", "document_get", Billing::None}, {"stores", "google", "document_list", Billing::None},
    {"stores", "google", "document_delete", Billing::None}, {"stores", "google", "operation_get", Billing::None},
    {"realtime", "google", "connect", Billing::Model}, {"realtime", "openai", "connect", Billing::Model},
    {"realtime_translations", "openai", "connect", Billing::Model},
    {"realtime_translations", "openai", "create_client_secret", Billing::None},
    {"live_interactions", "google", "connect", Billing::Model},
    {"live_interactions", "google", "create_auth_token", Billing::None},
    {"live_interactions", "google", "delete_auth_token", Billing::None},
    {"live_sessions", "openai", "connect", Billing::Model},
    {"live_sessions", "openai", "attach", Billing::None},
    {"live_sessions", "openai", "fork_ws", Billing::Unpriced},
    {"live_sessions", "openai", "create", Billing::Unpriced},
    {"live_sessions", "openai", "fork", Billing::Unpriced},
    {"live_sessions", "openai", "content", Billing::None},
    {"live_sessions", "openai", "accept", Billing::Unpriced},
    {"live_sessions", "openai", "reject", Billing::None},
    {"live_sessions", "openai", "hangup", Billing::None},
    {"live_sessions", "openai", "refer", Billing::None},
    {"skills", "openai", "create", Billing::None},
    {"skills", "openai", "get", Billing::None},
    {"skills", "openai", "list", Billing::None},
    {"skills", "openai", "update", Billing::None},
    {"skills", "openai", "delete", Billing::None},
    {"skills", "openai", "content", Billing::None},
    {"skills", "openai", "version_create", Billing::None},
    {"skills", "openai", "version_get", Billing::None},
    {"skills", "openai", "version_list", Billing::None},
    {"skills", "openai", "version_delete", Billing::None},
    {"skills", "openai", "version_content", Billing::None},
    {"containers", "openai", "create", Billing::Unpriced},
    {"containers", "openai", "get", Billing::None},
    {"containers", "openai", "list", Billing::None},
    {"containers", "openai", "delete", Billing::None},
    {"containers", "openai", "file_create", Billing::None},
    {"containers", "openai", "file_get", Billing::None},
    {"containers", "openai", "file_list", Billing::None},
    {"containers", "openai", "file_delete", Billing::None},
    {"containers", "openai", "file_content", Billing::None},
    {"conversations", "openai", "create", Billing::None},
    {"conversations", "openai", "get", Billing::None},
    {"conversations", "openai", "update", Billing::None},
    {"conversations", "openai", "delete", Billing::None},
    {"conversations", "openai", "item_create", Billing::None},
    {"conversations", "openai", "item_get", Billing::None},
    {"conversations", "openai", "item_list", Billing::None},
    {"conversations", "openai", "item_delete", Billing::None},
    {"voices", "openai", "create", Billing::None},
    {"voices", "openai", "get", Billing::None},
    {"voices", "openai", "list", Billing::None},
    {"voices", "openai", "delete", Billing::None},
    {"voices", "openai", "consent_create", Billing::None},
    {"voices", "openai", "consent_get", Billing::None},
    {"voices", "openai", "consent_list", Billing::None},
    {"voices", "openai", "consent_update", Billing::None},
    {"voices", "openai", "consent_delete", Billing::None},
    {"responses_ws", "openai", "connect", Billing::Model}};

void endpoint_billing_builtin() {
  const auto policy = descriptor::builtin_policy();
  const auto expected = [&](const descriptor::EndpointFact& fact, std::string_view operation) -> const BuiltinBilling* {
    for (const auto& row : builtin_billing)
      if (row.endpoint == fact.endpoint && row.shape == fact.shape && row.operation == operation) return &row;
    return nullptr;
  };
  // Every operation the policy has a path for is in the table, with the value the policy states.
  std::size_t paths = 0;
  for (const auto& fact : policy->endpoints())
    for (const auto& [operation, path] : fact.paths) {
      const auto* row = expected(fact, operation);
      if (!row) throw std::runtime_error("no expected billing for " + fact.endpoint + " " + fact.shape + " " + operation);
      for (const auto& origin : fact.origins)
        if (policy->endpoint_billing(fact.endpoint, origin, operation) != row->billing)
          throw std::runtime_error("billing of " + fact.endpoint + " " + fact.shape + " " + operation + " at " + origin + " is " +
                                   std::string(to_string(policy->endpoint_billing(fact.endpoint, origin, operation))));
      ++paths;
    }
  // Every row names a fact of the policy, and the rows without a path (Google's upload steps) read as the table says.
  for (const auto& row : builtin_billing) {
    const auto fact = std::find_if(policy->endpoints().begin(), policy->endpoints().end(),
                                   [&](const auto& f) { return f.endpoint == row.endpoint && f.shape == row.shape; });
    CHECK(fact != policy->endpoints().end());
    CHECK(policy->endpoint_billing(row.endpoint, fact->origins.front(), row.operation) == row.billing);
  }
  CHECK(paths + 3 == std::size(builtin_billing));
  // Carried requests are priced under the batch tier; nothing else carries any.
  for (const auto& fact : policy->endpoints())
    for (const auto& origin : fact.origins)
      CHECK(policy->carried_tier(fact.endpoint, origin) == (fact.endpoint == "batches" ? "batch" : ""));
  // A policy written before the members states nothing about any operation.
  const auto older = load(policy_with_endpoints(facts_without_billing()));
  CHECK(older->endpoints().size() == policy->endpoints().size());
  for (const auto& row : builtin_billing)
    for (const auto& fact : older->endpoints())
      if (fact.endpoint == row.endpoint && fact.shape == row.shape)
        CHECK(older->endpoint_billing(row.endpoint, fact.origins.front(), row.operation) == Billing::Unstated && older->carried_tier(row.endpoint, fact.origins.front()).empty());
}

// The facts of one prepared endpoint call, checked against what it should report.
template <class Outcome>
void reports(const runtime::PreparedEndpoint<Outcome>& call, std::string_view endpoint, std::string_view operation, Billing billing,
             std::string_view model = {}) {
  const auto& prepared = call.prepared();
  const auto label = std::string(endpoint) + "/" + std::string(operation);
  if (!prepared.valid() || prepared.error())
    throw std::runtime_error(label + " did not prepare: " + (prepared.error() ? prepared.error()->safe_message + " / " + prepared.error()->reason : std::string("invalid")));
  const auto& facts = prepared.endpoint_facts();
  const auto* d = prepared.descriptor();
  if (facts.endpoint != endpoint || facts.operation != operation || facts.billing != billing || facts.model != model ||
      facts.family != d->family() || facts.origin != d->base_url() || facts.routed_gateway != descriptor::openrouter_gateway(*d) ||
      facts.carried_tier != (billing == Billing::Carried ? "batch" : "") || facts.quantities.empty() == (billing == Billing::Model) ||
      (billing != Billing::Carried && (!facts.carried.empty() || !facts.input_file.empty())))
    throw std::runtime_error(label + " reports " + facts.endpoint + "/" + facts.operation + " " + std::string(to_string(facts.billing)) +
                             " model '" + facts.model + "' at " + facts.origin);
}
std::shared_ptr<const json::Document> json_text(std::string_view value) {
  auto parsed = json::parse(json::quote(value));
  return std::make_shared<const json::Document>(std::move(std::get<json::Document>(parsed)));
}
decisions::Request decision(std::string model) {
  decisions::Request request{std::move(model), json_text("The checkout page charged me twice.")};
  request.questions.push_back({"is_bug", decisions::Kind::Predicate, json_text("Is the customer reporting a defect?")});
  return request;
}
std::shared_ptr<const std::string> bytes(std::size_t size) { return std::make_shared<const std::string>(std::string(size, 'x')); }
transcription::Request transcript(std::string model, bool translate = false) {
  transcription::Request request{std::move(model), Media::audio("audio/wav", std::make_shared<const std::string>("UklGRiQAAABXQVZFZm10IHN5bnRoZXRpYw=="))};
  request.translate = translate;
  return request;
}
batches::Batch batch_at(std::string_view origin, std::string_view shape, std::string id, std::string output_file = {}) {
  batches::Batch batch;
  batch.origin = std::string(origin);
  batch.shape = std::string(shape);
  batch.id = std::move(id);
  batch.output_file = std::move(output_file);
  return batch;
}

void endpoint_facts_of_prepared_calls() {
  auto direct = client_of(descriptor_of("openai.chat"));
  reports(direct.prepare(images::Request{"zz-image", "A flat icon of a fox"}), "images", "generate", Billing::Model, "zz-image");
  auto edit = images::Request{"zz-image", "The same fox, in blue"};
  edit.references.push_back(Media::file(MediaKind::Image, "file-abc"));
  reports(direct.prepare(edit), "images", "edit", Billing::Model, "zz-image");
  reports(direct.prepare(decision("zz-decider")), "decisions", "decide", Billing::Model, "zz-decider");
  reports(direct.prepare(embeddings::Request{"zz-embed", {{"a"}}}), "embeddings", "embed", Billing::Model, "zz-embed");
  reports(direct.prepare(moderation::Request{"zz-moderation", {{"a sentence"}}}), "moderation", "check", Billing::None, "zz-moderation");
  reports(direct.prepare(speech::Request{"zz-speech", "Hello there.", "alloy"}), "speech", "speak", Billing::Model, "zz-speech");
  reports(direct.prepare(transcript("zz-transcribe")), "transcription", "transcribe", Billing::Model, "zz-transcribe");
  reports(direct.prepare(transcript("zz-transcribe", true)), "transcription", "translate", Billing::Model, "zz-transcribe");
  reports(direct.prepare(files::Upload{{bytes(4)}, "note.txt", "text/plain", "user_data"}), "files", "upload", Billing::None);
  reports(direct.prepare(files::Get{"file-1"}), "files", "get", Billing::None);
  reports(direct.prepare(files::List{}), "files", "list", Billing::None);
  reports(direct.prepare(files::Delete{"file-1"}), "files", "delete", Billing::None);
  reports(direct.prepare(files::Download{"file-1"}), "files", "content", Billing::None);
  reports(direct.prepare(files::Start{"note.txt", "text/plain", 4, "user_data"}), "files", "start", Billing::None);
  files::Session uploads{std::string(openai), "openai", "upload_1", {}, 4};
  reports(direct.prepare(files::Part{uploads, {bytes(4)}}), "files", "part", Billing::None);
  auto whole = uploads; whole.sent = 4; whole.parts = {"part_1"};
  reports(direct.prepare(files::Complete{whole}), "files", "complete", Billing::None);
  reports(direct.prepare(files::Cancel{uploads}), "files", "cancel", Billing::None);
  reports(direct.prepare(batches::Submit{{}, "file-in", "/v1/responses"}), "batches", "submit", Billing::Carried);
  // An OpenAI submit names the file its requests are in; an inline one carries its requests.
  CHECK(direct.prepare(batches::Submit{{}, "file-in", "/v1/responses"}).prepared().endpoint_facts().input_file == "file-in" &&
        direct.prepare(batches::Submit{{}, "file-in", "/v1/responses"}).prepared().endpoint_facts().carried.empty());
  reports(direct.prepare(batches::Get{"batch_1"}), "batches", "get", Billing::None);
  reports(direct.prepare(batches::Cancel{"batch_1"}), "batches", "cancel", Billing::None);
  // An OpenAI batch's results are its output file.
  reports(direct.prepare(batches::Results{batch_at(openai, "openai", "batch_1", "file-out")}), "files", "content", Billing::None);
  reports(direct.prepare(videos::Request{"sora-2", "A fox in the snow."}), "videos", "submit", Billing::Model, "sora-2");
  reports(direct.prepare(videos::List{}), "videos", "list", Billing::None);
  reports(direct.prepare(videos::Delete{"video_1"}), "videos", "delete", Billing::None);
  reports(direct.prepare(videos::Remix{"video_1", "Make it brighter."}), "videos", "remix", Billing::Unpriced);
  reports(direct.prepare(realtime_translations::CreateClientSecret{}), "realtime_translations", "create_client_secret", Billing::None);
  reports(direct.prepare(conversations::Create{}), "conversations", "create", Billing::None);
  reports(direct.prepare(conversations::Get{"conv_1"}), "conversations", "get", Billing::None);
  reports(direct.prepare(conversations::Update{"conv_1", {{"k", "v"}}}), "conversations", "update", Billing::None);
  reports(direct.prepare(conversations::Delete{"conv_1"}), "conversations", "delete", Billing::None);
  {
    auto item_doc = json::parse(R"({"type":"message","role":"user","content":"hi"})");
    CHECK(std::holds_alternative<json::Document>(item_doc));
    auto item_ptr = std::make_shared<const json::Document>(std::move(std::get<json::Document>(item_doc)));
    reports(direct.prepare(conversations::CreateItems{"conv_1", {item_ptr}}), "conversations", "item_create", Billing::None);
  }
  reports(direct.prepare(conversations::GetItem{"conv_1", "item_1"}), "conversations", "item_get", Billing::None);
  reports(direct.prepare(conversations::ListItems{"conv_1"}), "conversations", "item_list", Billing::None);
  reports(direct.prepare(conversations::DeleteItem{"conv_1", "item_1"}), "conversations", "item_delete", Billing::None);
  {
    voices::Create vc;
    vc.mode = voices::Mode::Prompt;
    vc.name = "warm-narrator";
    vc.prompt = "A warm calm narrator.";
    reports(direct.prepare(vc), "voices", "create", Billing::None);
  }
  reports(direct.prepare(voices::Get{"voice_1"}), "voices", "get", Billing::None);
  reports(direct.prepare(voices::List{}), "voices", "list", Billing::None);
  reports(direct.prepare(voices::Delete{"voice_1"}), "voices", "delete", Billing::None);
  {
    voices::CreateConsent cc;
    cc.name = "speaker";
    cc.language = "en-US";
    cc.recording.bytes = bytes(4);
    cc.filename = "consent.mp3";
    cc.mime = "audio/mpeg";
    reports(direct.prepare(cc), "voices", "consent_create", Billing::None);
  }
  reports(direct.prepare(voices::GetConsent{"cons_1"}), "voices", "consent_get", Billing::None);
  reports(direct.prepare(voices::ListConsents{}), "voices", "consent_list", Billing::None);
  reports(direct.prepare(voices::UpdateConsent{"cons_1", "updated"}), "voices", "consent_update", Billing::None);
  reports(direct.prepare(voices::DeleteConsent{"cons_1"}), "voices", "consent_delete", Billing::None);
  auto responses = client_of(descriptor_of("openai.responses"));
  reports(responses.prepare(tokens::Count{responses::Request::simple("zz-count", "hi", 16)}), "tokens", "count", Billing::None, "zz-count");

  auto messages_api = client_of(descriptor_of("anthropic.messages"));
  reports(messages_api.prepare(files::Upload{{bytes(4)}, "note.txt", "text/plain"}), "files", "upload", Billing::None);
  reports(messages_api.prepare(files::Get{"file_1"}), "files", "get", Billing::None);
  reports(messages_api.prepare(files::List{}), "files", "list", Billing::None);
  reports(messages_api.prepare(files::Delete{"file_1"}), "files", "delete", Billing::None);
  reports(messages_api.prepare(files::Download{"file_1"}), "files", "content", Billing::None);
  reports(messages_api.prepare(batches::Submit{{{"a-1", messages::Request::simple("zz-messages", "Say: alpha", 16)}}}), "batches", "submit", Billing::Carried);
  {
    const auto submit = messages_api.prepare(batches::Submit{{{"a-1", messages::Request::simple("zz-messages", "Say: alpha", 16)}}});
    const auto& carried = submit.prepared().endpoint_facts().carried;
    CHECK(carried.size() == 1 && carried[0].custom_id == "a-1" && carried[0].model == "zz-messages" && carried[0].output_tokens == 16u &&
          carried[0].invocations == 1u && submit.prepared().endpoint_facts().input_file.empty());
  }
  reports(messages_api.prepare(batches::Get{"msgbatch_1"}), "batches", "get", Billing::None);
  reports(messages_api.prepare(batches::Cancel{"msgbatch_1"}), "batches", "cancel", Billing::None);
  reports(messages_api.prepare(batches::Delete{"msgbatch_1"}), "batches", "delete", Billing::None);
  // An Anthropic batch serves its results itself.
  reports(messages_api.prepare(batches::Results{batch_at(anthropic, "anthropic", "msgbatch_1")}), "batches", "results", Billing::None);
  reports(messages_api.prepare(tokens::Count{messages::Request::simple("zz-messages", "hi", 16)}), "tokens", "count", Billing::None, "zz-messages");

  auto generate_api = client_of(descriptor_of("google.generate"));
  reports(generate_api.prepare(embeddings::Request{"zz-embed", {{"a"}}}), "embeddings", "embed", Billing::Model, "zz-embed");
  reports(generate_api.prepare(files::Upload{{bytes(4)}, "note.txt", "text/plain"}), "files", "upload", Billing::None);
  reports(generate_api.prepare(files::Get{"files/abc"}), "files", "get", Billing::None);
  reports(generate_api.prepare(files::List{}), "files", "list", Billing::None);
  reports(generate_api.prepare(files::Delete{"files/abc"}), "files", "delete", Billing::None);
  reports(generate_api.prepare(files::Download{"files/abc"}), "files", "content", Billing::None);
  reports(generate_api.prepare(files::Start{"note.txt", "text/plain", 4}), "files", "start", Billing::None);
  // The steps of a resumable upload go to the session's URL; the policy's one value for files covers them.
  files::Session resumable{std::string(google), "google", {}, std::string(google) + "/upload/v1beta/files?upload_id=AB-cd_12&upload_protocol=resumable", 4};
  reports(generate_api.prepare(files::Part{resumable, {bytes(4)}}), "files", "part", Billing::None);
  reports(generate_api.prepare(files::Query{resumable}), "files", "query", Billing::None);
  reports(generate_api.prepare(files::Cancel{resumable}), "files", "cancel", Billing::None);
  reports(generate_api.prepare(batches::Submit{{{"g-1", gemini::Request::simple("zz-gemini", "Say: alpha")}}}), "batches", "submit", Billing::Carried);
  reports(generate_api.prepare(batches::Get{"batches/b1"}), "batches", "get", Billing::None);
  reports(generate_api.prepare(batches::Cancel{"batches/b1"}), "batches", "cancel", Billing::None);
  reports(generate_api.prepare(batches::Delete{"batches/b1"}), "batches", "delete", Billing::None);
  reports(generate_api.prepare(batches::Results{batch_at(google, "google", "batches/b1", "files/out")}), "files", "content", Billing::None);
  reports(generate_api.prepare(tokens::Count{gemini::Request::simple("zz-gemini", "hi", 16)}), "tokens", "count", Billing::None, "zz-gemini");
  reports(generate_api.prepare(tokens::GooglePrompt::simple("zz-gemini", "hi")), "tokens", "count", Billing::None, "zz-gemini");

  auto router = client_of(openrouter_chat());
  reports(router.prepare(images::Request{"vendor/zz-image", "A flat icon of a fox"}), "images", "generate", Billing::Model, "vendor/zz-image");
  reports(router.prepare(decision("vendor/zz-decider")), "decisions", "decide", Billing::Model, "vendor/zz-decider");
  reports(router.prepare(embeddings::Request{"vendor/zz-embed", {{"a"}}}), "embeddings", "embed", Billing::Model, "vendor/zz-embed");
  reports(router.prepare(rerank::Request{"vendor/zz-rank", "fox", {"a fox", "a dog"}}), "rerank", "rank", Billing::Model, "vendor/zz-rank");
  reports(router.prepare(speech::Request{"vendor/zz-speech", "Hello there.", "alloy"}), "speech", "speak", Billing::Model, "vendor/zz-speech");
  reports(router.prepare(transcript("vendor/zz-transcribe")), "transcription", "transcribe", Billing::Model, "vendor/zz-transcribe");
  reports(router.prepare(videos::Request{"vendor/zz-video", "A fox in the snow."}), "videos", "submit", Billing::Model, "vendor/zz-video");
  // A poll and a download reach the job's fact as their own operations; the codec that reads them stays the submit's.
  const jobs::Handle job{"videos", std::string(openrouter), "job-1", "vendor/zz-video"};
  const auto poll = router.prepare(jobs::Poll{job});
  reports(poll, "videos", "poll", Billing::None, "vendor/zz-video");
  CHECK(poll.prepared().endpoint() == "videos");
  reports(router.prepare(jobs::Download{job, 0}), "videos", "download", Billing::None, "vendor/zz-video");
  reports(router.prepare(generations::Get{"gen-1"}), "generations", "get", Billing::None);
  CHECK(router.prepare(generations::Get{"gen-1"}).prepared().endpoint_facts().routed_gateway);
  // A chat request, a call that did not prepare, and an empty handle report nothing.
  CHECK(prepared_ok(direct, chat_request("zz-model-1", 10)).endpoint_facts().endpoint.empty());
  const auto refused_call = direct.prepare(moderation::Request{"", {}});
  CHECK(refused_call.prepared().error() && refused_call.prepared().endpoint_facts().operation.empty() &&
        refused_call.prepared().endpoint_facts().billing == Billing::Unstated);
  CHECK(runtime::PreparedRequest{}.endpoint_facts().billing == Billing::Unstated);
}

template <class Outcome> pricing::WorstCase bound_of(const runtime::PreparedEndpoint<Outcome>& call) {
  return runtime::worst_case_cost(call.prepared(), *priced);
}
bool zero(const pricing::WorstCase& wc) {
  return wc.total && wc.total->nano_usd == 0 && wc.total->evidence == Evidence::Derived && wc.total->rounding == CostRounding::CeilingCatalogueProduct &&
         wc.unbounded.empty();
}

void worst_case_endpoint_calls() {
  // An operation the policy states the provider does not bill is bounded at zero, with no catalogue entry for its model.
  auto direct = client_of(descriptor_of("openai.chat"));
  CHECK(zero(bound_of(direct.prepare(moderation::Request{"zz-not-in-the-catalogue", {{"a sentence"}}}))));
  CHECK(zero(runtime::worst_case_cost(direct.prepare(moderation::Request{"zz-not-in-the-catalogue", {{"a sentence"}}}).prepared())));
  CHECK(zero(bound_of(direct.prepare(files::Get{"file-1"}))));
  auto responses = client_of(descriptor_of("openai.responses"));
  CHECK(zero(bound_of(responses.prepare(tokens::Count{responses::Request::simple("zz-not-in-the-catalogue", "hi", 16)}))));
  auto messages_api = client_of(descriptor_of("anthropic.messages"));
  CHECK(zero(bound_of(messages_api.prepare(tokens::Count{messages::Request::simple("zz-not-in-the-catalogue", "hi", 16)}))));
  CHECK(zero(bound_of(messages_api.prepare(batches::Results{batch_at(anthropic, "anthropic", "msgbatch_1")}))));
  auto generate_api = client_of(descriptor_of("google.generate"));
  CHECK(zero(bound_of(generate_api.prepare(tokens::Count{gemini::Request::simple("zz-not-in-the-catalogue", "hi", 16)}))));
  auto router = client_of(openrouter_chat());
  const jobs::Handle job{"videos", std::string(openrouter), "job-1", "vendor/zz-not-in-the-catalogue"};
  CHECK(zero(bound_of(router.prepare(jobs::Poll{job}))));
  CHECK(zero(bound_of(router.prepare(jobs::Download{job, 0}))));
  CHECK(zero(bound_of(router.prepare(generations::Get{"gen-1"}))));
  // An operation that bills its model is bounded by the quantities its request states, which these chat prices do not
  // cover (no image price, no output limit, no entry at a routing gateway); a batch that bills the requests it carries
  // keeps no bound.
  auto wc = bound_of(direct.prepare(images::Request{"zz-model-1", "A flat icon of a fox"}));
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::ModelPrice, "item:image[operation=generate]"));
  CHECK(has(bound_of(direct.prepare(decision("zz-model-1"))), pricing::UnboundedBy::OutputCap, "output"));
  CHECK(has(bound_of(router.prepare(videos::Request{"vendor/zz-video", "A fox in the snow."})), pricing::UnboundedBy::ModelPrice, "vendor/zz-video"));
  wc = bound_of(messages_api.prepare(batches::Submit{{{"a-1", messages::Request::simple("zz-model-1", "Say: alpha", 16)}}}));
  // A batch submit: its requests at the carried tier, which this catalogue prices nothing under.
  CHECK(!wc.total && wc.unbounded.size() == 1 && has(wc, pricing::UnboundedBy::TierPrice, "a-1:zz-model-1"));
  // A policy that does not state the billing: no total, and the reason names the endpoint and operation.
  const auto older = load(policy_with_endpoints(facts_without_billing()));
  auto unstated = client_of(descriptor_of("openai.chat", older));
  wc = bound_of(unstated.prepare(moderation::Request{"zz-not-in-the-catalogue", {{"a sentence"}}}));
  CHECK(!wc.total && wc.unbounded.size() == 1 &&
        detail_of(wc, pricing::UnboundedBy::Billing, "moderation/check") == "the policy does not state whether the provider bills the operation");
  CHECK(has(bound_of(unstated.prepare(files::Get{"file-1"})), pricing::UnboundedBy::Billing, "files/get"));
  auto unstated_router = client_of(openrouter_chat(older));
  CHECK(has(bound_of(unstated_router.prepare(jobs::Poll{job})), pricing::UnboundedBy::Billing, "videos/poll"));
  CHECK(pricing::to_string(pricing::UnboundedBy::Billing) == "Billing" && pricing::to_string(pricing::UnboundedBy::Quantity) == "Quantity");
}

// ---- usage ---------------------------------------------------------------------------------------------------

std::string show(const Usage& usage) {
  auto count = [](const std::optional<Count>& c) { return c ? std::to_string(c->value) + (c->evidence == Evidence::Derived ? "d" : "r") : std::string("-"); };
  std::string out = std::string(to_string(usage.stage)) + "/" + std::string(to_string(usage.quality)) + " in=" + count(usage.input_total) +
      " out=" + count(usage.output_total) + " total=" + count(usage.total) + " uncached=" + count(usage.input_uncached) +
      " read=" + count(usage.cache_read) + " write=" + count(usage.cache_write) + " reasoning=" + count(usage.reasoning);
  for (const auto& [name, value] : usage.extra) out += " " + name + "=" + count(value);
  for (const auto& conflict : usage.conflicts) out += " !" + conflict.counter + ":" + conflict.detail;
  out += " cost=" + std::string(to_string(usage.provider_cost.source));
  return out;
}
// The usage a whole response carries, read by the codec the way a call reads it.
std::variant<Usage, Error> usage_of_response(const descriptor::ValidatedDescriptor& d, const std::string& usage) {
  messages::Request request;
  request.model = "fixture-model";
  request.account_scope = "fixture-account";
  request.messages.push_back(Message{"", Role::User, {Text{"Hello"}}});
  auto encoded = messages::encode(d, request, false);
  const auto* ok = std::get_if<messages::EncodedRequest>(&encoded);
  if (!ok) throw std::runtime_error("fixture request did not encode");
  Accumulator accumulator;
  messages::Codec codec(d, messages::Mode::Buffered, accumulator, ok->context);
  codec.buffered(R"({"type":"message","id":"msg-1","role":"assistant","model":"fixture-model","content":[{"type":"text","text":"hi"}],"stop_reason":"end_turn","usage":)" + usage + "}", {});
  const auto& outcome = accumulator.outcome();
  if (const auto* completion = outcome ? std::get_if<Completion>(&*outcome) : nullptr) return completion->usage;
  return std::get<Failure>(*outcome).error;
}

void decoded_usage() {
  const auto d = descriptor_of("anthropic.messages");
  const std::string cases[] = {
      R"({"input_tokens":10,"cache_creation_input_tokens":2,"cache_read_input_tokens":5,"output_tokens":7,"server_tool_use":{"web_search_requests":1,"web_fetch_requests":0},"service_tier":"standard","cache_creation":{"ephemeral_5m_input_tokens":2,"ephemeral_1h_input_tokens":0}})",
      R"({"input_tokens":3,"output_tokens":9,"cache_read_input_tokens":null,"cache_creation_input_tokens":null,"output_tokens_details":{"thinking_tokens":4}})",
      R"({"input_tokens":5,"output_tokens":6,"cache_read_input_tokens":0,"cache_creation_input_tokens":0,"iterations":[{"type":"compaction","input_tokens":100,"output_tokens":20,"cache_read_input_tokens":0,"cache_creation_input_tokens":0},{"type":"message","input_tokens":5,"output_tokens":6}]})",
      R"({"input_tokens":1,"output_tokens":1,"cache_read_input_tokens":0,"cache_creation_input_tokens":4,"cache_creation":{"ephemeral_5m_input_tokens":1,"ephemeral_1h_input_tokens":1}})",
      R"({"input_tokens":0,"output_tokens":0})"};
  for (const auto& usage : cases) {
    const auto decoded = messages::decode_usage(d, usage);
    const auto response = usage_of_response(d, usage);
    const auto* a = std::get_if<Usage>(&decoded);
    const auto* b = std::get_if<Usage>(&response);
    CHECK(a && b);
    CHECK(show(*a) == show(*b));
    CHECK(a->stage == UsageStage::Final);
  }
  // The values a coding agent's result carries, read as the codec reads a response's.
  const auto first = std::get<Usage>(messages::decode_usage(d, cases[0]));
  CHECK(first.input_uncached && first.input_uncached->value == 10 && first.cache_read && first.cache_read->value == 5 &&
        first.cache_write && first.cache_write->value == 2);
  CHECK(first.input_total && first.input_total->value == 17 && first.input_total->evidence == Evidence::Derived);
  CHECK(first.output_total && first.output_total->value == 7 && first.total && first.total->value == 24);
  CHECK(first.extra.at("server_tool_use.web_search_requests").value == 1 && first.extra.at("cache_creation.ephemeral_5m_input_tokens").value == 2);
  CHECK(first.quality == UsageQuality::Consistent && first.conflicts.empty());
  const auto details = std::get<Usage>(messages::decode_usage(d, cases[1]));
  CHECK(details.reasoning && details.reasoning->value == 4 && !details.cache_read && !details.input_total);
  const auto contradicted = std::get<Usage>(messages::decode_usage(d, cases[3]));
  CHECK(contradicted.quality == UsageQuality::Inconsistent && !contradicted.conflicts.empty());
  // Anything the codec would refuse in a response is an Error here.
  auto refused = [&](std::string_view text, ErrorKind kind) {
    const auto decoded = messages::decode_usage(d, text);
    const auto* error = std::get_if<Error>(&decoded);
    return error && error->kind == kind;
  };
  CHECK(refused(R"({"input_tokens":1})", ErrorKind::ProtocolCorrupt));
  CHECK(refused(R"({"output_tokens":1})", ErrorKind::ProtocolCorrupt));
  CHECK(refused(R"({"input_tokens":-1,"output_tokens":1})", ErrorKind::ProtocolCorrupt));
  CHECK(refused(R"({"input_tokens":"1","output_tokens":1})", ErrorKind::ProtocolCorrupt));
  CHECK(refused(R"({"input_tokens":18446744073709551615,"output_tokens":1,"cache_read_input_tokens":1,"cache_creation_input_tokens":0})", ErrorKind::ProtocolCorrupt));
  CHECK(refused("[1]", ErrorKind::ProtocolCorrupt) && refused("{", ErrorKind::ProtocolCorrupt) && refused("", ErrorKind::ProtocolCorrupt));
  // The codec's refusals keep their reason codes, and a non-object has the one the codec gives a missing usage object.
  CHECK(std::get<Error>(messages::decode_usage(d, "[1]")).reason == "messages.usage.object_required");
  CHECK(std::get<Error>(messages::decode_usage(d, R"({"input_tokens":1})")).reason == "messages.usage.counters_missing");
  CHECK(refused(R"({"input_tokens":1,"output_tokens":1,"service_tier":7})", ErrorKind::ProtocolCorrupt));
  // Another family's descriptor is not asked.
  const auto chat = descriptor_of("openai.chat");
  const auto other = messages::decode_usage(chat, cases[4]);
  CHECK(std::holds_alternative<Error>(other) && std::get<Error>(other).kind == ErrorKind::Misuse &&
        std::get<Error>(other).reason == "messages.usage.wrong_family");
  // A descriptor that keeps its usage elsewhere is read there.
  auto moved = descriptor::load(R"({"descriptor_version":1,"revision":1,"id":"usage-path","family":"anthropic.messages","connection":{"base_url":"https://usage.example.test","paths":{"buffered":"/m","streaming":"/m"}},"bindings":{"model":"model","messages":"messages","stream":"stream","max_output_tokens":"max_tokens","usage":["metrics","tokens"]}})");
  if (const auto* error = std::get_if<descriptor::ConfigError>(&moved)) throw std::runtime_error("descriptor refused: " + error->pointer);
  const auto& relocated = std::get<descriptor::ValidatedDescriptor>(moved);
  CHECK(show(std::get<Usage>(messages::decode_usage(relocated, cases[0]))) == show(first));
}

// ---- route facts ----------------------------------------------------------------------------------------------

// A descriptor of `family` at `origin` with both paths, under `policy` (the built-in one when empty).
descriptor::LoadResult routed(std::string_view family, std::string_view origin, std::string_view buffered, std::string_view streaming,
                              descriptor::PolicySnapshot policy = {}) {
  const std::string source = "{\"descriptor_version\":1,\"revision\":1,\"id\":\"route-test\",\"family\":" + json::quote(family) +
      ",\"connection\":{\"base_url\":" + json::quote(origin) + ",\"paths\":{\"buffered\":" + json::quote(buffered) +
      ",\"streaming\":" + json::quote(streaming) + "}}}";
  return policy ? descriptor::load(source, std::move(policy)) : descriptor::load(source);
}
descriptor::ValidatedDescriptor admitted(const descriptor::LoadResult& result) {
  if (const auto* error = std::get_if<descriptor::ConfigError>(&result))
    throw std::runtime_error("descriptor refused at " + error->pointer + ": " + error->expected);
  return std::get<descriptor::ValidatedDescriptor>(result);
}
std::string refusal_pointer(const descriptor::LoadResult& result) {
  const auto* error = std::get_if<descriptor::ConfigError>(&result);
  return error ? error->pointer : std::string();
}
template <class Result> std::string wire_path(const Result& result) {
  if (const auto* error = std::get_if<Error>(&result)) throw std::runtime_error("encode refused: " + error->safe_message);
  return std::get<0>(result).path;
}
// The kind of a refusal; a result that is not one fails at the caller's line.
template <class Result> ErrorKind refusal_kind(const Result& result, std::source_location where = std::source_location::current()) {
  if (!std::holds_alternative<Error>(result)) throw std::runtime_error("line " + std::to_string(where.line()) + ": not refused");
  return std::get<Error>(result).kind;
}
constexpr std::string_view generate_fact = R"({"buffered":"/v1beta/models/{model}:generateContent","streaming":"/v1beta/models/{model}:streamGenerateContent?alt=sse"})";
constexpr std::string_view interactions_fact = R"({"buffered":"/v1beta/interactions","streaming":"/v1beta/interactions"})";

// A family's `routes` facts are refused at load where they are malformed, with a pointer to the member.
void route_facts_are_validated() {
  const auto text = policy_text();
  const auto chat = [&](std::string_view facts) { return edited(text, "openai.chat", "routes", facts); };
  const auto pair = [](std::string_view buffered, std::string_view streaming) {
    return "[{\"buffered\":" + json::quote(buffered) + ",\"streaming\":" + json::quote(streaming) + "}]";
  };
  // Well formed: a template with `{model}` in both paths and a query, scoped facts and one for every origin.
  CHECK(load_outcome(chat(pair("/v1/models/{model}:chat", "/v1/models/{model}:chat?alt=sse&x=1"))).empty());
  CHECK(load_outcome(chat(R"([{"origins":["https://llm.example.com","http://127.0.0.1:18080"],"buffered":"/a","streaming":"/a"},{"buffered":"/b","streaming":"/b"}])")).empty());
  CHECK(load_outcome(chat("[]")).empty());
  // A template that is not an origin-relative path.
  for (const auto* bad : {"v1/chat", "//evil.example/chat", "https://evil.example/chat", "/v1/../chat", "/v1/./chat", "/v1/%2e%2e/chat",
                          "/v1//chat", "/chat\\x", "/chat#frag", "/chat x", "", "/{models}", "/{model"})
    CHECK(refused(chat(pair(bad, "/chat")), "/routes/buffered"));
  CHECK(refused(chat(pair("/chat", "/" + std::string(2048, 'a'))), "/routes/streaming"));
  CHECK(refused(chat(R"([{"buffered":7,"streaming":"/chat"}])"), "/routes/buffered"));
  // `{model}` more than once, or in one template only.
  CHECK(refused(chat(pair("/v1/{model}/{model}", "/v1/{model}")), "/routes/buffered"));
  CHECK(refused(chat(pair("/v1/{model}{model}", "/v1/{model}")), "/routes/buffered"));
  CHECK(refused(chat(pair("/v1/{model}", "/v1/chat")), "/routes"));
  CHECK(refused(chat(pair("/v1/chat", "/v1/{model}")), "/routes"));
  // A query only at the end of a template, as name=value pairs, and never holding `{model}`.
  for (const auto* bad : {"/chat?", "/chat?alt", "/chat?=sse", "/chat?alt=", "/chat?alt=sse&", "/chat?a=b?c=d", "/chat?m={model}", "/chat?a=b#c", "/chat?a=%20"})
    CHECK(refused(chat(pair("/chat", bad)), "/routes/streaming"));
  // At most 16 facts.
  std::string many = "[";
  for (int i = 0; i < 17; ++i) many += std::string(i ? "," : "") + R"({"origins":["https://h)" + std::to_string(i) + R"(.example.com"],"buffered":"/a","streaming":"/a"})";
  CHECK(refused(chat(many + "]"), "/routes"));
  CHECK(refused(chat(R"({"buffered":"/a","streaming":"/a"})"), "/routes"));
  // Each origin in one fact, and one fact at most for every origin.
  CHECK(refused(chat(R"([{"origins":["https://llm.example.com"],"buffered":"/a","streaming":"/a"},{"origins":["https://llm.example.com"],"buffered":"/b","streaming":"/b"}])"), "/routes/origins"));
  CHECK(refused(chat(R"([{"origins":["https://llm.example.com","https://llm.example.com"],"buffered":"/a","streaming":"/a"}])"), "/routes/origins"));
  CHECK(refused(chat(R"([{"buffered":"/a","streaming":"/a"},{"buffered":"/b","streaming":"/b"}])"), "/routes"));
  CHECK(refused(chat(R"([{"origins":["https://llm.example.com/v1"],"buffered":"/a","streaming":"/a"}])"), "/routes/origins"));
  CHECK(refused(chat(R"([{"origins":[],"buffered":"/a","streaming":"/a"}])"), "/routes/origins"));
  // A fact has the two templates and may have origins; nothing else.
  CHECK(refused(chat(R"([{"buffered":"/a"}])"), "/routes"));
  CHECK(refused(chat(R"([{"buffered":"/a","streaming":"/a","method":"POST"}])"), "/routes"));
  // A Generate request carries its model in the path, so a Generate template names `{model}`.
  CHECK(refused(edited(text, "google.generate", "routes", pair("/v1beta/models/m:generateContent", "/v1beta/models/m:streamGenerateContent?alt=sse")), "/routes"));
}

// The embedded policy states where the Generate and Interactions paths are, and nothing for the other families.
void embedded_policy_states_the_routes() {
  auto parsed = json::parse(policy_text());
  const auto root = std::get<json::Document>(parsed).root();
  std::size_t seen = 0;
  for (auto entry : root.get("families").elements()) {
    const auto family = entry.get("family").as_string();
    const auto routes = entry.get("routes");
    if (family == "google.generate") CHECK(routes.valid() && json::equal(routes, std::get<json::Document>(json::parse("[" + std::string(generate_fact) + "]")).root()));
    else if (family == "google.interactions") CHECK(routes.valid() && json::equal(routes, std::get<json::Document>(json::parse("[" + std::string(interactions_fact) + "]")).root()));
    else CHECK(!routes.valid());
    ++seen;
  }
  CHECK(seen == std::size(families));
}

// A policy written before `routes` routes every descriptor as the built-in policy does: it takes the embedded facts
// of each family, and its content digest covers them.
void older_policies_keep_the_routes() {
  const auto builtin = descriptor::builtin_policy();
  const auto older = load(edited(policy_text(), "", "routes", ""));
  CHECK(older->identity_hex() == builtin->identity_hex());
  CHECK(older->content_digest_hex() != builtin->content_digest_hex());
  namespace presets = descriptor::presets;
  presets::PresetOptions options;
  options.policy = older;
  // A literal Generate route still knows where its model is, and serves it only.
  const auto literal = admitted(presets::try_google_generate("gemini-2.5-flash", options));
  CHECK(!literal.model_routed());
  CHECK(wire_path(gemini::encode(literal, gemini::Request::simple("gemini-2.5-flash", "hi", 64), false)) == "/v1beta/models/gemini-2.5-flash:generateContent");
  CHECK(wire_path(gemini::encode(literal, gemini::Request::simple("gemini-2.5-flash", "hi", 64), true)) == "/v1beta/models/gemini-2.5-flash:streamGenerateContent?alt=sse");
  CHECK(refusal_kind(gemini::encode(literal, gemini::Request::simple("gemini-3-flash", "hi", 64), false)) == ErrorKind::InvalidConfig);
  const auto any = admitted(presets::try_google_generate(options));
  CHECK(any.model_routed());
  CHECK(wire_path(gemini::encode(any, gemini::Request::simple("gemini-3-flash", "hi", 64), false)) == "/v1beta/models/gemini-3-flash:generateContent");
  // The Generate shape is still the only one at an origin, and Interactions keeps its one path.
  CHECK(refusal_pointer(routed("google.generate", "https://llm.example.com", "/v1/models/{model}:generateContent", "/v1/models/{model}:streamGenerateContent?alt=sse", older)) ==
        "/connection/paths/buffered");
  const auto interactions = admitted(presets::try_google_interactions(options));
  CHECK(wire_path(interactions::encode(interactions, interactions::Request::simple("fixture-model", "hi", 64), false)) == "/v1beta/interactions");
  const auto elsewhere = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v2/interactions", "/v2/interactions", older));
  CHECK(refusal_kind(interactions::encode(elsewhere, interactions::Request::simple("fixture-model", "hi", 64), false)) == ErrorKind::InvalidConfig);
}

// A custom policy can route Interactions elsewhere at an origin it names; at the other origins the embedded path
// stays the only one the encoder sends to.
void interactions_route_from_policy() {
  const auto policy = load(edited(policy_text(), "google.interactions", "routes",
      std::string(R"([{"origins":["http://127.0.0.1:18080"],"buffered":"/v2/interactions","streaming":"/v2/interactions"},)") + std::string(interactions_fact) + "]"));
  const auto d = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v2/interactions", "/v2/interactions", policy));
  const auto request = interactions::Request::simple("fixture-model", "hi", 64);
  for (const bool streaming : {false, true}) {
    const auto encoded = interactions::encode(d, request, streaming);
    CHECK(wire_path(encoded) == "/v2/interactions" && std::get<interactions::EncodedRequest>(encoded).method == "POST");
  }
  auto get = request;
  get.messages.clear(); get.lifecycle = interactions::Lifecycle::Get; get.interaction_id = "abc";
  CHECK(wire_path(interactions::encode(d, get, false)) == "/v2/interactions/abc");
  get.lifecycle = interactions::Lifecycle::Cancel;
  CHECK(wire_path(interactions::encode(d, get, false)) == "/v2/interactions/abc/cancel");
  // At that origin the embedded path is not the policy's any more; elsewhere it is, and the new one is not.
  const auto old_path = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v1beta/interactions", "/v1beta/interactions", policy));
  CHECK(refusal_kind(interactions::encode(old_path, request, false)) == ErrorKind::InvalidConfig);
  const auto google = admitted(routed("google.interactions", "https://generativelanguage.googleapis.com", "/v1beta/interactions", "/v1beta/interactions", policy));
  CHECK(wire_path(interactions::encode(google, request, false)) == "/v1beta/interactions");
  const auto moved = admitted(routed("google.interactions", "https://generativelanguage.googleapis.com", "/v2/interactions", "/v2/interactions", policy));
  CHECK(refusal_kind(interactions::encode(moved, request, false)) == ErrorKind::InvalidConfig);
}

// A Generate route fact scoped to an origin replaces the embedded shape there: a Vertex-like path with `{model}`
// serves every model, and the same path with one model serves that model only.
void generate_route_at_a_pinned_origin() {
  const std::string root = "/v1/projects/p/locations/l/publishers/google/models/";
  const auto policy = load(edited(policy_text(), "google.generate", "routes",
      R"([{"origins":["https://llm.example.com"],"buffered":")" + root + R"({model}:generateContent","streaming":")" + root +
      R"({model}:streamGenerateContent?alt=sse"},)" + std::string(generate_fact) + "]"));
  const auto any = admitted(routed("google.generate", "https://llm.example.com", root + "{model}:generateContent", root + "{model}:streamGenerateContent?alt=sse", policy));
  CHECK(any.model_routed());
  CHECK(wire_path(gemini::encode(any, gemini::Request::simple("gemini-x", "hi", 64), false)) == root + "gemini-x:generateContent");
  CHECK(wire_path(gemini::encode(any, gemini::Request::simple("gemini-x", "hi", 64), true)) == root + "gemini-x:streamGenerateContent?alt=sse");
  const auto one = admitted(routed("google.generate", "https://llm.example.com", root + "gemini-x:generateContent", root + "gemini-x:streamGenerateContent?alt=sse", policy));
  CHECK(!one.model_routed());
  CHECK(wire_path(gemini::encode(one, gemini::Request::simple("gemini-x", "hi", 64), true)) == root + "gemini-x:streamGenerateContent?alt=sse");
  // A literal route still refuses another model.
  CHECK(refusal_kind(gemini::encode(one, gemini::Request::simple("gemini-y", "hi", 64), false)) == ErrorKind::InvalidConfig);
  // Both paths name the same model, in the fact's shape.
  CHECK(refusal_pointer(routed("google.generate", "https://llm.example.com", root + "gemini-x:generateContent", root + "gemini-y:streamGenerateContent?alt=sse", policy)) ==
        "/connection/paths/streaming");
  CHECK(refusal_pointer(routed("google.generate", "https://llm.example.com", "/v1beta/models/gemini-x:generateContent",
                               "/v1beta/models/gemini-x:streamGenerateContent?alt=sse", policy)) == "/connection/paths/buffered");
  // At the other origins the embedded shape stays.
  CHECK(!admitted(routed("google.generate", "https://generativelanguage.googleapis.com", "/v1beta/models/gemini-x:generateContent",
                         "/v1beta/models/gemini-x:streamGenerateContent?alt=sse", policy)).model_routed());
  CHECK(refusal_pointer(routed("google.generate", "https://generativelanguage.googleapis.com", root + "{model}:generateContent",
                               root + "{model}:streamGenerateContent?alt=sse", policy)) == "/connection/paths/buffered");
  // Where no fact applies, any `{model}` pair serves every model, and a literal Generate pair has no place for its
  // model, so it is refused.
  const auto scoped = load(edited(policy_text(), "google.generate", "routes",
      R"([{"origins":["https://llm.example.com"],"buffered":")" + root + R"({model}:generateContent","streaming":")" + root + R"({model}:streamGenerateContent?alt=sse"}])"));
  CHECK(admitted(routed("google.generate", "https://other.example.com", "/g/{model}:generateContent", "/g/{model}:streamGenerateContent", scoped)).model_routed());
  CHECK(refusal_pointer(routed("google.generate", "https://other.example.com", "/v1beta/models/m:generateContent",
                               "/v1beta/models/m:streamGenerateContent", scoped)) == "/connection/paths/buffered");
  // A query is the fact's alone: where no fact applies, a path has none.
  CHECK(refusal_pointer(routed("google.generate", "https://other.example.com", "/g/{model}:generateContent", "/g/{model}:streamGenerateContent?alt=sse", scoped)) ==
        "/connection/paths/streaming");
}

// `{model}` in the paths of Chat, Messages and Responses: the request's model fills it, in both modes.
void placeholder_in_every_family() {
  const auto chat = admitted(routed("openai.chat", "http://127.0.0.1:18080", "/v1/models/{model}/chat", "/v1/models/{model}/chat:stream"));
  CHECK(chat.model_routed());
  CHECK(wire_path(chat::encode(chat, chat::Request::simple("gpt-x", "hi", 64), false)) == "/v1/models/gpt-x/chat");
  CHECK(wire_path(chat::encode(chat, chat::Request::simple("gpt-x", "hi", 64), true)) == "/v1/models/gpt-x/chat:stream");
  const auto messages = admitted(routed("anthropic.messages", "http://127.0.0.1:18080", "/v1/models/{model}:rawPredict", "/v1/models/{model}:streamRawPredict"));
  CHECK(messages.model_routed());
  CHECK(wire_path(messages::encode(messages, messages::Request::simple("claude-x", "hi", 64), false)) == "/v1/models/claude-x:rawPredict");
  CHECK(wire_path(messages::encode(messages, messages::Request::simple("claude-x", "hi", 64), true)) == "/v1/models/claude-x:streamRawPredict");
  const auto responses = admitted(routed("openai.responses", "http://127.0.0.1:18080", "/{model}/responses", "/{model}/responses"));
  CHECK(responses.model_routed());
  CHECK(wire_path(responses::encode(responses, responses::Request::simple("gpt-y", "hi", 64), true)) == "/gpt-y/responses");
  // A path without `{model}` is sent as it is, whatever the model.
  const auto plain = admitted(routed("openai.chat", "http://127.0.0.1:18080", "/v1/chat/completions", "/v1/chat/completions"));
  CHECK(!plain.model_routed() && wire_path(chat::encode(plain, chat::Request::simple("a/b", "hi", 64), false)) == "/v1/chat/completions");
}

// A host reads the route facts and a descriptor's route instead of keeping its own table of paths.
void route_queries() {
  const auto builtin = descriptor::builtin_policy();
  for (const auto family : {"openai.chat", "anthropic.messages", "openai.responses", "no.such.family"}) {
    CHECK(builtin->routes(family).empty());
    CHECK(builtin->route(family, "https://api.openai.com") == nullptr);
  }
  const auto& generate = builtin->routes("google.generate");
  CHECK(generate.size() == 1 && generate[0].origins.empty() && generate[0].buffered == "/v1beta/models/{model}:generateContent" &&
        generate[0].streaming == "/v1beta/models/{model}:streamGenerateContent?alt=sse");
  CHECK(builtin->route("google.generate", "https://llm.example.com") == &generate[0]);
  const auto& interactions = builtin->routes("google.interactions");
  CHECK(interactions.size() == 1 && interactions[0].buffered == "/v1beta/interactions" && interactions[0].streaming == "/v1beta/interactions");
  // A policy without the facts answers with the embedded ones.
  const auto older = load(edited(policy_text(), "", "routes", ""));
  CHECK(older->routes("google.generate").size() == 1 && older->routes("google.generate")[0].buffered == generate[0].buffered);
  CHECK(older->routes("google.interactions").size() == 1 && older->routes("openai.chat").empty());
  // The fact that lists an origin applies there, the one without origins elsewhere.
  const auto scoped = load(edited(policy_text(), "google.interactions", "routes",
      std::string(R"([{"origins":["http://127.0.0.1:18080","https://llm.example.com"],"buffered":"/v2/interactions","streaming":"/v2/interactions"},)") +
      std::string(interactions_fact) + "]"));
  CHECK(scoped->route("google.interactions", "https://llm.example.com")->buffered == "/v2/interactions");
  CHECK(scoped->route("google.interactions", "https://llm.example.com/")->buffered == "/v1beta/interactions");
  CHECK(scoped->route("google.interactions", "https://generativelanguage.googleapis.com")->buffered == "/v1beta/interactions");
  CHECK(scoped->identity_hex() == builtin->identity_hex());
  // The model a literal route names, read from its paths; none on a model-routed descriptor or a route without one.
  namespace presets = descriptor::presets;
  const auto literal = presets::google_generate("gemini-2.5-flash");
  CHECK(!literal.model_routed() && literal.route_model() == "gemini-2.5-flash");
  const auto copy = literal;
  CHECK(copy.route_model() == "gemini-2.5-flash");
  CHECK(presets::google_generate().route_model().empty() && presets::google_interactions().route_model().empty());
  CHECK(presets::openai_chat().route_model().empty() && !presets::openai_chat().model_routed());
  CHECK(descriptor::route_admitted(presets::google_interactions()) && descriptor::route_admitted(presets::openai_chat()));
  CHECK(!descriptor::route_admitted(admitted(routed("google.interactions", "https://llm.example.com", "/v2/interactions", "/v2/interactions"))));
  // A name with `..` is a literal route's model as before, and is sent there, but never takes the place of `{model}`.
  const auto dotted = presets::google_generate("a..b");
  CHECK(dotted.route_model() == "a..b");
  CHECK(wire_path(gemini::encode(dotted, gemini::Request::simple("a..b", "hi", 64), false)) == "/v1beta/models/a..b:generateContent");
  CHECK(descriptor::route_model_name("a..b") && !descriptor::route_model_substitute("a..b"));
  CHECK(descriptor::route_model_name(".") && !descriptor::route_model_substitute(".") && descriptor::route_model_substitute("a.b"));
  for (const auto* name : {"", "a/b", "a@b", "a~b", "a:b", "{model}", "a b"}) CHECK(!descriptor::route_model_name(name) && !descriptor::route_model_substitute(name));
  // The path checks a host can run before it writes a descriptor or a policy.
  CHECK(descriptor::valid_path("/v1/models/m:chat") && descriptor::valid_path("/"));
  for (const auto* path : {"/v1/{model}", "/v1?x=1", "v1", "//h/v1", "/v1/../x", "/v1/%2e"}) CHECK(!descriptor::valid_path(path));
  CHECK(descriptor::valid_route_template("/v1/{model}:x?alt=sse&a=b") && descriptor::valid_route_template("/v1/x"));
  for (const auto* path : {"/v1/{model}/{model}", "/v1?m={model}", "/v1?alt", "/v1#x", "/v1/{models}"}) CHECK(!descriptor::valid_route_template(path));
}

// The path of an operation on a stored interaction is the route's path with `/<id>` (and `/cancel`) after it and
// the route's query, if any, after that.
interactions::Request lifecycle(interactions::Lifecycle operation, std::string id = "abc") {
  auto request = interactions::Request::simple("fixture-model", "hi", 64);
  request.messages.clear();
  request.lifecycle = operation;
  request.interaction_id = std::move(id);
  return request;
}
void interaction_lifecycle_routes() {
  using interactions::Lifecycle;
  const auto expect = [](const descriptor::ValidatedDescriptor& d, std::string_view create, std::string_view one, std::string_view cancel) {
    CHECK(wire_path(interactions::encode(d, interactions::Request::simple("fixture-model", "hi", 64), false)) == create);
    const auto get = interactions::encode(d, lifecycle(Lifecycle::Get), false);
    CHECK(wire_path(get) == one && std::get<interactions::EncodedRequest>(get).method == "GET");
    const auto remove = interactions::encode(d, lifecycle(Lifecycle::Delete), false);
    CHECK(wire_path(remove) == one && std::get<interactions::EncodedRequest>(remove).method == "DELETE");
    const auto stop = interactions::encode(d, lifecycle(Lifecycle::Cancel), false);
    CHECK(wire_path(stop) == cancel && std::get<interactions::EncodedRequest>(stop).method == "POST");
  };
  // The embedded route, as before.
  expect(descriptor::presets::google_interactions(), "/v1beta/interactions", "/v1beta/interactions/abc", "/v1beta/interactions/abc/cancel");
  // A route with a query keeps it at the end.
  const auto queried = load(edited(policy_text(), "google.interactions", "routes",
      std::string(R"([{"origins":["http://127.0.0.1:18080"],"buffered":"/v2/interactions?v=1&x=y","streaming":"/v2/interactions?v=1&x=y"},)") +
      std::string(interactions_fact) + "]"));
  expect(admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v2/interactions?v=1&x=y", "/v2/interactions?v=1&x=y", queried)),
         "/v2/interactions?v=1&x=y", "/v2/interactions/abc?v=1&x=y", "/v2/interactions/abc/cancel?v=1&x=y");
  // A model-routed route, with and without a query.
  const auto routed_query = load(edited(policy_text(), "google.interactions", "routes",
      std::string(R"([{"origins":["http://127.0.0.1:18080"],"buffered":"/v2/{model}/interactions?v=1","streaming":"/v2/{model}/interactions?v=1"},)") +
      std::string(interactions_fact) + "]"));
  expect(admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v2/{model}/interactions?v=1", "/v2/{model}/interactions?v=1", routed_query)),
         "/v2/fixture-model/interactions?v=1", "/v2/fixture-model/interactions/abc?v=1", "/v2/fixture-model/interactions/abc/cancel?v=1");
  const auto unpinned = load(edited(policy_text(), "google.interactions", "routes", "[]"));
  expect(admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v1/{model}/interactions", "/v1/{model}/interactions", unpinned)),
         "/v1/fixture-model/interactions", "/v1/fixture-model/interactions/abc", "/v1/fixture-model/interactions/abc/cancel");
}

// An interaction id is one path segment: `.`, `..` and an id that holds `..` are refused before anything is sent.
void interaction_ids_keep_the_path() {
  using interactions::Lifecycle;
  const auto d = descriptor::presets::google_interactions();
  for (const auto operation : {Lifecycle::Get, Lifecycle::Delete, Lifecycle::Cancel}) {
    for (const auto* id : {".", "..", "a..b", "..a", "a..", "../x", "a/b", "a?b", "a#b", "a%2e", ""})
      CHECK(refusal_kind(interactions::encode(d, lifecycle(operation, id), false)) == ErrorKind::InvalidRequest);
    for (const auto* id : {"abc", "a.b", "v1_ChdpbnRlcmFjdGlvbg=", ".a", "a."})
      CHECK(wire_path(interactions::encode(d, lifecycle(operation, id), false)).starts_with(std::string("/v1beta/interactions/") + id));
  }
}

// A literal route names its model in every family: where the origin's route fact has `{model}`, a descriptor whose
// paths carry one model serves requests for that model only. Where no such fact applies, a path names no model and
// the descriptor takes any.
void literal_routes_name_their_model() {
  const std::string loopback = "http://127.0.0.1:18080";
  const auto policy_for = [&](std::string_view family, std::string_view buffered, std::string_view streaming) {
    return load(edited(policy_text(), family, "routes", R"([{"origins":[")" + loopback + R"("],"buffered":)" + json::quote(buffered) +
                                                          ",\"streaming\":" + json::quote(streaming) + "}]"));
  };
  const auto chat = admitted(routed("openai.chat", loopback, "/v1/models/gpt-a/chat", "/v1/models/gpt-a/chat",
                                    policy_for("openai.chat", "/v1/models/{model}/chat", "/v1/models/{model}/chat")));
  CHECK(chat.route_model() == "gpt-a" && !chat.model_routed());
  CHECK(wire_path(chat::encode(chat, chat::Request::simple("gpt-a", "hi", 64), false)) == "/v1/models/gpt-a/chat");
  CHECK(refusal_kind(chat::encode(chat, chat::Request::simple("gpt-b", "hi", 64), false)) == ErrorKind::InvalidConfig);
  const auto messages = admitted(routed("anthropic.messages", loopback, "/v1/models/claude-a:rawPredict", "/v1/models/claude-a:streamRawPredict",
                                        policy_for("anthropic.messages", "/v1/models/{model}:rawPredict", "/v1/models/{model}:streamRawPredict")));
  CHECK(wire_path(messages::encode(messages, messages::Request::simple("claude-a", "hi", 64), true)) == "/v1/models/claude-a:streamRawPredict");
  CHECK(refusal_kind(messages::encode(messages, messages::Request::simple("claude-b", "hi", 64), true)) == ErrorKind::InvalidConfig);
  const auto responses = admitted(routed("openai.responses", loopback, "/v1/gpt-a/responses", "/v1/gpt-a/responses",
                                         policy_for("openai.responses", "/v1/{model}/responses", "/v1/{model}/responses")));
  CHECK(wire_path(responses::encode(responses, responses::Request::simple("gpt-a", "hi", 64), false)) == "/v1/gpt-a/responses");
  CHECK(refusal_kind(responses::encode(responses, responses::Request::simple("gpt-b", "hi", 64), false)) == ErrorKind::InvalidConfig);
  const auto interactions = admitted(routed("google.interactions", loopback, "/v2/gem-a/interactions", "/v2/gem-a/interactions",
                                            policy_for("google.interactions", "/v2/{model}/interactions", "/v2/{model}/interactions")));
  CHECK(wire_path(interactions::encode(interactions, interactions::Request::simple("gem-a", "hi", 64), false)) == "/v2/gem-a/interactions");
  CHECK(refusal_kind(interactions::encode(interactions, interactions::Request::simple("gem-b", "hi", 64), false)) == ErrorKind::InvalidConfig);
  // The refusal is one check every family shares, and Generate keeps its own.
  const auto refused = std::get<Error>(chat::encode(chat, chat::Request::simple("gpt-b", "hi", 64), false));
  const auto refused_text = refused.safe_message;
  CHECK(listed(reason::shared_request::all, refused_text, refused.reason));
  CHECK(std::get<Error>(responses::encode(responses, responses::Request::simple("gpt-b", "hi", 64), false)).safe_message == refused_text);
  // Without a `{model}` fact at the origin a path names no model: the presets and a literal loopback path take any.
  namespace presets = descriptor::presets;
  for (const auto& d : {presets::openai_chat(), presets::openrouter_chat(), presets::loopback_chat(),
                        admitted(routed("openai.chat", loopback, "/v1/models/gpt-a/chat", "/v1/models/gpt-a/chat"))})
    for (const auto* model : {"model-a", "model-b"}) CHECK(std::holds_alternative<chat::EncodedRequest>(chat::encode(d, chat::Request::simple(model, "hi", 64), false)));
  for (const auto& d : {presets::openai_responses(), presets::openrouter_responses()})
    for (const auto* model : {"model-a", "model-b"}) CHECK(std::holds_alternative<responses::EncodedRequest>(responses::encode(d, responses::Request::simple(model, "hi", 64), false)));
  for (const auto& d : {presets::anthropic_messages(), presets::openrouter_messages()})
    for (const auto* model : {"model-a", "model-b"}) CHECK(std::holds_alternative<messages::EncodedRequest>(messages::encode(d, messages::Request::simple(model, "hi", 64), false)));
  for (const auto* model : {"model-a", "model-b"})
    CHECK(std::holds_alternative<interactions::EncodedRequest>(interactions::encode(presets::google_interactions(), interactions::Request::simple(model, "hi", 64), false)));
}

// A path is at most 2048 bytes, with the request's model in it too; and a route template leaves room for the model
// the policy's own admission check puts in its place.
void route_lengths() {
  const auto chat = admitted(routed("openai.chat", "http://127.0.0.1:18080", "/v1/models/{model}/chat", "/v1/models/{model}/chat"));
  const std::string fits(2048 - std::string("/v1/models//chat").size(), 'm');
  for (const bool streaming : {false, true}) {
    CHECK(wire_path(chat::encode(chat, chat::Request::simple(fits, "hi", 64), streaming)).size() == 2048);
    CHECK(refusal_kind(chat::encode(chat, chat::Request::simple(fits + "m", "hi", 64), streaming)) == ErrorKind::InvalidRequest);
  }
  const auto messages = admitted(routed("anthropic.messages", "http://127.0.0.1:18080", "/{model}", "/{model}:stream"));
  CHECK(refusal_kind(messages::encode(messages, messages::Request::simple(std::string(2041, 'm'), "hi", 64), false)) == ErrorKind::InvalidRequest);
  CHECK(wire_path(messages::encode(messages, messages::Request::simple(std::string(2040, 'm'), "hi", 64), false)).size() == 2041);
  const auto template_of = [](std::size_t size) { return "/" + std::string(size - 1 - std::string("{model}").size(), 'a') + "{model}"; };
  const auto chat_routes = [&](const std::string& buffered, const std::string& streaming) {
    return edited(policy_text(), "openai.chat", "routes", "[{\"buffered\":" + json::quote(buffered) + ",\"streaming\":" + json::quote(streaming) + "}]");
  };
  // policy-admission is 16 bytes: a template of 2039 bytes fills to 2048.
  CHECK(load_outcome(chat_routes(template_of(2039), template_of(2039))).empty());
  CHECK(load_outcome(chat_routes(template_of(2040), template_of(2039))).starts_with("/routes/buffered "));
  CHECK(load_outcome(chat_routes(template_of(2039), template_of(2048))).starts_with("/routes/streaming "));
}

// resolved_path checks the model it puts in place of `{model}` itself: a name the shared check refuses, or a path
// that would grow past 2048 bytes, gives an empty path. The encoders refuse such a request first, with the route's
// reason, so an empty path is never sent. A path without `{model}` is returned for any model, as before.
void resolved_paths_are_checked() {
  const auto chat = admitted(routed("openai.chat", "http://127.0.0.1:18080", "/v1/models/{model}/chat", "/v1/models/{model}/chat"));
  const auto messages = admitted(routed("anthropic.messages", "http://127.0.0.1:18080", "/v1/models/{model}:rawPredict", "/v1/models/{model}:streamRawPredict"));
  const std::string route_text = "model name cannot take the place of {model} in the descriptor's paths";
  for (const auto& model : std::vector<std::string>{"..", ".", "a..b", "a/b", "a?x", "a#x", "", "{model}", std::string(2048, 'm')}) {
    for (const bool streaming : {false, true}) {
      CHECK(chat.resolved_path(streaming, model).empty() && messages.resolved_path(streaming, model).empty());
      if (model.empty()) continue;
      const auto chat_refusal = chat::encode(chat, chat::Request::simple(model, "hi", 64), streaming);
      CHECK(refusal_kind(chat_refusal) == ErrorKind::InvalidRequest && std::get<Error>(chat_refusal).safe_message == route_text);
      CHECK(std::get<Error>(chat_refusal).reason == "request.route.model_name");
      const auto messages_refusal = messages::encode(messages, messages::Request::simple(model, "hi", 64), streaming);
      CHECK(refusal_kind(messages_refusal) == ErrorKind::InvalidRequest && std::get<Error>(messages_refusal).safe_message == route_text);
      CHECK(std::get<Error>(messages_refusal).reason == "request.route.model_name");
    }
  }
  CHECK(listed(reason::shared_request::all, route_text, "request.route.model_name"));
  CHECK(messages.resolved_path(true, "claude-x") == "/v1/models/claude-x:streamRawPredict");
  // A descriptor that is not model-routed returns its own path, whatever the model.
  const auto plain = descriptor::presets::openai_chat();
  for (const auto* model : {"..", "a/b", "a?x", "", "gpt-x"})
    for (const bool streaming : {false, true}) CHECK(plain.resolved_path(streaming, model) == "/v1/chat/completions");
  const auto literal = descriptor::presets::google_generate("gemini-2.5-flash");
  CHECK(literal.resolved_path(true, "a/b") == "/v1beta/models/gemini-2.5-flash:streamGenerateContent?alt=sse");
}

// A model goes into an endpoint path through the same check as into a descriptor's path (descriptor::model_path): a
// name that cannot take the place of `{model}` is refused before anything is sent.
void endpoint_model_paths() {
  namespace presets = descriptor::presets;
  const std::vector<std::string> hostile{".", "..", "a..b", "a/b", "a?x", "a#x", ""};
  // Token counting and embeddings at OpenAI, under a policy that puts the model in their paths.
  const auto policy = load(replaced(replaced(policy_text(), R"("paths":{"count":"/v1/responses/input_tokens"})", R"("paths":{"count":"/v1/models/{model}/input_tokens"})"),
                                    R"("paths":{"embed":"/v1/embeddings"})", R"("paths":{"embed":"/v1/models/{model}/embeddings"})"));
  presets::PresetOptions options;
  options.policy = policy;
  const auto responses_api = presets::openai_responses(options);
  const auto chat_api = presets::openai_chat(options);
  CHECK(wire_path(tokens::encode(responses_api, tokens::Count{responses::Request::simple("gpt-x", "hi", 16)})) == "/v1/models/gpt-x/input_tokens");
  CHECK(wire_path(embeddings::encode(chat_api, embeddings::Request{"emb-x", {{"a"}}})) == "/v1/models/emb-x/embeddings");
  for (const auto& model : hostile) {
    CHECK(refusal_kind(tokens::encode(responses_api, tokens::Count{responses::Request::simple(model, "hi", 16)})) == ErrorKind::InvalidRequest);
    CHECK(refusal_kind(embeddings::encode(chat_api, embeddings::Request{model, {{"a"}}})) == ErrorKind::InvalidRequest);
  }
  const auto tokens_refusal = std::get<Error>(tokens::encode(responses_api, tokens::Count{responses::Request::simple("a..b", "hi", 16)}));
  CHECK(listed(reason::tokens_request::all, tokens_refusal.safe_message, "request.tokens.model_path"));
  CHECK(tokens_refusal.reason == "request.tokens.model_path");
  CHECK(std::get<Error>(embeddings::encode(chat_api, embeddings::Request{"a..b", {{"a"}}})).reason == "request.embeddings.model_path");
  // Google names the model in the path of each: the built-in paths take a model and refuse the same names. A literal
  // Generate route may name `.`, `..` or `a..b` itself, so such a model reaches the endpoint's own path.
  const auto any = presets::google_generate();
  CHECK(wire_path(tokens::encode(any, tokens::Count{gemini::Request::simple("gemini-x", "hi", 16)})) == "/v1beta/models/gemini-x:countTokens");
  CHECK(wire_path(embeddings::encode(any, embeddings::Request{"gemini-embedding-x", {{"a"}}})) == "/v1beta/models/gemini-embedding-x:batchEmbedContents");
  CHECK(wire_path(batches::encode(any, batches::Submit{{{"g-1", gemini::Request::simple("gemini-x", "hi")}}})) == "/v1beta/models/gemini-x:batchGenerateContent");
  for (const auto& model : hostile) {
    const bool literal = model == "." || model == ".." || model == "a..b";
    const auto d = literal ? presets::google_generate(model) : any;
    CHECK(refusal_kind(tokens::encode(d, tokens::Count{gemini::Request::simple(model, "hi", 16)})) == ErrorKind::InvalidRequest);
    CHECK(refusal_kind(embeddings::encode(any, embeddings::Request{model, {{"a"}}})) == ErrorKind::InvalidRequest);
    CHECK(refusal_kind(batches::encode(d, batches::Submit{{{"g-1", gemini::Request::simple(model, "hi")}}})) == ErrorKind::InvalidRequest);
  }
  CHECK(std::get<Error>(batches::encode(presets::google_generate("a..b"), batches::Submit{{{"g-1", gemini::Request::simple("a..b", "hi")}}})).reason ==
        "request.batches.model_path");
}

// The fact that lists an origin applies there wherever it stands in the list.
void scoped_fact_wins_in_any_order() {
  const auto policy = load(edited(policy_text(), "google.interactions", "routes", "[" + std::string(interactions_fact) +
      R"(,{"origins":["http://127.0.0.1:18080"],"buffered":"/v2/interactions","streaming":"/v2/interactions"}])"));
  CHECK(policy->route("google.interactions", "http://127.0.0.1:18080")->buffered == "/v2/interactions");
  CHECK(policy->route("google.interactions", "https://generativelanguage.googleapis.com")->buffered == "/v1beta/interactions");
  const auto d = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v2/interactions", "/v2/interactions", policy));
  CHECK(wire_path(interactions::encode(d, interactions::Request::simple("fixture-model", "hi", 64), false)) == "/v2/interactions");
  const auto old_path = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v1beta/interactions", "/v1beta/interactions", policy));
  CHECK(refusal_kind(interactions::encode(old_path, interactions::Request::simple("fixture-model", "hi", 64), false)) == ErrorKind::InvalidConfig);
  const auto generate = load(edited(policy_text(), "google.generate", "routes", "[" + std::string(generate_fact) +
      R"(,{"origins":["https://llm.example.com"],"buffered":"/g/{model}:generateContent","streaming":"/g/{model}:streamGenerateContent?alt=sse"}])"));
  CHECK(admitted(routed("google.generate", "https://llm.example.com", "/g/{model}:generateContent", "/g/{model}:streamGenerateContent?alt=sse", generate)).model_routed());
  CHECK(refusal_pointer(routed("google.generate", "https://llm.example.com", "/v1beta/models/{model}:generateContent",
                               "/v1beta/models/{model}:streamGenerateContent?alt=sse", generate)) == "/connection/paths/buffered");
}

// The model put in place of `{model}` never changes the path's segments, its query or its origin: a name the
// charset does not admit is refused before the path is built, in every family.
void hostile_route_models() {
  const auto chat = admitted(routed("openai.chat", "http://127.0.0.1:18080", "/v1/models/{model}/chat", "/v1/models/{model}/chat"));
  const auto messages = admitted(routed("anthropic.messages", "http://127.0.0.1:18080", "/v1/models/{model}:rawPredict", "/v1/models/{model}:rawPredict"));
  const auto responses = admitted(routed("openai.responses", "http://127.0.0.1:18080", "/v1/{model}/responses", "/v1/{model}/responses"));
  const auto interactions_policy = load(edited(policy_text(), "google.interactions", "routes", "[]"));
  const auto interactions = admitted(routed("google.interactions", "http://127.0.0.1:18080", "/v1/{model}/interactions", "/v1/{model}/interactions", interactions_policy));
  const auto generate = admitted(descriptor::presets::try_google_generate());
  const std::vector<std::string> hostile{"..", ".", "../x", "a/../b", "a/b", "/a", "a?b", "a?alt=json", "a#b", "a%2fb", "%2e%2e", "a\\b", "a b",
                                         "a\nb", "a\tb", std::string("a\0b", 3), "a\x7f", "{model}", "a{b", "a}b", "a..b", "@evil.example", "a@b",
                                         "a:b", "a~b", "a&b", "a=b", "\xc3\xa9", "a+b"};
  for (const auto& model : hostile) {
    for (const bool streaming : {false, true}) {
      CHECK(refusal_kind(chat::encode(chat, chat::Request::simple(model, "hi", 64), streaming)) == ErrorKind::InvalidRequest);
      CHECK(refusal_kind(messages::encode(messages, messages::Request::simple(model, "hi", 64), streaming)) == ErrorKind::InvalidRequest);
      CHECK(refusal_kind(responses::encode(responses, responses::Request::simple(model, "hi", 64), streaming)) == ErrorKind::InvalidRequest);
      CHECK(refusal_kind(interactions::encode(interactions, interactions::Request::simple(model, "hi", 64), streaming)) == ErrorKind::InvalidRequest);
      CHECK(refusal_kind(gemini::encode(generate, gemini::Request::simple(model, "hi", 64), streaming)) == ErrorKind::InvalidRequest);
    }
  }
  // The refusal is one check that every family shares.
  const auto refusal = chat::encode(chat, chat::Request::simple("a/b", "hi", 64), false);
  const auto message = std::get<Error>(refusal).safe_message;
  CHECK(listed(reason::shared_request::all, message, std::get<Error>(refusal).reason));
  CHECK(std::get<Error>(messages::encode(messages, messages::Request::simple("a/b", "hi", 64), false)).safe_message == message);
  // An Interactions agent request has no model to put in the path.
  auto agent = interactions::Request::simple("", "hi", 64);
  agent.agent = "deep-research";
  CHECK(refusal_kind(interactions::encode(interactions, agent, false)) == ErrorKind::InvalidRequest);
  // Names of letters, digits, `-`, `.` and `_` are sent.
  for (const auto& model : std::vector<std::string>{"claude-x", "gpt-4.1_mini", "M-1.0", "a.b", std::string(128, 'm')}) {
    CHECK(wire_path(chat::encode(chat, chat::Request::simple(model, "hi", 64), false)) == "/v1/models/" + model + "/chat");
    CHECK(wire_path(messages::encode(messages, messages::Request::simple(model, "hi", 64), true)) == "/v1/models/" + model + ":rawPredict");
  }
}
// The prices a listing gives beyond tokens (#205). A gateway chat bound reads the route ceiling; a listing member that
// prices something the ceiling does not cover, for something the request carries, leaves it without a total.
descriptor::CatalogueSnapshot listed_catalogue(std::string_view listing, std::string_view ceiling_output, std::string_view ceiling_input = "0.0000003") {
  auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, listing, "https://openrouter.ai");
  if (auto* error = std::get_if<descriptor::ConfigError>(&parsed)) throw std::runtime_error("listing refused: " + error->expected);
  std::vector<descriptor::CatalogueEntry> entries;
  for (auto& entry : std::get<descriptor::ListingPage>(parsed).entries) {
    // What a refresh writes from the endpoints listing (transport/catalogue_refresh.cpp price_members).
    entry.pricing.emplace_back("ceiling_input", std::string(ceiling_input));
    entry.pricing.emplace_back("ceiling_output", std::string(ceiling_output));
    std::sort(entry.pricing.begin(), entry.pricing.end());
    entries.push_back(std::move(entry));
  }
  auto made = descriptor::make_catalogue(std::move(entries));
  if (auto* error = std::get_if<descriptor::ConfigError>(&made)) throw std::runtime_error("catalogue refused at " + error->pointer + ": " + error->expected);
  return std::get<descriptor::CatalogueSnapshot>(std::move(made));
}
void worst_case_listed_members() {
  const std::string_view listing = R"({"data":[
    {"id":"vendor/zz-image-out","context_length":32768,"architecture":{"input_modalities":["text","image"],"output_modalities":["image","text"]},
     "pricing":{"prompt":"0.0000003","completion":"0.0000015","image_output":"0.00003","image":"0.0001","web_search":"0.01","image_token":"0.00002"}},
    {"id":"vendor/zz-free-image","context_length":32768,"architecture":{"input_modalities":["text","image"],"output_modalities":["text"]},
     "pricing":{"prompt":"0.0000003","completion":"0.0000015","image":"0","web_search":"0"}},
    {"id":"vendor/zz-variable-image","context_length":32768,"architecture":{"input_modalities":["text","image"],"output_modalities":["text"]},
     "pricing":{"prompt":"0.0000003","completion":"0.0000015","image":"-1"}}]})";
  // A listed `image_output` is the price unit `output_image`; the members no unit reads stay as listed.
  {
    auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, listing, "https://openrouter.ai");
    const auto& entry = std::get<descriptor::ListingPage>(parsed).entries.at(0);
    const auto price = pricing::price_of(entry);
    CHECK(price.output_image == 30'000'000'000u && price.output == 1'500'000'000u && !price.request);
    CHECK(std::find(entry.pricing.begin(), entry.pricing.end(), std::pair<std::string, std::string>{"image", "0.0001"}) != entry.pricing.end());
    CHECK(std::find(entry.pricing.begin(), entry.pricing.end(), std::pair<std::string, std::string>{"web_search", "0.01"}) != entry.pricing.end());
    // The table of listing members no unit reads: the token members a ceiling covers and the item members.
    // `input_audio_cache` is the unit `cache_read_audio` (#219), so it is not among them.
    CHECK(std::size(descriptor::listed_members) == 3 && descriptor::listed_members[0].member == "image_token" &&
          descriptor::listed_members[1].member == "image" && descriptor::listed_members[1].feature == descriptor::ListedFeature::ImageInput &&
          descriptor::listed_members[2].member == "web_search" && descriptor::listed_members[2].feature == descriptor::ListedFeature::WebSearch);
  }
  // The ceiling a refresh writes covers the image output tokens (the endpoints' `image_output` is on the output side) and
  // the image tokens (`image_token`, on both): 0.00002 on the input side, 0.00003 on the output side.
  const auto c = listed_catalogue(listing, "0.00003", "0.00002");
  auto gateway = client_of(openrouter_chat());
  const auto cost = [&](chat::Request request) {
    runtime::WorstCaseOptions options;
    options.measured_input_tokens = 1000;
    return runtime::worst_case_cost(prepared_ok(gateway, std::move(request)), *c, options);
  };
  auto image_request = chat_request("vendor/zz-image-out", 1120);
  image_request.modalities = {chat::OutputModality::Text, chat::OutputModality::Image};
  // 1120 image output tokens bill at `image_output` 0.00003 (33'600'000 nano-USD), the input at the ceiling 0.00002.
  auto wc = cost(image_request);
  CHECK(wc.total && wc.total->nano_usd == 1000u * 20'000u + 1120u * 30'000u && wc.pin && wc.pin->completion_nano_usd == 30'000'000'000u &&
        wc.pin->prompt_nano_usd == 20'000'000'000u);
  // A ceiling written before `image_output` was listed (or kept from an earlier refresh) is below the price the entry
  // lists on that side: it bounds nothing, so the request has no total, and neither has the estimate at the ceiling.
  const auto low = listed_catalogue(listing, "0.0000015", "0.00002");
  runtime::WorstCaseOptions options;
  options.measured_input_tokens = 1000;
  wc = runtime::worst_case_cost(prepared_ok(gateway, image_request), *low, options);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::RouteCeiling, "vendor/zz-image-out") && wc.unbounded.size() == 1);
  CHECK(!runtime::worst_case_cost(prepared_ok(gateway, chat_request("vendor/zz-image-out", 100)), *low, options).total);
  Usage spent;
  spent.input_total = Count{1000, Evidence::Reported};
  spent.output_total = Count{1120, Evidence::Reported};
  const ServedModel image_model{"vendor/zz-image-out", "vendor/zz-image-out", ServedRelation::Exact};
  auto estimate = pricing::estimate(*low, "openai.chat", "https://openrouter.ai", image_model, spent, {}, true);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"ceiling"}));
  estimate = pricing::estimate(*c, "openai.chat", "https://openrouter.ai", image_model, spent, {}, true);
  CHECK(estimate.total && estimate.total->nano_usd == 1000u * 20'000u + 1120u * 30'000u);
  // The input side is checked the same way: a ceiling_input of 0.0000003 is below the listed image_token price 0.00002.
  const auto input_low = listed_catalogue(listing, "0.00003", "0.0000003");
  wc = runtime::worst_case_cost(prepared_ok(gateway, image_request), *input_low, options);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::RouteCeiling, "vendor/zz-image-out") && wc.unbounded.size() == 1 &&
        wc.unbounded[0].detail.find("ceiling_input") != std::string::npos);
  estimate = pricing::estimate(*input_low, "openai.chat", "https://openrouter.ai", image_model, spent, {}, true);
  CHECK(!estimate.total && estimate.unpriced == std::vector<std::string>({"ceiling"}));
  // The reservation path: a price from dearest_price_of (or price_of) has no stale side, so the bound of that price
  // reports the ceiling as absent, as does the entry's own bound.
  for (const auto* catalogue : {&low, &input_low}) {
    const auto& entry = *(*catalogue)->entry("vendor/zz-image-out");
    const auto dearest = pricing::dearest_price_of(entry, {}, 1000);
    CHECK((catalogue == &low ? !dearest.ceiling_output && dearest.ceiling_input : !dearest.ceiling_input && dearest.ceiling_output));
    const auto reserved = pricing::upper_bound(dearest, {1000, 1120, true, {}});
    CHECK(!reserved.total && reserved.unpriced == std::vector<std::string>({"ceiling"}));
    const auto exact = pricing::price_of(entry);
    CHECK(catalogue == &low ? !exact.ceiling_output : !exact.ceiling_input);
    CHECK(!pricing::upper_bound(entry, {}, {1000, 1120, true, {}}).total);
  }
  // A ceiling that covers every listed token price keeps both sides.
  CHECK(pricing::dearest_price_of(*c->entry("vendor/zz-image-out"), {}, 1000).ceiling_input == 20'000'000'000u &&
        pricing::dearest_price_of(*c->entry("vendor/zz-image-out"), {}, 1000).ceiling_output == 30'000'000'000u);
  CHECK(pricing::upper_bound(pricing::dearest_price_of(*c->entry("vendor/zz-image-out"), {}, 1000), {1000, 1120, true, {}}).total.has_value());
  // The same through the entry's reservation bound.
  CHECK(!pricing::upper_bound(*low->entry("vendor/zz-image-out"), {}, {1000, 1120, true, {}}).total);
  // Its ceiling is not stale; the entry's per-image `image` price is what leaves the bound from the entry, which takes
  // the request to carry an image, without a total (#237).
  CHECK(pricing::upper_bound(*c->entry("vendor/zz-image-out"), {}, {1000, 1120, true, {}}).unpriced == std::vector<std::string>({"image"}));
  // A ceiling above the listed prices on each side is not stale; the input side is checked too: a ceiling_input below
  // the cache read price the entry lists.
  {
    auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, R"({"data":[{"id":"vendor/zz-cached","context_length":32768,
      "architecture":{"input_modalities":["text"],"output_modalities":["text"]},
      "pricing":{"prompt":"0.0000003","completion":"0.0000015","input_cache_write":"0.000001","input_audio_cache":"0.000002","image_token":"0.000004"}}]})",
                                            "https://openrouter.ai");
    for (const char* input_ceiling : {"0.0000003", "0.000001", "0.000002", "0.000004"}) {
      auto entry = std::get<descriptor::ListingPage>(parsed).entries.at(0);
      entry.pricing.emplace_back("ceiling_input", input_ceiling);
      entry.pricing.emplace_back("ceiling_output", "0.000004");
      std::sort(entry.pricing.begin(), entry.pricing.end());
      auto made = descriptor::make_catalogue({entry});
      CHECK(std::holds_alternative<descriptor::CatalogueSnapshot>(made));
      const auto& stale = std::get<descriptor::CatalogueSnapshot>(made);
      // The dearest input-side listed price is image_token's 0.000004: only a ceiling at least that dear bounds the side.
      CHECK(pricing::upper_bound(*stale->entry("vendor/zz-cached"), {}, {1000, 10, true, {}}).total.has_value() == (std::string_view(input_ceiling) == "0.000004"));
    }
  }
  // A request with an image input is not bounded where the entry prices `image` above zero or at no fixed amount; one
  // without an image is, and so is an entry that lists the price as zero.
  chat::Request with_image = chat_request("vendor/zz-image-out", 100);
  with_image.messages.back().media.push_back(Media::image("image/png", std::make_shared<const std::string>("iVBORw0KGgo=")));
  wc = cost(with_image);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::ModelPrice, "vendor/zz-image-out") && wc.unbounded.size() == 1 &&
        wc.unbounded[0].detail.find("'image'") != std::string::npos);
  CHECK(cost(chat_request("vendor/zz-image-out", 100)).total.has_value());
  with_image.model = "vendor/zz-variable-image";
  CHECK(!cost(with_image).total && has(cost(with_image), pricing::UnboundedBy::ModelPrice, "vendor/zz-variable-image"));
  with_image.model = "vendor/zz-free-image";
  CHECK(cost(with_image).total.has_value());
  // The image may be in a generic conversation message, and a fallback model that prices images makes the request unbounded.
  chat::Request canonical = chat_request("vendor/zz-free-image", 100);
  canonical.messages.clear();
  Message user = Message::user_text("look");
  user.parts.push_back(Media::image("image/png", std::make_shared<const std::string>("iVBORw0KGgo=")));
  canonical.canonical_messages.push_back(user);
  CHECK(cost(canonical).total.has_value());
  canonical.models = {"vendor/zz-image-out"};
  CHECK(!cost(canonical).total && has(cost(canonical), pricing::UnboundedBy::ModelPrice, "vendor/zz-image-out"));
  CHECK(prepared_ok(gateway, with_image).facts().image_input);
  // A document or a video bills its pages and frames as image input, so it is image input too (#237); audio is not.
  {
    const auto data = std::make_shared<const std::string>("JVBERi0=");
    const auto facts_with = [&](Media media) {
      chat::Request request = chat_request("vendor/zz-image-out", 100);
      request.messages.back().media.push_back(media);
      Message user = Message::user_text("look");
      user.parts.push_back(std::move(media));
      chat::Request generic = chat_request("vendor/zz-image-out", 100);
      generic.messages.clear();
      generic.canonical_messages.push_back(user);
      const auto descriptor = openrouter_chat();
      const bool typed = runtime::detail::request_facts(descriptor, request).image_input;
      CHECK(typed == runtime::detail::request_facts(descriptor, generic).image_input);
      return typed;
    };
    CHECK(facts_with(Media::document("application/pdf", data, "a.pdf")));
    CHECK(facts_with(Media::video("video/mp4", data)));
    CHECK(facts_with(Media::image("image/png", data)));
    CHECK(!facts_with(Media::audio("audio/wav", data)));
    CHECK(!runtime::detail::request_facts(openrouter_chat(), chat_request("vendor/zz-image-out", 100)).image_input);
  }
  // An override that is dearer than the base price for `image` (with a discount from 0 to 1, which the catalogue cannot
  // hold) leaves the price out of the entry; the entry keeps the member at no fixed amount, so an image input still has no
  // total. Without the override, and with an image of no price, it has one.
  {
    const std::string_view overridden = R"({"data":[
      {"id":"vendor/zz-dearer","context_length":32768,"architecture":{"input_modalities":["text","image"],"output_modalities":["text"]},
       "pricing":{"prompt":"0.0000003","completion":"0.0000015","image":"0.0001",
                  "overrides":[{"min_prompt_tokens":1000,"image":"0.0002","discount":0.5}]}}]})";
    auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, overridden, "https://openrouter.ai");
    const auto& page = std::get<descriptor::ListingPage>(parsed);
    CHECK(std::find(page.withheld.begin(), page.withheld.end(), descriptor::WithheldUnit{"vendor/zz-dearer", "image"}) != page.withheld.end());
    const auto& entry = page.entries.at(0);
    CHECK(std::find(entry.pricing.begin(), entry.pricing.end(), std::pair<std::string, std::string>{"image", "-1"}) != entry.pricing.end());
    const auto dearer = listed_catalogue(overridden, "0.0000015");
    auto request = chat_request("vendor/zz-dearer", 100);
    const auto bound_of = [&](chat::Request r) {
      runtime::WorstCaseOptions measured;
      measured.measured_input_tokens = 1000;
      return runtime::worst_case_cost(prepared_ok(gateway, std::move(r)), *dearer, measured);
    };
    CHECK(bound_of(request).total.has_value());
    request.messages.back().media.push_back(Media::image("image/png", std::make_shared<const std::string>("iVBORw0KGgo=")));
    const auto refused = bound_of(request);
    CHECK(!refused.total && has(refused, pricing::UnboundedBy::ModelPrice, "vendor/zz-dearer"));
  }
  // A member only an override lists has no base row to keep, and is kept at a variable price all the same: a threshold
  // override with a discount, a threshold and a time window together, and for a member of the table and one it does not
  // know. An entry with no room for the marker leaves every price out.
  {
    const auto marked = [&](std::string_view overrides, std::string_view member, bool image_request_fails) {
      const std::string listing_text = R"({"data":[{"id":"vendor/zz-only","context_length":32768,"architecture":{"input_modalities":["text","image"],"output_modalities":["text"]},
        "pricing":{"prompt":"0.0000003","completion":"0.0000015","overrides":)" + std::string(overrides) + "}}]}";
      auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, listing_text, "https://openrouter.ai");
      const auto& entry = std::get<descriptor::ListingPage>(parsed).entries.at(0);
      CHECK(std::find(entry.pricing.begin(), entry.pricing.end(), std::pair<std::string, std::string>{std::string(member), "-1"}) != entry.pricing.end());
      const auto only = listed_catalogue(listing_text, "0.0000015");
      auto request = chat_request("vendor/zz-only", 100);
      runtime::WorstCaseOptions measured;
      measured.measured_input_tokens = 1000;
      if (image_request_fails) {
        CHECK(runtime::worst_case_cost(prepared_ok(gateway, request), *only, measured).total.has_value());
        request.messages.back().media.push_back(Media::image("image/png", std::make_shared<const std::string>("iVBORw0KGgo=")));
      }
      CHECK(!runtime::worst_case_cost(prepared_ok(gateway, request), *only, measured).total);
    };
    marked(R"([{"min_prompt_tokens":1000,"image":"0.0002","discount":0.5}])", "image", true);
    marked(R"([{"min_prompt_tokens":1000,"image":"0.0002"},{"utc_start":0,"utc_end":600,"image":"0.0003"}])", "image", true);
    marked(R"([{"min_prompt_tokens":1000,"video":"0.0002","discount":0.5}])", "video", false);
    // No room: 62 listed units beside the two token prices fill the entry, so the marker has none and nothing is kept.
    std::string full = R"({"data":[{"id":"vendor/zz-full","context_length":32768,"architecture":{"input_modalities":["text"],"output_modalities":["text"]},"pricing":{"prompt":"0.0000003","completion":"0.0000015")";
    for (int i = 0; i < 62; ++i) full += ",\"unit_" + std::to_string(i) + "\":\"0\"";
    full += R"(,"overrides":[{"utc_start":0,"utc_end":600,"image":"0.0002"}]}}]})";
    auto parsed = descriptor::parse_listing(descriptor::Listing::OpenRouter, full, "https://openrouter.ai");
    const auto& page = std::get<descriptor::ListingPage>(parsed);
    CHECK(page.entries.at(0).pricing.empty() && std::find(page.withheld.begin(), page.withheld.end(), descriptor::WithheldUnit{"vendor/zz-full", ""}) != page.withheld.end());
  }
  // A listed member the table does not know, above zero, gives no total whatever the request carries; at zero it gives one.
  {
    const auto unknown = listed_catalogue(R"({"data":[
      {"id":"vendor/zz-video","context_length":32768,"architecture":{"input_modalities":["text"],"output_modalities":["text"]},
       "pricing":{"prompt":"0.0000003","completion":"0.0000015","video":"0.01"}},
      {"id":"vendor/zz-video-free","context_length":32768,"architecture":{"input_modalities":["text"],"output_modalities":["text"]},
       "pricing":{"prompt":"0.0000003","completion":"0.0000015","video":"0"}}]})", "0.0000015");
    runtime::WorstCaseOptions measured;
    measured.measured_input_tokens = 1000;
    const auto refused = runtime::worst_case_cost(prepared_ok(gateway, chat_request("vendor/zz-video", 100)), *unknown, measured);
    CHECK(!refused.total && has(refused, pricing::UnboundedBy::ModelPrice, "vendor/zz-video") &&
          refused.unbounded[0].detail.find("'video'") != std::string::npos);
    CHECK(runtime::worst_case_cost(prepared_ok(gateway, chat_request("vendor/zz-video-free", 100)), *unknown, measured).total.has_value());
    // The entry's reservation bound reads the same member.
    const auto reserved = pricing::upper_bound(*unknown->entry("vendor/zz-video"), {}, {1000, 100, true, {}});
    CHECK(!reserved.total && reserved.unpriced == std::vector<std::string>({"video"}));
    CHECK(pricing::upper_bound(*unknown->entry("vendor/zz-video-free"), {}, {1000, 100, true, {}}).total.has_value());
  }
  // A web plugin is unbounded as before, and an entry that lists a web search price is named too.
  auto plugin = chat_request("vendor/zz-image-out", 100);
  plugin.plugins.push_back(OpenRouterPlugin{"web", nullptr});
  wc = cost(plugin);
  CHECK(!wc.total && has(wc, pricing::UnboundedBy::Unmodeled, "OpenRouter plugins") && has(wc, pricing::UnboundedBy::ModelPrice, "vendor/zz-image-out"));
}

// The image input of a request, in each family: a message part, a tool result's part, and input the service holds.
void image_input_facts() {
  const auto png = std::make_shared<const std::string>("iVBORw0KGgo=");
  const auto user_with_image = [&] {
    Message message = Message::user_text("look");
    message.parts.push_back(Media::image("image/png", png));
    return message;
  };
  const auto tool_result_with_image = [&] {
    Message message;
    message.role = Role::User;
    ToolResult result;
    result.tool_use_id = "call-1";
    result.content_parts.push_back(Media::image("image/png", png));
    message.parts.push_back(std::move(result));
    return message;
  };
  Message audio_only = Message::user_text("listen");
  audio_only.parts.push_back(Media::audio("audio/wav", png));
  const auto facts = [](const auto& d, const auto& request) { return runtime::detail::request_facts(d, request).image_input; };

  const auto messages_d = descriptor_of("anthropic.messages");
  auto messages = messages::Request::simple("zz-model-1", "hi", 100);
  CHECK(!facts(messages_d, messages));
  messages.messages.push_back(audio_only);
  CHECK(!facts(messages_d, messages));
  auto with_tool_result = messages;
  with_tool_result.messages.push_back(tool_result_with_image());
  CHECK(facts(messages_d, with_tool_result));
  messages.messages.push_back(user_with_image());
  CHECK(facts(messages_d, messages));

  const auto responses_d = descriptor_of("openai.responses");
  auto responses = responses::Request::simple("zz-model-1", "hi", 100);
  CHECK(!facts(responses_d, responses));
  auto continued = responses;
  continued.previous_response_id = "resp_1";
  CHECK(facts(responses_d, continued));
  auto responses_image = responses;
  responses_image.messages.push_back(user_with_image());
  CHECK(facts(responses_d, responses_image));
  auto responses_result = responses;
  responses_result.messages.push_back(tool_result_with_image());
  CHECK(facts(responses_d, responses_result));
  auto responses_history = responses;
  responses_history.previous_response_history.push_back(user_with_image());
  CHECK(facts(responses_d, responses_history));

  const auto generate_d = descriptor_of("google.generate");
  auto generate = gemini::Request::simple("zz-model-1", "hi", 100);
  CHECK(!facts(generate_d, generate));
  generate.messages.push_back(user_with_image());
  CHECK(facts(generate_d, generate));
  auto generate_result = gemini::Request::simple("zz-model-1", "hi", 100);
  generate_result.messages.push_back(tool_result_with_image());
  CHECK(facts(generate_d, generate_result));

  const auto interactions_d = descriptor_of("google.interactions");
  auto interactions = interactions::Request::simple("zz-model-1", "hi", 100);
  CHECK(!facts(interactions_d, interactions));
  auto stored = interactions;
  stored.previous_interaction_id = "int_1";
  CHECK(facts(interactions_d, stored));
  interactions.messages.push_back(user_with_image());
  CHECK(facts(interactions_d, interactions));

  const auto chat_d = openrouter_chat();
  auto chat_text = chat_request("zz-model-1", 100);
  CHECK(!facts(chat_d, chat_text));
  auto chat_media = chat_text;
  chat_media.messages.back().media.push_back(Media::image("image/png", png));
  CHECK(facts(chat_d, chat_media));
  chat_media.messages.back().media.back().kind = MediaKind::Audio;
  CHECK(!facts(chat_d, chat_media));
  auto chat_canonical = chat_text;
  chat_canonical.messages.clear();
  chat_canonical.canonical_messages.push_back(user_with_image());
  CHECK(facts(chat_d, chat_canonical));
  auto chat_result = chat_text;
  chat_result.messages.clear();
  chat_result.canonical_messages.push_back(tool_result_with_image());
  CHECK(facts(chat_d, chat_result));
}

} // namespace

int main() {
  try {
    enum_names();
    controls_match_the_encoders(); controls_data(); controls_may_only_be_left_out(); request_checks_by_family(); request_checks_follow_the_data(); older_policies_keep_the_checks(); embedded_policy_states_the_request_rules(); request_rules_are_validated(); billing_tiers(); routing_and_tools(); synthetic_policy();
    refusal_predicate(); facts_of_prepared_requests();
    worst_case_tokens(); worst_case_unbounded(); worst_case_tools(); worst_case_tiers_and_fallbacks(); worst_case_route_ceiling();
    worst_case_listed_members(); image_input_facts(); worst_case_covers_usage(); worst_case_synthetic_policy(); worst_case_shadowed_profile();
    endpoint_billing_forms(); endpoint_billing_refusals(); endpoint_billing_builtin(); endpoint_facts_of_prepared_calls();
    worst_case_endpoint_calls();
    model_facts();
    decoded_usage();
    route_facts_are_validated(); embedded_policy_states_the_routes(); older_policies_keep_the_routes();
    interactions_route_from_policy(); generate_route_at_a_pinned_origin(); placeholder_in_every_family(); hostile_route_models();
    route_queries();
    interaction_lifecycle_routes(); interaction_ids_keep_the_path(); literal_routes_name_their_model(); route_lengths(); scoped_fact_wins_in_any_order();
    resolved_paths_are_checked(); endpoint_model_paths();
    std::cout << "host query properties passed\n"; return 0;
  }
  catch (const std::exception& error) { std::cerr << "host query test failed: " << error.what() << '\n'; return 1; }
}
