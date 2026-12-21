#include "codecs/responses_request.h"
#include "codecs/reason.h"
#include "descriptor/policy_refusals.h"
#include "codecs/request_checks.h"
#include "codecs/media_input.h"
#include "core/media.h"
#include "core/cache_marks.h"
#include "core/native.h"
#include "json/json.h"
#include "descriptor/policy.h"
#include <map>
#include <set>
#include <type_traits>
#include <charconv>
#include <cmath>
#include <limits>

namespace sp::responses {
std::string_view tool_type(const HostedTool& tool) noexcept {
  return std::visit([](const auto& value) -> std::string_view {
    using T = std::decay_t<decltype(value)>;
    if constexpr (std::is_same_v<T, WebSearchTool>) return "web_search";
    else if constexpr (std::is_same_v<T, ImageGenerationTool>) return "image_generation";
    else if constexpr (std::is_same_v<T, FileSearchTool>) return "file_search";
    else if constexpr (std::is_same_v<T, ToolSearchTool>) return "tool_search";
    else if constexpr (std::is_same_v<T, ShellTool>) return "shell";
    else if constexpr (std::is_same_v<T, CodeInterpreterTool>) return "code_interpreter";
    else if constexpr (std::is_same_v<T, McpTool>) return "mcp";
    else if constexpr (std::is_same_v<T, ComputerTool>) return "computer";
    else if constexpr (std::is_same_v<T, ComputerUsePreviewTool>) return "computer_use_preview";
    else if constexpr (std::is_same_v<T, ClockTool>) return "clock";
    else if constexpr (std::is_same_v<T, VideoReadTool>) return "video_read";
    else if constexpr (std::is_same_v<T, CustomTool>) return "custom";
    else if constexpr (std::is_same_v<T, ApplyPatchTool>) return "apply_patch";
    else if constexpr (std::is_same_v<T, NamespaceTool>) return "namespace";
    else if constexpr (std::is_same_v<T, ProgrammaticToolCallingTool>) return "programmatic_tool_calling";
    else if constexpr (std::is_same_v<T, OpenRouterServerTool> || std::is_same_v<T, GenericHostedTool>) return value.type;
    else static_assert(sizeof(T) == 0, "a hosted tool alternative has no type here");
  }, tool);
}
namespace {
std::string lower(std::string_view text) {
  std::string value(text);
  for (char& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return value;
}
std::string_view role_name(Role role) {
  switch (role) {
    case Role::System: return "system";
    case Role::Developer: return "developer";
    case Role::User: return "user";
    default: return {};
  }
}
bool function_name(std::string_view name) {
  if (name.empty() || name.size() > 64) return false;
  for (const char c : name) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
      (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  return true;
}
// The service's enumerations are lower-case names; the SDK checks only their shape.
bool lower_token(std::string_view value, std::size_t maximum = 32) {
  return !value.empty() && value.size() <= maximum && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
  });
}
bool image_size(std::string_view value) {
  if (value == "auto") return true;
  const auto x = value.find('x');
  const auto digits = [](std::string_view part) {
    return !part.empty() && part.size() <= 5 && std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; });
  };
  return x != std::string_view::npos && digits(value.substr(0, x)) && digits(value.substr(x + 1));
}
bool single_line(std::string_view value, std::size_t maximum) {
  return value.size() <= maximum && value.find_first_of(std::string_view("\r\n\0", 3)) == std::string_view::npos;
}
bool header_name(std::string_view value) {
  return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
  });
}
bool https_url(std::string_view value) {
  return value.size() > 8 && value.size() <= 2048 && value.starts_with("https://") &&
         std::none_of(value.begin(), value.end(), [](unsigned char c) { return c <= 0x20 || c >= 0x7f; });
}
bool unique_texts(const std::vector<std::string>& values, std::size_t limit, bool allow_empty_list = true) {
  if ((!allow_empty_list && values.empty()) || values.size() > limit) return false;
  std::set<std::string_view> seen;
  for (const auto& value : values) if (!request_controls::bounded_text(value, 256) || !seen.insert(value).second) return false;
  return true;
}
bool valid_allowed_callers(const std::vector<std::string>& callers) {
  if (callers.size() > 2) return false;
  std::set<std::string_view> seen;
  for (const auto& caller : callers) {
    if ((caller != "direct" && caller != "programmatic") || !seen.insert(caller).second) return false;
  }
  return true;
}
bool positive_digits(std::string_view value) {
  if (value.empty() || value.size() > 16 || value[0] == '0') return false;
  return std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; });
}
std::optional<reason::Reason> validate_network_policy(const ContainerNetworkPolicy& policy, std::size_t max_parts) {
  if (policy.disabled ? !policy.allowed_domains.empty() || !policy.domain_secrets.empty()
                      : !unique_texts(policy.allowed_domains, max_parts, false))
    return reason::responses_request::a_network_policy_is_disabled_or_lists_unique;
  std::set<std::pair<std::string_view, std::string_view>> secrets;
  for (const auto& secret : policy.domain_secrets)
    if (std::find(policy.allowed_domains.begin(), policy.allowed_domains.end(), secret.domain) == policy.allowed_domains.end() ||
        !header_name(secret.name) || !single_line(secret.value, 8192) || !secrets.emplace(secret.domain, secret.name).second)
      return reason::responses_request::domain_secrets_require_an_allowed_domain_a;
  return std::nullopt;
}
std::optional<reason::Reason> validate_custom_tool(const CustomTool& tool, std::size_t max_bytes) {
  if (!function_name(tool.name)) return reason::responses_request::custom_tool_invalid;
  if (!tool.description.empty() && !request_controls::bounded_text(tool.description, 4096, true))
    return reason::responses_request::custom_tool_invalid;
  if (!valid_allowed_callers(tool.allowed_callers)) return reason::responses_request::allowed_callers_invalid;
  if (tool.format) {
    if (tool.format->type == "text") {
      if (!tool.format->syntax.empty() || !tool.format->definition.empty())
        return reason::responses_request::custom_tool_invalid;
    } else if (tool.format->type == "grammar") {
      if ((tool.format->syntax != "lark" && tool.format->syntax != "regex") ||
          tool.format->definition.empty() || tool.format->definition.size() > max_bytes)
        return reason::responses_request::custom_tool_invalid;
    } else {
      return reason::responses_request::custom_tool_invalid;
    }
  }
  return std::nullopt;
}
void write_network_policy(json::BoundedWriter& body, const ContainerNetworkPolicy& policy) {
  if (policy.disabled) {
    body.raw(",\"network_policy\":{\"type\":\"disabled\"}");
    return;
  }
  body.raw(",\"network_policy\":{\"type\":\"allowlist\",\"allowed_domains\":[");
  for (std::size_t i = 0; i < policy.allowed_domains.size(); ++i) {
    if (i) body.raw(",");
    body.quoted(policy.allowed_domains[i]);
  }
  body.raw("]");
  if (!policy.domain_secrets.empty()) {
    body.raw(",\"domain_secrets\":[");
    for (std::size_t i = 0; i < policy.domain_secrets.size(); ++i) {
      const auto& secret = policy.domain_secrets[i];
      if (i) body.raw(",");
      body.raw("{\"domain\":").quoted(secret.domain).raw(",\"name\":").quoted(secret.name)
          .raw(",\"value\":").quoted(secret.value).raw("}");
    }
    body.raw("]");
  }
  body.raw("}");
}
void write_allowed_callers(json::BoundedWriter& body, const std::vector<std::string>& callers) {
  if (callers.empty()) return;
  body.raw(",\"allowed_callers\":[");
  for (std::size_t i = 0; i < callers.size(); ++i) {
    if (i) body.raw(",");
    body.quoted(callers[i]);
  }
  body.raw("]");
}
std::optional<reason::Reason> filter_error(const McpToolFilter& filter, std::size_t limit) {
  if (!unique_texts(filter.tool_names, limit) || (filter.tool_names.empty() && !filter.read_only)) return reason::responses_request::mcp_tool_filters_require_unique_names_or_read;
  return std::nullopt;
}
std::string_view verbosity_name(Verbosity value) {
  switch (value) {
    case Verbosity::Low: return "low";
    case Verbosity::Medium: return "medium";
    case Verbosity::High: return "high";
  }
  return {};
}
std::string_view truncation_name(Truncation value) {
  switch (value) {
    case Truncation::Disabled: return "disabled";
    case Truncation::Auto: return "auto";
  }
  return {};
}
std::string_view include_name(Include value) {
  switch (value) {
    case Include::ReasoningEncryptedContent: return "reasoning.encrypted_content";
    case Include::WebSearchSources: return "web_search_call.action.sources";
    case Include::FileSearchResults: return "file_search_call.results";
    case Include::MessageOutputTextLogprobs: return "message.output_text.logprobs";
    case Include::ComputerCallOutputImageUrl: return "computer_call_output.output.image_url";
    case Include::CodeInterpreterCallOutputs: return "code_interpreter_call.outputs";
  }
  return {};
}
bool cursor_valid(std::string_view id) {
  if (id.empty() || id.size() > 256) return false;
  for (const char c : id) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
      (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  return true;
}
// Responses input content: input_image, input_audio, input_video/input_video_reference and input_file.
// Admission has already established that the family and origin accept this kind and source form.
struct PcmRate {
  bool present = false, valid = false;
  std::uint32_t sample_rate = 0;
};
PcmRate parse_pcm_sample_rate(std::string_view mime) {
  PcmRate out;
  const auto semi = mime.find(';');
  if (semi == std::string_view::npos) return out;
  auto rest = mime.substr(semi);
  while (!rest.empty()) {
    rest.remove_prefix(1);
    const auto next = rest.find(';');
    auto param = rest.substr(0, next);
    while (!param.empty() && (param.front() == ' ' || param.front() == '\t')) param.remove_prefix(1);
    while (!param.empty() && (param.back() == ' ' || param.back() == '\t')) param.remove_suffix(1);
    const auto eq = param.find('=');
    if (eq != std::string_view::npos) {
      const auto key = lower(param.substr(0, eq));
      if (key == "rate" || key == "sample_rate") {
        if (out.present) { out.valid = false; return out; }
        out.present = true;
        const auto val = param.substr(eq + 1);
        std::uint32_t rate = 0;
        const auto res = std::from_chars(val.data(), val.data() + val.size(), rate);
        out.valid = !val.empty() && res.ec == std::errc{} && res.ptr == val.data() + val.size() && rate >= 8000 && rate <= 48000;
        out.sample_rate = rate;
      }
    }
    rest = next == std::string_view::npos ? std::string_view{} : rest.substr(next);
  }
  return out;
}
std::string operation_path(std::string_view route, std::string_view suffix) {
  const auto query = route.find('?');
  std::string path(route.substr(0, query));
  path += suffix;
  if (query != std::string_view::npos) path += route.substr(query);
  return path;
}
void write_media(json::BoundedWriter& body, const Media& media, bool router, const VideoReadTool* video_read) {
  switch (media.kind) {
    case MediaKind::Image:
      body.raw("{\"type\":\"input_image\",");
      if (media.source == MediaSource::File) body.raw("\"file_id\":").quoted(media.reference);
      else { body.raw("\"image_url\":"); media_input::uri_or_url(body, media); }
      body.raw(",\"detail\":").quoted(image_detail_name(media.detail)).raw("}");
      break;
    case MediaKind::Audio:
      if (router) {
        body.raw("{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"").raw(*media.data)
            .raw("\",\"format\":").quoted(*media_input::audio_format(media.mime)).raw("}}");
      } else {
        body.raw("{\"type\":\"input_audio\",");
        const auto essence = lower(mime_essence(media.mime));
        if (media.source == MediaSource::File) body.raw("\"file_id\":").quoted(media.reference);
        else body.raw("\"audio_url\":\"data:").raw(essence).raw(";base64,").raw(*media.data).raw("\"");
        if (!essence.empty()) {
          body.raw(",\"format\":{\"type\":").quoted(essence);
          if (essence == "audio/pcm")
            body.raw(",\"sample_rate\":").raw(std::to_string(parse_pcm_sample_rate(media.mime).sample_rate));
          body.raw("}");
        }
        body.raw("}");
      }
      break;
    case MediaKind::Video:
      if (router) {
        body.raw("{\"type\":\"input_video\",\"video_url\":");
        media_input::uri_or_url(body, media);
        body.raw("}");
      } else {
        body.raw("{\"type\":\"input_video_reference\",\"execution\":").quoted(video_read->execution)
            .raw(video_read->execution == "server" ? ",\"file_id\":" : ",\"video_id\":")
            .quoted(media.reference).raw("}");
      }
      break;
    case MediaKind::Document:
      body.raw("{\"type\":\"input_file\",");
      if (media.source == MediaSource::File) body.raw("\"file_id\":").quoted(media.reference);
      else if (media.source == MediaSource::Url) body.raw("\"file_url\":").quoted(media.reference);
      else {
        body.raw("\"filename\":").quoted(media_input::document_filename(media)).raw(",\"file_data\":");
        media_input::data_uri(body, media);
      }
      body.raw("}");
      break;
  }
}
std::optional<Error> admit(const descriptor::ValidatedDescriptor& descriptor, const Media& media,
                           bool router, const VideoReadTool* video_read) {
  if (auto error = media_input::admit(descriptor, media)) return error;
  if (media.kind == MediaKind::Audio) {
    if (router) {
      if (!media_input::audio_format(media.mime))
        return reason::error(ErrorKind::Unsupported, reason::responses_request::responses_input_audio_has_no_format_name_for);
    } else if (!media.mime.empty()) {
      const auto essence = lower(mime_essence(media.mime));
      const auto rate = parse_pcm_sample_rate(media.mime);
      if (essence == "audio/pcm") {
        if (!rate.present || !rate.valid)
          return reason::error(ErrorKind::InvalidRequest, reason::responses_request::audio_pcm_sample_rate_invalid);
      } else if (rate.present) {
        return reason::error(ErrorKind::InvalidRequest, reason::responses_request::audio_container_forbids_sample_rate);
      }
    }
  } else if (media.kind == MediaKind::Video && !router) {
    if (!video_read) return reason::error(ErrorKind::InvalidRequest, reason::responses_request::video_input_requires_video_read_tool);
    if (media.reference.size() > 64) return reason::error(ErrorKind::InvalidRequest, reason::responses_request::video_reference_id_too_long);
  }
  return std::nullopt;
}
std::string_view tool_choice_name(ToolChoiceMode mode) {
  switch (mode) {
    case ToolChoiceMode::Auto: return "auto";
    case ToolChoiceMode::Required: return "required";
    case ToolChoiceMode::None: return "none";
    default: return {};
  }
}
// One tool a choice names, in the shape of its kind. An MCP server is written with the type of its declared tool.
void write_chosen(json::BoundedWriter& body, AllowedToolKind kind, std::string_view name, const std::vector<HostedTool>& tools) {
  switch (kind) {
    case AllowedToolKind::Function: body.raw("{\"type\":\"function\",\"name\":").quoted(name); break;
    case AllowedToolKind::Custom: body.raw("{\"type\":\"custom\",\"name\":").quoted(name); break;
    case AllowedToolKind::Hosted: body.raw("{\"type\":").quoted(name); break;
    case AllowedToolKind::Mcp:
      for (const auto& tool : tools)
        if (const auto* server = std::get_if<McpTool>(&tool); server && server->server_label == name) {
          body.raw("{\"type\":").quoted(tool_type(tool)).raw(",\"server_label\":").quoted(name);
          break;
        }
      break;
  }
}
void write_tool_choice(json::BoundedWriter& body, const ToolChoice& choice, const std::vector<HostedTool>& tools) {
  if (choice.allowed) {
    body.raw("{\"type\":\"allowed_tools\",\"mode\":").quoted(tool_choice_name(choice.mode)).raw(",\"tools\":[");
    for (std::size_t i = 0; i < choice.allowed->size(); ++i) {
      const auto& tool = (*choice.allowed)[i];
      if (i) body.raw(",");
      write_chosen(body, tool.kind, tool.name, tools);
      body.raw("}");
    }
    body.raw("]}");
    return;
  }
  switch (choice.mode) {
    case ToolChoiceMode::Function: write_chosen(body, AllowedToolKind::Function, choice.name, tools); break;
    case ToolChoiceMode::Custom: write_chosen(body, AllowedToolKind::Custom, choice.name, tools); break;
    case ToolChoiceMode::Hosted: write_chosen(body, AllowedToolKind::Hosted, choice.name, tools); break;
    case ToolChoiceMode::Mcp:
      write_chosen(body, AllowedToolKind::Mcp, choice.name, tools);
      if (choice.mcp_tool) body.raw(",\"name\":").quoted(*choice.mcp_tool);
      break;
    default: body.quoted(tool_choice_name(choice.mode)); return;
  }
  body.raw("}");
}
} // namespace
EncodeResult encode(const descriptor::ValidatedDescriptor& descriptor, const Request& request, bool streaming) {
  auto bad = [](const reason::Reason& message) -> EncodeResult { return reason::error(ErrorKind::InvalidRequest, message); };
  auto replay_bad = []() -> EncodeResult { return reason::error(ErrorKind::ReplayIneligible, reason::responses_request::native_replay_provenance_binding_or_content); };
  if (descriptor.family() != "openai.responses") return reason::error(ErrorKind::InvalidConfig, reason::responses_request::responses_encoder_requires_responses);
  if (request.lifecycle != Lifecycle::Create && request.lifecycle != Lifecycle::Get &&
      request.lifecycle != Lifecycle::Cancel && request.lifecycle != Lifecycle::Delete)
    return bad(reason::responses_request::lifecycle_request_invalid);
  if (request.lifecycle != Lifecycle::Create) {
    if (!request.model.empty() || descriptor.model_routed()) {
      if (auto refusal = descriptor::route_refusal_reason(descriptor, request.model)) return bad(std::move(*refusal));
      if (auto refusal = descriptor::literal_route_refusal_reason(descriptor, request.model)) return reason::error(ErrorKind::InvalidConfig, *refusal);
    }
    if (!cursor_valid(request.response_id)) return bad(reason::responses_request::invalid_response_id);
    if (!request.messages.empty() || streaming || request.previous_response_id.has_value() ||
        !request.previous_response_history.empty())
      return bad(reason::responses_request::lifecycle_request_invalid);
    if (request.extensions) return bad(reason::responses_request::lifecycle_no_extensions);
    const auto effective = descriptor::effective_defaults(descriptor, request.model);
    auto context = std::shared_ptr<const NativeContext>(new NativeContext(descriptor, request, effective, false));
    if (!context->valid_) return reason::error(ErrorKind::ResourceLimit, reason::responses_request::native_binding_could_not_be_captured);
    const bool cancel = request.lifecycle == Lifecycle::Cancel;
    EncodedRequest result{request.lifecycle == Lifecycle::Get ? "GET" : cancel ? "POST" : "DELETE",
                          operation_path(descriptor.resolved_path(false, request.model), "/" + request.response_id + (cancel ? "/cancel" : "")),
                          {}, {}, {}};
    for (const auto& header : descriptor.headers()) {
      const auto key = lower(header.first);
      if (key != "content-type" && key != "accept") result.headers.push_back(header);
    }
    if (cancel) {
      result.headers.emplace_back("Content-Type", "application/json");
      result.body = "{}";
    }
    result.headers.emplace_back("Accept", "application/json");
    result.context = std::move(context);
    return result;
  }
  if (request.model.empty() || request.messages.empty()) return bad(reason::responses_request::model_and_messages_are_required);
  if (auto refusal = descriptor::route_refusal_reason(descriptor, request.model)) return bad(std::move(*refusal));
  if (auto refusal = descriptor::literal_route_refusal_reason(descriptor, request.model)) return reason::error(ErrorKind::InvalidConfig, *refusal);
  CacheMarkReport mark_report;
  if (auto error = cache_marks::drop(descriptor, request.model, request.messages, mark_report)) return std::move(*error);
  const auto& resources = descriptor.policy()->resources();
  const auto& defaults = descriptor::model_defaults(descriptor, request.model);
  auto effective = descriptor::effective_defaults(descriptor, request.model);
  if (request.max_output_tokens) effective.max_output_tokens = request.max_output_tokens;
  if (request.service_tier) effective.service_tier = *request.service_tier;
  if (request.temperature) effective.temperature = request.temperature;
  if (request.top_p) effective.top_p = request.top_p;
  if (request.reasoning) {
    if (request.reasoning->persistent_deadline) {
      if (*request.reasoning->persistent_deadline != "24h") return bad(reason::responses_request::invalid_persistent_deadline);
      if (request.reasoning->effort) return bad(reason::responses_request::persistent_forbids_effort);
    }
    if (request.reasoning->context && *request.reasoning->context != "auto" &&
        *request.reasoning->context != "current_turn" && *request.reasoning->context != "all_turns")
      return bad(reason::responses_request::invalid_reasoning_context);
    if (request.reasoning->mode && *request.reasoning->mode != "standard" && *request.reasoning->mode != "pro")
      return bad(reason::responses_request::invalid_reasoning_mode);
    if (request.reasoning->persistent_deadline) {
      effective.reasoning_enabled = false;
      effective.reasoning_effort.reset();
      effective.reasoning_summary = request.reasoning->summary
          ? std::optional<std::string_view>(*request.reasoning->summary) : std::nullopt;
    } else {
      effective.reasoning_enabled = true;
      if (request.reasoning->effort) effective.reasoning_effort = *request.reasoning->effort;
      if (request.reasoning->summary) effective.reasoning_summary = *request.reasoning->summary;
    }
  }
  if (auto error = descriptor::choices_refusal(descriptor, request.model, effective)) return bad(std::move(*error));
  if (request.messages.size() > resources.request_messages || request.tools.size() > resources.request_tools ||
      request.hosted_tools.size() > resources.request_tools - request.tools.size())
    return bad(reason::responses_request::request_count_limit_exceeded);
  if (request.previous_response_id && !cursor_valid(*request.previous_response_id)) return bad(reason::responses_request::invalid_previous_response_cursor);
  if (!request.previous_response_id && !request.previous_response_history.empty()) return bad(reason::responses_request::previous_response_history_requires_a_cursor);
  if (request.previous_response_history.size() > resources.request_messages) return bad(reason::responses_request::previous_response_history_count_limit);
  for (const auto& message : request.previous_response_history)
    if (message.parts.size() > resources.request_parts) return bad(reason::responses_request::previous_response_part_count_limit_exceeded);
  if (!request.previous_response_history.empty()) {
    const auto& previous = request.previous_response_history.back();
    if (previous.role != Role::Assistant || !previous.native || !previous.wire_output ||
        !previous.wire_output->root().is_array() || previous.id != *request.previous_response_id) return replay_bad();
  }
  if (request.verbosity && verbosity_name(*request.verbosity).empty()) return bad(reason::responses_request::invalid_verbosity);
  if (request.truncation && truncation_name(*request.truncation).empty()) return bad(reason::responses_request::invalid_truncation);
  if (request.include) {
    std::set<Include> selections;
    for (const auto selection : *request.include)
      if (include_name(selection).empty() || !selections.insert(selection).second) return bad(reason::responses_request::invalid_or_duplicate_include_selection);
  }
  {
    std::set<std::string_view> names;
    if (request.include) for (const auto selection : *request.include) names.insert(include_name(selection));
    else names.insert("reasoning.encrypted_content");
    if (request.include_names.size() > resources.request_parts) return bad(reason::responses_request::request_count_limit_exceeded);
    for (const auto& name : request.include_names)
      if (!lower_token(name, 128) || !names.insert(name).second) return bad(reason::responses_request::invalid_or_duplicate_include_selection);
  }
  if (request.provider)
    if (auto error = request_controls::validate_routing(descriptor, *request.provider)) return bad(std::move(*error));
  if (request.response_format)
    if (auto error = request_controls::validate_response_format(*request.response_format, resources)) return bad(std::move(*error));
  const bool router = descriptor::contains(descriptor.family_policy().openrouter_origins, descriptor.base_url());
  // The types of the declared MCP servers and named tools (custom, namespace) are kept apart: chosen by name/label.
  std::set<std::string_view> hosted_types, mcp_labels, server_types, named_tool_types;
  std::set<std::string_view> top_function_names, custom_names, namespace_names;
  std::map<std::string_view, std::set<std::string_view>> ns_functions, ns_customs;
  for (const auto& tool : request.tools) {
    top_function_names.insert(tool.name);
    if (!valid_allowed_callers(tool.allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
    if (tool.output_schema && !tool.output_schema->root().is_object())
      return bad(reason::responses_request::tool_output_schema_invalid);
  }
  const VideoReadTool* video_read_tool = nullptr;
  bool has_local_shell = false;
  bool has_apply_patch = false;
  bool has_client_tool_search = false;
  bool deferred = false;
  bool deferred_mcp = false;
  for (const auto& tool : request.tools) deferred = deferred || tool.defer_loading.value_or(false);
  for (const auto& tool : request.hosted_tools) {
    const auto type = tool_type(tool);
    if (const auto* routed = std::get_if<OpenRouterServerTool>(&tool)) {
      // OpenRouter's server tools are its own catalogue: any openrouter: type is sent, at a declared origin.
      if (!router) return reason::error(ErrorKind::Unsupported, reason::responses_request::openrouter_server_tools_require_a_declared);
      if (!routed->type.starts_with("openrouter:") || routed->type.size() <= 11 || !request_controls::config_token(routed->type, 128) ||
          (routed->parameters && !routed->parameters->root().is_object()))
        return bad(reason::responses_request::openrouter_server_tools_require_an_openrouter);
      // The policy admits the tool and the schema of its parameters (#32).
      const auto& tools = descriptor.family_policy().openrouter_server_tools;
      const auto fact = std::find_if(tools.begin(), tools.end(), [&](const auto& f) { return f.name == routed->type; });
      if (fact == tools.end()) return reason::error(ErrorKind::Unsupported, reason::responses_request::an_openrouter_server_tool_is_not_admitted_by);
      if (auto error = request_controls::validate_options(fact->options, routed->parameters)) return bad(reason::responses_request::openrouter_server_tool_parameters_do_not_match);
    } else {
      // A typed tool needs a typed fact, and a generic one a generic fact whose schema its options match.
      const auto& facts = descriptor.family_policy().server_tools;
      const auto generic = std::get_if<GenericHostedTool>(&tool);
      const auto fact = std::find_if(facts.begin(), facts.end(), [&](const auto& f) { return f.type == type && f.generic == (generic != nullptr); });
      if (fact == facts.end()) return reason::error(ErrorKind::Unsupported, reason::responses_request::hosted_responses_tool_is_not_admitted_by);
      if (generic && request_controls::validate_options(fact->options, generic->options)) return bad(reason::responses_request::a_generic_hosted_tool_s_options_do_not_match);
    }
    if (const auto* mcp = std::get_if<McpTool>(&tool)) {
      if (!function_name(mcp->server_label) || !mcp_labels.insert(mcp->server_label).second) return bad(reason::responses_request::mcp_tools_require_unique_server_labels);
      server_types.insert(type);
      deferred_mcp = deferred_mcp || mcp->defer_loading.value_or(false);
    } else if (const auto* custom = std::get_if<CustomTool>(&tool)) {
      if (auto err = validate_custom_tool(*custom, resources.request_bytes)) return bad(*err);
      if (top_function_names.contains(custom->name) || namespace_names.contains(custom->name) ||
          !custom_names.insert(custom->name).second)
        return bad(reason::responses_request::custom_tool_invalid);
      named_tool_types.insert(type);
      deferred = deferred || custom->defer_loading.value_or(false);
    } else if (const auto* ns = std::get_if<NamespaceTool>(&tool)) {
      if (!function_name(ns->name) || !request_controls::bounded_text(ns->description, 4096, true) ||
          (ns->functions.empty() && ns->custom_tools.empty()))
        return bad(reason::responses_request::namespace_tool_invalid);
      if (top_function_names.contains(ns->name) || custom_names.contains(ns->name) ||
          !namespace_names.insert(ns->name).second)
        return bad(reason::responses_request::namespace_tool_invalid);
      named_tool_types.insert(type);
      auto& fnames = ns_functions[ns->name];
      auto& cnames = ns_customs[ns->name];
      for (const auto& fn : ns->functions) {
        if (!function_name(fn.name) || fnames.contains(fn.name) || cnames.contains(fn.name))
          return bad(reason::responses_request::namespace_tool_invalid);
        if (!fn.parameters || !fn.parameters->root().is_object())
          return bad(reason::responses_request::function_parameters_must_be_an_object_schema);
        if (!valid_allowed_callers(fn.allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
        if (fn.output_schema && !fn.output_schema->root().is_object())
          return bad(reason::responses_request::tool_output_schema_invalid);
        fnames.insert(fn.name);
        deferred = deferred || fn.defer_loading.value_or(false);
      }
      for (const auto& ct : ns->custom_tools) {
        if (auto err = validate_custom_tool(ct, resources.request_bytes)) return bad(*err);
        if (fnames.contains(ct.name) || cnames.contains(ct.name))
          return bad(reason::responses_request::namespace_tool_invalid);
        cnames.insert(ct.name);
        deferred = deferred || ct.defer_loading.value_or(false);
      }
    } else if (!hosted_types.insert(type).second) return bad(reason::responses_request::hosted_tool_types_must_be_unique);
    if (const auto* image = std::get_if<ImageGenerationTool>(&tool)) {
      if (image->size && !image_size(*image->size)) return bad(reason::responses_request::image_generation_size_must_be_auto_or);
      for (const auto* field : {&image->quality, &image->output_format, &image->action, &image->background, &image->moderation, &image->input_fidelity})
        if (*field && !lower_token(**field)) return bad(reason::responses_request::image_generation_options_must_be_lower_case);
      if ((image->model && !request_controls::config_token(*image->model, 128)) || (image->output_compression && *image->output_compression > 100))
        return bad(reason::responses_request::image_generation_model_or_compression_is);
      if ((image->mask_file_id && !request_controls::bounded_text(*image->mask_file_id, 256)) ||
          (image->mask_image_url && !single_line(*image->mask_image_url, resources.request_bytes)) ||
          (image->mask_image_url && image->mask_image_url->empty()))
        return bad(reason::responses_request::image_generation_mask_requires_a_file_id_or_an);
      if (image->complexity && !lower_token(*image->complexity))
        return bad(reason::responses_request::image_generation_format_options_invalid);
      if (image->frame_count || image->frame_duration_ms) {
        if (!image->output_format || *image->output_format != "gif" ||
            (image->frame_count && !*image->frame_count) || (image->frame_duration_ms && !*image->frame_duration_ms))
          return bad(reason::responses_request::image_generation_format_options_invalid);
      }
      if (image->svg) {
        if (!image->output_format || *image->output_format != "svg" ||
            (!image->svg->model && !image->svg->reasoning_effort) ||
            (image->svg->model && !request_controls::config_token(*image->svg->model, 128)) ||
            (image->svg->reasoning_effort && !lower_token(*image->svg->reasoning_effort)))
          return bad(reason::responses_request::image_generation_format_options_invalid);
      }
    }
    if (const auto* files = std::get_if<FileSearchTool>(&tool)) {
      if (files->vector_store_ids.empty() || files->vector_store_ids.size() > resources.request_parts)
        return bad(reason::responses_request::file_search_requires_bounded_vector_store);
      std::set<std::string_view> ids;
      for (const auto& id : files->vector_store_ids)
        if (id.empty() || !ids.insert(id).second) return bad(reason::responses_request::vector_store_ids_must_be_nonempty_and_unique);
      if (files->max_num_results && !*files->max_num_results) return bad(reason::responses_request::file_search_result_count_must_be_positive);
      if (files->filters && !files->filters->root().is_object())
        return bad(reason::responses_request::file_search_options_invalid);
      if (files->ranking_options) {
        const auto& ro = *files->ranking_options;
        if (!ro.ranker && !ro.score_threshold && !ro.hybrid_embedding_weight && !ro.hybrid_text_weight)
          return bad(reason::responses_request::file_search_options_invalid);
        if (ro.ranker && !lower_token(*ro.ranker))
          return bad(reason::responses_request::file_search_options_invalid);
        if (ro.score_threshold && (!std::isfinite(*ro.score_threshold) || std::signbit(*ro.score_threshold) || *ro.score_threshold > 1.0))
          return bad(reason::responses_request::file_search_options_invalid);
        if (ro.hybrid_embedding_weight.has_value() != ro.hybrid_text_weight.has_value())
          return bad(reason::responses_request::file_search_options_invalid);
        if (ro.hybrid_embedding_weight && (!std::isfinite(*ro.hybrid_embedding_weight) || std::signbit(*ro.hybrid_embedding_weight) ||
                                           !std::isfinite(*ro.hybrid_text_weight) || std::signbit(*ro.hybrid_text_weight)))
          return bad(reason::responses_request::file_search_options_invalid);
      }
    }
    if (const auto* search = std::get_if<WebSearchTool>(&tool)) {
      if (!unique_texts(search->allowed_domains, resources.request_parts) || (search->search_context_size && !lower_token(*search->search_context_size)))
        return bad(reason::responses_request::web_search_domains_or_context_size_are_invalid);
      if (search->user_location) {
        const auto& at = *search->user_location;
        for (const auto* field : {&at.city, &at.country, &at.region, &at.timezone})
          if (*field && !request_controls::bounded_text(**field, 128)) return bad(reason::responses_request::web_search_location_fields_must_be_short_text);
      }
      if (!search->search_content_types.empty()) {
        std::set<std::string_view> seen;
        for (const auto& ct : search->search_content_types)
          if ((ct != "text" && ct != "image") || !seen.insert(ct).second)
            return bad(reason::responses_request::web_search_image_options_invalid);
      }
      if (search->image_settings &&
          ((!search->image_settings->caption && !search->image_settings->max_results) ||
           (search->image_settings->max_results && !*search->image_settings->max_results)))
        return bad(reason::responses_request::web_search_image_options_invalid);
    }
    if (const auto* tsearch = std::get_if<ToolSearchTool>(&tool)) {
      if (tsearch->execution && *tsearch->execution != "server" && *tsearch->execution != "client")
        return bad(reason::responses_request::tool_search_config_invalid);
      const bool client_exec = tsearch->execution && *tsearch->execution == "client";
      if ((tsearch->description || tsearch->parameters) && !client_exec)
        return bad(reason::responses_request::tool_search_config_invalid);
      if (tsearch->description && !request_controls::bounded_text(*tsearch->description, 4096, true))
        return bad(reason::responses_request::tool_search_config_invalid);
      if (tsearch->parameters && !tsearch->parameters->root().is_object())
        return bad(reason::responses_request::tool_search_config_invalid);
      if (client_exec) has_client_tool_search = true;
    }
    if (const auto* code = std::get_if<CodeInterpreterTool>(&tool)) {
      if (!valid_allowed_callers(code->allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
      if (code->container_id && (!request_controls::bounded_text(*code->container_id, 256) || !code->file_ids.empty() || code->memory_limit || code->network_policy))
        return bad(reason::responses_request::a_code_interpreter_container_id_excludes);
      if (!unique_texts(code->file_ids, resources.request_parts) || (code->memory_limit && !lower_token(*code->memory_limit)))
        return bad(reason::responses_request::code_interpreter_files_or_memory_limit_are);
      if (code->network_policy)
        if (auto err = validate_network_policy(*code->network_policy, resources.request_parts)) return bad(*err);
    }
    if (const auto* mcp = std::get_if<McpTool>(&tool)) {
      if (!valid_allowed_callers(mcp->allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
      const int sources = mcp->server_url.has_value() + mcp->connector_id.has_value() + mcp->tunnel_id.has_value();
      if (sources != 1 || (mcp->server_url && !https_url(*mcp->server_url)) || (mcp->connector_id && !lower_token(*mcp->connector_id, 64)) ||
          (mcp->tunnel_id && !request_controls::config_token(*mcp->tunnel_id, 128)))
        return bad(reason::responses_request::mcp_tools_require_one_https_server_url);
      if (mcp->authorization && (mcp->authorization->empty() || !single_line(*mcp->authorization, 8192)))
        return bad(reason::responses_request::mcp_authorization_and_headers_require_single);
      std::set<std::string> header_names;
      for (const auto& [name, value] : mcp->headers) {
        std::string folded(name);
        for (auto& c : folded) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        if (!header_name(name) || !single_line(value, 8192) || !header_names.insert(std::move(folded)).second)
          return bad(reason::responses_request::mcp_authorization_and_headers_require_single);
      }
      if (mcp->require_approval && (mcp->approval_always || mcp->approval_never)) return bad(reason::responses_request::mcp_approval_is_a_mode_or_filters_not_both);
      if (mcp->require_approval && !lower_token(*mcp->require_approval)) return bad(reason::responses_request::mcp_approval_mode_must_be_a_lower_case_token);
      for (const auto* filter : {&mcp->allowed_tools, &mcp->approval_always, &mcp->approval_never})
        if (*filter) if (auto error = filter_error(**filter, resources.request_parts)) return bad(std::move(*error));
      if (mcp->server_description && !request_controls::bounded_text(*mcp->server_description, 4096, true))
        return bad(reason::responses_request::mcp_server_description_must_be_text);
    }
    if (const auto* screen = std::get_if<ComputerUsePreviewTool>(&tool))
      if (!lower_token(screen->environment) || !screen->display_width || !screen->display_height)
        return bad(reason::responses_request::computer_use_requires_an_environment_and_a);
    if (const auto* shell = std::get_if<ShellTool>(&tool)) {
      if (!valid_allowed_callers(shell->allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
      const bool has_auto = !shell->environment.skills.empty() || !shell->environment.inline_skills.empty() ||
                            !shell->environment.file_ids.empty() || shell->environment.memory_limit.has_value() ||
                            shell->environment.network_policy.has_value();
      const int env_count = (has_auto ? 1 : 0) + (shell->container_reference.has_value() ? 1 : 0) +
                            (shell->local_environment.has_value() ? 1 : 0);
      if (env_count > 1) return bad(reason::responses_request::shell_environment_invalid);
      if (shell->local_environment) {
        has_local_shell = true;
        if (shell->local_environment->skills.size() > resources.request_parts)
          return bad(reason::responses_request::shell_skill_count_limit_exceeded);
        std::set<std::string_view> names;
        for (const auto& skill : shell->local_environment->skills) {
          if (!request_controls::bounded_text(skill.name, 256) || !request_controls::bounded_text(skill.description, 4096, true) ||
              !request_controls::bounded_text(skill.path, 4096) || !names.insert(skill.name).second)
            return bad(reason::responses_request::shell_environment_invalid);
        }
      } else if (shell->container_reference) {
        if (!request_controls::bounded_text(shell->container_reference->container_id, 256))
          return bad(reason::responses_request::shell_environment_invalid);
      } else {
        if (shell->environment.skills.size() + shell->environment.inline_skills.size() > resources.request_parts)
          return bad(reason::responses_request::shell_skill_count_limit_exceeded);
        std::set<std::string_view> ids;
        for (const auto& skill : shell->environment.skills) {
          if (skill.skill_id.empty() || !ids.insert(skill.skill_id).second)
            return bad(reason::responses_request::shell_skill_references_must_be_nonempty_and);
          if (skill.version && *skill.version != "latest" && !positive_digits(*skill.version))
            return bad(reason::responses_request::shell_environment_invalid);
        }
        std::set<std::string_view> inline_names;
        for (const auto& skill : shell->environment.inline_skills) {
          if (!request_controls::bounded_text(skill.name, 256) || !request_controls::bounded_text(skill.description, 4096, true) ||
              !canonical_base64(skill.data) || skill.data.size() > resources.request_bytes ||
              skill.media_type != "application/zip" || !inline_names.insert(skill.name).second)
            return bad(reason::responses_request::shell_environment_invalid);
        }
        if (!unique_texts(shell->environment.file_ids, resources.request_parts) ||
            (shell->environment.memory_limit && !lower_token(*shell->environment.memory_limit)))
          return bad(reason::responses_request::shell_environment_invalid);
        if (shell->environment.network_policy)
          if (auto err = validate_network_policy(*shell->environment.network_policy, resources.request_parts))
            return bad(*err);
      }
    }
    if (const auto* patch = std::get_if<ApplyPatchTool>(&tool)) {
      if (!valid_allowed_callers(patch->allowed_callers)) return bad(reason::responses_request::allowed_callers_invalid);
      has_apply_patch = true;
    }
    if (const auto* video_read = std::get_if<VideoReadTool>(&tool)) {
      if (video_read->execution != "server" && video_read->execution != "client")
        return bad(reason::responses_request::video_read_execution_invalid);
      video_read_tool = video_read;
    }
  }
  if (video_read_tool && request.background.value_or(false)) {
    if (request.store.value_or(false)) return bad(reason::responses_request::video_read_bg_requires_store_false);
    if (request.previous_response_id) return bad(reason::responses_request::video_read_bg_forbids_cursor);
  }
  if (!request.plugins.empty()) {
    if (!router) return reason::error(ErrorKind::Unsupported, reason::responses_request::openrouter_plugins_require_a_declared);
    if (auto refusal = request_controls::validate_plugins(descriptor.family_policy(), request.plugins, resources.request_tools))
      return reason::error(refusal->admitted ? ErrorKind::InvalidRequest : ErrorKind::Unsupported, refusal->cause);
  }
  if (!request.modalities.empty() || request.image_config) {
    if (!router) return reason::error(ErrorKind::Unsupported, reason::responses_request::output_modalities_and_image_config_require_a);
    unsigned mask = 0;
    for (const auto modality : request.modalities) {
      const auto bit = 1U << static_cast<unsigned>(modality);
      if (static_cast<unsigned>(modality) > static_cast<unsigned>(OutputModality::Image) || (mask & bit)) return bad(reason::responses_request::output_modalities_require_unique_valid_values);
      mask |= bit;
    }
    if (request.image_config && !(mask & (1U << static_cast<unsigned>(OutputModality::Image)))) return bad(reason::responses_request::image_config_needs_the_image_modality);
    if (request.image_config)
      if (auto error = request_controls::validate_image_config(*request.image_config)) return bad(std::move(*error));
  }
  {
    std::set<std::string_view> approvals;
    if (request.mcp_approvals.size() > resources.request_parts) return bad(reason::responses_request::request_count_limit_exceeded);
    for (const auto& approval : request.mcp_approvals)
      if (!request_controls::bounded_text(approval.request_id, 256) || !approvals.insert(approval.request_id).second ||
          (approval.reason && !request_controls::bounded_text(*approval.reason, 4096, true)))
        return bad(reason::responses_request::mcp_approvals_require_unique_request_ids_and);
      else if (approval.reason && approval.approve) return bad(reason::responses_request::an_mcp_approval_gives_a_reason_only_when_it);
  }
  if (deferred && !hosted_types.contains("tool_search"))
    return bad(reason::responses_request::deferred_functions_require_tool_search);
  if (hosted_types.contains("tool_search") && !has_client_tool_search && !deferred && !deferred_mcp)
    return bad(reason::responses_request::tool_search_requires_a_deferred_function);
  if (request.tool_choice) {
    // Everything a choice names is declared by this request: a function, a custom tool, an MCP server by its label,
    // or a hosted tool by its type, which the policy's server-tool facts admitted above.
    const auto& choice = *request.tool_choice;
    if (request.required_tool) return bad(reason::responses_request::tool_choice_and_required_tool_exclusive);
    std::set<std::string_view> functions;
    for (const auto& tool : request.tools) functions.insert(tool.name);
    const auto hosted = [&](std::string_view type) {
      const auto facts = descriptor::tool_facts(descriptor.family_policy(), type);
      return hosted_types.contains(type) && facts.known && !facts.client;
    };
    // A type the request declares only through an MCP server or named tool (`custom`, `namespace`).
    const auto server_only = [&](std::string_view type) { return server_types.contains(type) && !hosted_types.contains(type); };
    const auto named_only = [&](std::string_view type) { return named_tool_types.contains(type) && !hosted_types.contains(type); };
    switch (choice.mode) {
      case ToolChoiceMode::Auto: case ToolChoiceMode::Required: case ToolChoiceMode::None:
        if (!choice.name.empty()) return bad(reason::responses_request::only_a_named_tool_choice_takes_a_name);
        break;
      case ToolChoiceMode::Function:
        if (!functions.contains(choice.name)) return bad(reason::responses_request::function_tool_choice_must_be_declared);
        break;
      case ToolChoiceMode::Custom:
        if (!custom_names.contains(choice.name)) return bad(reason::responses_request::custom_tool_choice_must_be_declared);
        break;
      case ToolChoiceMode::Hosted:
        if (server_only(choice.name)) return bad(reason::responses_request::mcp_server_is_not_a_hosted_tool_choice);
        if (named_only(choice.name) || !hosted(choice.name)) return bad(reason::responses_request::hosted_tool_choice_must_be_declared);
        break;
      case ToolChoiceMode::Mcp:
        if (!mcp_labels.contains(choice.name)) return bad(reason::responses_request::mcp_tool_choice_must_be_declared);
        break;
      default: return bad(reason::responses_request::invalid_tool_choice_mode);
    }
    if (choice.mcp_tool && choice.mode != ToolChoiceMode::Mcp) return bad(reason::responses_request::only_an_mcp_tool_choice_names_a_server_tool);
    if (choice.mcp_tool && !request_controls::bounded_text(*choice.mcp_tool, 256))
      return bad(reason::responses_request::mcp_tool_choice_tool_name_must_be_short_text);
    if (choice.allowed) {
      if (choice.mode != ToolChoiceMode::Auto && choice.mode != ToolChoiceMode::Required)
        return bad(reason::responses_request::allowed_tools_require_auto_or_required);
      if (choice.allowed->empty()) return bad(reason::responses_request::allowed_tools_require_at_least_one);
      std::set<std::pair<AllowedToolKind, std::string_view>> seen;
      for (const auto& tool : *choice.allowed) {
        bool declared = false;
        switch (tool.kind) {
          case AllowedToolKind::Function: declared = functions.contains(tool.name); break;
          case AllowedToolKind::Custom: declared = custom_names.contains(tool.name); break;
          case AllowedToolKind::Mcp: declared = mcp_labels.contains(tool.name); break;
          case AllowedToolKind::Hosted:
            if (server_only(tool.name)) return bad(reason::responses_request::mcp_server_is_not_a_hosted_tool_choice);
            declared = !named_only(tool.name) && hosted(tool.name);
            break;
          default: return bad(reason::responses_request::invalid_allowed_tool_kind);
        }
        if (!declared) return bad(reason::responses_request::allowed_tools_must_be_declared);
        if (!seen.emplace(tool.kind, tool.name).second) return bad(reason::responses_request::allowed_tools_must_be_unique);
      }
    }
  }
  // Captured groups never degrade to caller-imported assistant history when their
  // seal or original items are removed. Only plain input and tool results are imports.
  bool captured_history = false;
  std::optional<Error> media_error;
  for (const auto& message : request.messages) {
    if (message.parts.size() > resources.request_parts) return bad(reason::responses_request::request_part_count_limit_exceeded);
    if (request.previous_response_id && (message.native || message.wire_output || message.role == Role::Assistant)) return replay_bad();
    if (message.native) {
      if (message.role != Role::Assistant || !message.wire_output || !message.wire_output->root().is_array()) return replay_bad();
    } else {
      if (message.role == Role::Assistant || message.wire_output) return replay_bad();
      for (const auto& part : message.parts) {
        if (!std::holds_alternative<Text>(part) && !std::holds_alternative<ToolResult>(part) &&
            !std::holds_alternative<Media>(part)) return replay_bad();
      }
    }
    captured_history = captured_history || static_cast<bool>(message.native);
    for (const auto& part : message.parts) {
      if (const auto* media = std::get_if<Media>(&part); media && !media_error && !message.native) {
        if (message.role != Role::User) media_error = reason::error(ErrorKind::InvalidRequest, reason::responses_request::media_inputs_require_user_role);
        else media_error = admit(descriptor, *media, router, video_read_tool);
      } else if (const auto* tool = std::get_if<ToolResult>(&part); tool && !media_error) {
        // Content beside media-only parts is a computer call result's acknowledgement; the call's kind is checked
        // when the result is encoded.
        if (!tool->content_parts.empty() && !tool->content.empty() &&
            std::any_of(tool->content_parts.begin(), tool->content_parts.end(), [](const auto& nested) { return std::holds_alternative<Text>(nested); }))
          media_error = reason::error(ErrorKind::InvalidRequest, reason::responses_request::tool_result_content_and_content_parts_are);
        else if (tool->content_parts.size() > resources.request_parts)
          media_error = reason::error(ErrorKind::InvalidRequest, reason::responses_request::tool_result_part_count_limit_exceeded);
        else if (std::any_of(tool->content_parts.begin(), tool->content_parts.end(), [](const auto& nested) { return std::holds_alternative<Opaque>(nested); }))
          media_error = reason::error(ErrorKind::Unsupported, reason::responses_request::tool_result_blocks_not_admitted);
        else for (const auto& nested : tool->content_parts) {
          if (const auto* media = std::get_if<Media>(&nested)) {
            if ((media->kind == MediaKind::Audio || media->kind == MediaKind::Video) &&
                static_cast<unsigned>(media->source) <= 2)
              media_error = reason::error(ErrorKind::Unsupported, reason::responses_request::responses_function_output_supports_images);
            else media_error = admit(descriptor, *media, router, video_read_tool);
            if (!media_error && (!media->id.empty() || !media->transcript.empty() ||
                (media->kind == MediaKind::Image && !media->name.empty()) ||
                (media->kind == MediaKind::Document && media->detail != ImageDetail::Auto) ||
                (media->kind == MediaKind::Document && media->source != MediaSource::Inline && !media->name.empty())))
              media_error = reason::error(ErrorKind::Unsupported, reason::responses_request::function_output_media_contains_unsupported);
            if (media_error) break;
          }
        }
      }
    }
  }
  // Preserve native-prefix mismatch precedence over payload errors in edited
  // captured history, but reject invalid ordinary input before hashing.
  if (media_error && !captured_history) return *media_error;
  if (auto refusal = request_controls::validate_extensions(descriptor, request.extensions))
    return reason::error(refusal->admitted ? ErrorKind::InvalidRequest : ErrorKind::Unsupported, refusal->cause);
  auto context = std::shared_ptr<const NativeContext>(new NativeContext(descriptor, request, effective, streaming));
  if (!context->history_valid_) return replay_bad();
  if (!context->valid_) return reason::error(ErrorKind::ResourceLimit, reason::responses_request::native_binding_could_not_be_captured);
  if (media_error) return *media_error;
  EncodedRequest result{"POST", descriptor.resolved_path(streaming, request.model), {}, {}, {}};
  for (const auto& header : descriptor.headers()) {
    const auto key = lower(header.first);
    if (key != "content-type" && key != "accept") result.headers.push_back(header);
  }
  result.headers.emplace_back("Content-Type", "application/json");
  result.headers.emplace_back("Accept", streaming ? "text/event-stream" : "application/json");
  // Over the size limit, a request with media is a resource limit; one of text alone is invalid.
  const bool has_media = media_input::carries_media(request.messages);
  const auto limit_error = [&] {
    return reason::error(has_media ? ErrorKind::ResourceLimit : ErrorKind::InvalidRequest, reason::responses_request::request_exceeds_json_byte_depth_or_encoding);
  };
  auto build = [&](json::BoundedWriter& body) -> std::optional<Error> {
    auto invalid = [](const reason::Reason& message) { return reason::error(ErrorKind::InvalidRequest, message); };
    body.raw("{").quoted(descriptor.request_model_member()).raw(":").quoted(request.model);
    body.raw(",").quoted(descriptor.request_stream_member()).raw(streaming ? ":true" : ":false");
    body.raw(",\"store\":").raw(request.store.value_or(false) ? "true" : "false");
    if (request.background) body.raw(",\"background\":").raw(*request.background ? "true" : "false");
    if (request.previous_response_id) body.raw(",\"previous_response_id\":").quoted(*request.previous_response_id);
    if (request.parallel_tool_calls) body.raw(",\"parallel_tool_calls\":").raw(*request.parallel_tool_calls ? "true" : "false");
    if (request.truncation) body.raw(",\"truncation\":").quoted(truncation_name(*request.truncation));
    body.raw(",\"include\":[");
    bool include_comma = false;
    auto include_one = [&](std::string_view name) { if (include_comma) body.raw(","); include_comma = true; body.quoted(name); };
    if (request.include) for (const auto selection : *request.include) include_one(include_name(selection));
    else include_one("reasoning.encrypted_content");
    for (const auto& name : request.include_names) include_one(name);
    body.raw("]");
    auto number = [&](std::string_view key, double value) {
      char bytes[64];
      const auto converted = std::to_chars(bytes, bytes + sizeof bytes, value);
      body.raw(",").quoted(key).raw(":").raw({bytes, static_cast<size_t>(converted.ptr - bytes)});
    };
    if (effective.temperature) number("temperature", *effective.temperature);
    if (effective.top_p) number("top_p", *effective.top_p);
    if (request.provider) {
      body.raw(",\"provider\":");
      request_controls::write_routing(body, *request.provider);
    }
    if (request.response_format || request.verbosity) {
      body.raw(",\"text\":{");
      if (request.response_format) {
        body.raw("\"format\":");
        request_controls::write_response_format(body, *request.response_format, true);
      }
      if (request.verbosity) {
        if (request.response_format) body.raw(",");
        body.raw("\"verbosity\":").quoted(verbosity_name(*request.verbosity));
      }
      body.raw("}");
    }
    if (!request.instructions.empty()) body.raw(",\"instructions\":").quoted(request.instructions);
    if (effective.max_output_tokens) body.raw(",").quoted(descriptor.max_output_tokens_member()).raw(":").raw(std::to_string(*effective.max_output_tokens));
    if (request.max_tool_calls) body.raw(",\"max_tool_calls\":").raw(std::to_string(*request.max_tool_calls));
    if (request.reasoning && request.reasoning->persistent_deadline) {
      body.raw(",\"reasoning\":{\"experimental\":{\"persistent\":{\"deadline\":")
          .quoted(*request.reasoning->persistent_deadline).raw("}}");
      if (request.reasoning->summary) body.raw(",\"summary\":").quoted(*effective.reasoning_summary);
      if (request.reasoning->context) body.raw(",\"context\":").quoted(*request.reasoning->context);
      if (request.reasoning->mode) body.raw(",\"mode\":").quoted(*request.reasoning->mode);
      body.raw("}");
    } else if (effective.reasoning_enabled) {
      body.raw(",\"reasoning\":{\"effort\":").quoted(*effective.reasoning_effort)
          .raw(",\"summary\":").quoted(*effective.reasoning_summary);
      if (request.reasoning && request.reasoning->context) body.raw(",\"context\":").quoted(*request.reasoning->context);
      if (request.reasoning && request.reasoning->mode) body.raw(",\"mode\":").quoted(*request.reasoning->mode);
      body.raw("}");
    }
    if (effective.service_tier) body.raw(",\"service_tier\":").quoted(*effective.service_tier);
    std::set<std::string_view> tool_names;
    auto write_function_obj = [&](const ToolDefinition& tool, bool check_top_level, std::size_t depth) -> std::optional<Error> {
      if (!function_name(tool.name) || (check_top_level && !tool_names.insert(tool.name).second))
        return invalid(reason::responses_request::tools_require_unique_valid_function_names);
      if (!tool.parameters || !tool.parameters->root().is_object())
        return invalid(reason::responses_request::function_parameters_must_be_an_object_schema);
      // A policy strict default applies only to strict-compatible schemas and is
      // otherwise sent as false. An explicit strict request on an incompatible
      // schema fails here, naming the schema location, instead of as a vendor 400.
      auto strict = tool.strict ? tool.strict : defaults.strict_tools;
      if (strict && *strict) {
        if (const auto violation = request_controls::strict_schema_violation(tool.parameters->root())) {
          // A text composed from the function name and the schema location has no code, as before.
          if (tool.strict) return Error{ErrorKind::InvalidRequest, "strict function " + json::quote(tool.name) + " parameters are not strict-compatible at " +
                                        json::quote(violation->pointer) + ": " + std::string(violation->reason)};
          strict = false;
        }
      }
      body.raw("{\"type\":\"function\",\"name\":").quoted(tool.name).raw(",\"description\":").quoted(tool.description)
          .raw(",\"parameters\":").value(tool.parameters->root(), depth);
      if (strict) body.raw(",\"strict\":").raw(*strict ? "true" : "false");
      if (tool.defer_loading) body.raw(",\"defer_loading\":").raw(*tool.defer_loading ? "true" : "false");
      if (tool.async) body.raw(",\"async\":").raw(*tool.async ? "true" : "false");
      if (tool.output_schema) body.raw(",\"output_schema\":").value(tool.output_schema->root(), depth);
      write_allowed_callers(body, tool.allowed_callers);
      body.raw("}");
      return std::nullopt;
    };
    auto write_custom_fields = [&](const CustomTool& tool) {
      body.raw(",\"name\":").quoted(tool.name);
      if (!tool.description.empty()) body.raw(",\"description\":").quoted(tool.description);
      if (tool.format) {
        if (tool.format->type == "text") {
          body.raw(",\"format\":{\"type\":\"text\"}");
        } else {
          body.raw(",\"format\":{\"type\":\"grammar\",\"syntax\":").quoted(tool.format->syntax)
              .raw(",\"definition\":").quoted(tool.format->definition).raw("}");
        }
      }
      if (tool.defer_loading) body.raw(",\"defer_loading\":").raw(*tool.defer_loading ? "true" : "false");
      if (tool.async) body.raw(",\"async\":").raw(*tool.async ? "true" : "false");
      write_allowed_callers(body, tool.allowed_callers);
    };
    if (!request.tools.empty() || !request.hosted_tools.empty()) {
      body.raw(",\"tools\":[");
      bool comma = false;
      for (const auto& tool : request.tools) {
        if (comma) body.raw(",");
        comma = true;
        if (auto err = write_function_obj(tool, true, 3)) return err;
      }
      for (const auto& tool : request.hosted_tools) {
        if (comma) body.raw(",");
        comma = true;
        body.raw("{\"type\":").quoted(tool_type(tool));
        auto text = [&](std::string_view key, const std::optional<std::string>& value) { if (value) body.raw(",").quoted(key).raw(":").quoted(*value); };
        auto flag = [&](std::string_view key, const std::optional<bool>& value) { if (value) body.raw(",").quoted(key).raw(*value ? ":true" : ":false"); };
        auto count = [&](std::string_view key, const std::optional<std::uint32_t>& value) { if (value) body.raw(",").quoted(key).raw(":").raw(std::to_string(*value)); };
        auto strings = [&](const std::vector<std::string>& values) {
          body.raw("[");
          for (std::size_t i = 0; i < values.size(); ++i) { if (i) body.raw(","); body.quoted(values[i]); }
          body.raw("]");
        };
        auto filter = [&](const McpToolFilter& value) {
          body.raw("{");
          bool filter_comma = false;
          if (!value.tool_names.empty()) { body.raw("\"tool_names\":"); strings(value.tool_names); filter_comma = true; }
          if (value.read_only) body.raw(filter_comma ? ",\"read_only\":" : "\"read_only\":").raw(*value.read_only ? "true" : "false");
          body.raw("}");
        };
        std::optional<Error> nested_err;
        std::visit([&](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, ImageGenerationTool>) {
            text("size", value.size); text("quality", value.quality); text("output_format", value.output_format);
            text("model", value.model); text("action", value.action); text("background", value.background);
            text("moderation", value.moderation); text("input_fidelity", value.input_fidelity);
            count("output_compression", value.output_compression); count("partial_images", value.partial_images);
            text("complexity", value.complexity);
            count("frame_count", value.frame_count);
            count("frame_duration_ms", value.frame_duration_ms);
            if (value.svg) {
              body.raw(",\"svg\":{");
              bool sfirst = true;
              if (value.svg->model) { body.raw("\"model\":").quoted(*value.svg->model); sfirst = false; }
              if (value.svg->reasoning_effort) {
                if (!sfirst) body.raw(",");
                body.raw("\"reasoning\":{\"effort\":").quoted(*value.svg->reasoning_effort).raw("}");
              }
              body.raw("}");
            }
            if (value.mask_file_id || value.mask_image_url) {
              body.raw(",\"input_image_mask\":{");
              if (value.mask_file_id) body.raw("\"file_id\":").quoted(*value.mask_file_id);
              if (value.mask_image_url) body.raw(value.mask_file_id ? ",\"image_url\":" : "\"image_url\":").quoted(*value.mask_image_url);
              body.raw("}");
            }
          } else if constexpr (std::is_same_v<T, FileSearchTool>) {
            body.raw(",\"vector_store_ids\":");
            strings(value.vector_store_ids);
            count("max_num_results", value.max_num_results);
            if (value.filters) body.raw(",\"filters\":").value(value.filters->root(), 3);
            if (value.ranking_options) {
              const auto& ro = *value.ranking_options;
              body.raw(",\"ranking_options\":{");
              bool rfirst = true;
              auto rsep = [&] { if (!rfirst) body.raw(","); rfirst = false; };
              if (ro.ranker) { rsep(); body.raw("\"ranker\":").quoted(*ro.ranker); }
              if (ro.score_threshold) {
                rsep();
                char buf[64];
                const auto conv = std::to_chars(buf, buf + sizeof buf, *ro.score_threshold);
                body.raw("\"score_threshold\":").raw({buf, static_cast<std::size_t>(conv.ptr - buf)});
              }
              if (ro.hybrid_embedding_weight) {
                rsep();
                body.raw("\"hybrid_search\":{\"embedding_weight\":");
                char buf1[64], buf2[64];
                const auto c1 = std::to_chars(buf1, buf1 + sizeof buf1, *ro.hybrid_embedding_weight);
                const auto c2 = std::to_chars(buf2, buf2 + sizeof buf2, *ro.hybrid_text_weight);
                body.raw({buf1, static_cast<std::size_t>(c1.ptr - buf1)})
                    .raw(",\"text_weight\":").raw({buf2, static_cast<std::size_t>(c2.ptr - buf2)}).raw("}");
              }
              body.raw("}");
            }
          } else if constexpr (std::is_same_v<T, WebSearchTool>) {
            if (!value.allowed_domains.empty()) { body.raw(",\"filters\":{\"allowed_domains\":"); strings(value.allowed_domains); body.raw("}"); }
            if (value.user_location) {
              const auto& at = *value.user_location;
              body.raw(",\"user_location\":{\"type\":\"approximate\"");
              text("city", at.city); text("country", at.country); text("region", at.region); text("timezone", at.timezone);
              body.raw("}");
            }
            text("search_context_size", value.search_context_size);
            flag("external_web_access", value.external_web_access);
            if (!value.search_content_types.empty()) {
              body.raw(",\"search_content_types\":");
              strings(value.search_content_types);
            }
            if (value.image_settings) {
              body.raw(",\"image_settings\":{");
              bool ifirst = true;
              if (value.image_settings->caption) {
                body.raw("\"caption\":").raw(*value.image_settings->caption ? "true" : "false");
                ifirst = false;
              }
              if (value.image_settings->max_results) {
                if (!ifirst) body.raw(",");
                body.raw("\"max_results\":").raw(std::to_string(*value.image_settings->max_results));
              }
              body.raw("}");
            }
          } else if constexpr (std::is_same_v<T, ToolSearchTool>) {
            text("execution", value.execution);
            text("description", value.description);
            if (value.parameters) body.raw(",\"parameters\":").value(value.parameters->root(), 3);
          } else if constexpr (std::is_same_v<T, CodeInterpreterTool>) {
            if (value.container_id) body.raw(",\"container\":").quoted(*value.container_id);
            else {
              body.raw(",\"container\":{\"type\":\"auto\"");
              if (!value.file_ids.empty()) { body.raw(",\"file_ids\":"); strings(value.file_ids); }
              text("memory_limit", value.memory_limit);
              if (value.network_policy) write_network_policy(body, *value.network_policy);
              body.raw("}");
            }
            write_allowed_callers(body, value.allowed_callers);
          } else if constexpr (std::is_same_v<T, McpTool>) {
            body.raw(",\"server_label\":").quoted(value.server_label);
            text("server_url", value.server_url); text("connector_id", value.connector_id); text("tunnel_id", value.tunnel_id);
            text("authorization", value.authorization);
            if (!value.headers.empty()) {
              body.raw(",\"headers\":{");
              for (std::size_t i = 0; i < value.headers.size(); ++i) { if (i) body.raw(","); body.quoted(value.headers[i].first).raw(":").quoted(value.headers[i].second); }
              body.raw("}");
            }
            if (value.allowed_tools) { body.raw(",\"allowed_tools\":"); filter(*value.allowed_tools); }
            if (value.require_approval) body.raw(",\"require_approval\":").quoted(*value.require_approval);
            else if (value.approval_always || value.approval_never) {
              body.raw(",\"require_approval\":{");
              if (value.approval_always) { body.raw("\"always\":"); filter(*value.approval_always); }
              if (value.approval_never) { if (value.approval_always) body.raw(","); body.raw("\"never\":"); filter(*value.approval_never); }
              body.raw("}");
            }
            text("server_description", value.server_description);
            flag("defer_loading", value.defer_loading);
            write_allowed_callers(body, value.allowed_callers);
          } else if constexpr (std::is_same_v<T, ComputerUsePreviewTool>) {
            body.raw(",\"environment\":").quoted(value.environment).raw(",\"display_width\":").raw(std::to_string(value.display_width))
                .raw(",\"display_height\":").raw(std::to_string(value.display_height));
          } else if constexpr (std::is_same_v<T, OpenRouterServerTool>) {
            if (value.parameters) body.raw(",\"parameters\":").value(value.parameters->root(), 3);
          } else if constexpr (std::is_same_v<T, GenericHostedTool>) {
            if (value.options) for (auto member : value.options->root().members()) body.raw(",").quoted(member.key).raw(":").value(member.value, 3);
          } else if constexpr (std::is_same_v<T, ShellTool>) {
            if (value.local_environment) {
              body.raw(",\"environment\":{\"type\":\"local\"");
              if (!value.local_environment->skills.empty()) {
                body.raw(",\"skills\":[");
                for (std::size_t i = 0; i < value.local_environment->skills.size(); ++i) {
                  const auto& skill = value.local_environment->skills[i];
                  if (i) body.raw(",");
                  body.raw("{\"name\":").quoted(skill.name).raw(",\"description\":").quoted(skill.description)
                      .raw(",\"path\":").quoted(skill.path).raw("}");
                }
                body.raw("]");
              }
              body.raw("}");
            } else if (value.container_reference) {
              body.raw(",\"environment\":{\"type\":\"container_reference\",\"container_id\":")
                  .quoted(value.container_reference->container_id).raw("}");
            } else {
              body.raw(",\"environment\":{\"type\":\"container_auto\"");
              if (!value.environment.file_ids.empty()) { body.raw(",\"file_ids\":"); strings(value.environment.file_ids); }
              text("memory_limit", value.environment.memory_limit);
              if (value.environment.network_policy) write_network_policy(body, *value.environment.network_policy);
              if (!value.environment.skills.empty() || !value.environment.inline_skills.empty()) {
                body.raw(",\"skills\":[");
                bool skill_comma = false;
                for (const auto& skill : value.environment.skills) {
                  if (skill_comma) body.raw(",");
                  skill_comma = true;
                  body.raw("{\"type\":\"skill_reference\",\"skill_id\":").quoted(skill.skill_id);
                  if (skill.version) body.raw(",\"version\":").quoted(*skill.version);
                  body.raw("}");
                }
                for (const auto& skill : value.environment.inline_skills) {
                  if (skill_comma) body.raw(",");
                  skill_comma = true;
                  body.raw("{\"type\":\"inline\",\"name\":").quoted(skill.name)
                      .raw(",\"description\":").quoted(skill.description)
                      .raw(",\"source\":{\"type\":\"base64\",\"media_type\":").quoted(skill.media_type)
                      .raw(",\"data\":").quoted(skill.data).raw("}}");
                }
                body.raw("]");
              }
              body.raw("}");
            }
            write_allowed_callers(body, value.allowed_callers);
          } else if constexpr (std::is_same_v<T, ClockTool>) {
            // {"type":"clock"} carries no extra options.
          } else if constexpr (std::is_same_v<T, VideoReadTool>) {
            body.raw(",\"execution\":").quoted(value.execution);
          } else if constexpr (std::is_same_v<T, CustomTool>) {
            write_custom_fields(value);
          } else if constexpr (std::is_same_v<T, ApplyPatchTool>) {
            write_allowed_callers(body, value.allowed_callers);
          } else if constexpr (std::is_same_v<T, NamespaceTool>) {
            body.raw(",\"name\":").quoted(value.name).raw(",\"description\":").quoted(value.description).raw(",\"tools\":[");
            bool ncomma = false;
            for (const auto& fn : value.functions) {
              if (ncomma) body.raw(",");
              ncomma = true;
              if (auto err = write_function_obj(fn, false, 5)) { nested_err = std::move(err); return; }
            }
            for (const auto& ct : value.custom_tools) {
              if (ncomma) body.raw(",");
              ncomma = true;
              body.raw("{\"type\":\"custom\"");
              write_custom_fields(ct);
              body.raw("}");
            }
            body.raw("]");
          } else if constexpr (std::is_same_v<T, ProgrammaticToolCallingTool>) {
            // {"type":"programmatic_tool_calling"} carries no extra options.
          }
        }, tool);
        if (nested_err) return nested_err;
        body.raw("}");
      }
      body.raw("]");
    }
    if (!request.modalities.empty()) {
      body.raw(",\"modalities\":[");
      for (std::size_t i = 0; i < request.modalities.size(); ++i) {
        if (i) body.raw(",");
        body.quoted(request.modalities[i] == OutputModality::Image ? "image" : "text");
      }
      body.raw("]");
    }
    if (request.image_config) {
      body.raw(",\"image_config\":");
      request_controls::write_image_config(body, *request.image_config);
    }
    if (!request.plugins.empty()) { body.raw(",\"plugins\":"); request_controls::write_plugins(body, request.plugins); }
    if (request.required_tool) {
      if (!tool_names.contains(*request.required_tool)) return invalid(reason::responses_request::required_tool_must_name_a_declared_client);
      body.raw(",\"tool_choice\":{\"type\":\"function\",\"name\":").quoted(*request.required_tool).raw("}");
    } else if (request.tool_choice) {
      body.raw(",\"tool_choice\":");
      write_tool_choice(body, *request.tool_choice, request.hosted_tools);
    }
    body.raw(",").quoted(descriptor.request_messages_member()).raw(":[");
    std::set<std::string_view> item_ids, call_ids, pending, computer_pending, video_metadata_pending, video_read_pending,
        custom_pending, apply_patch_pending, shell_pending, tool_search_pending, approval_requests;
    std::map<std::string_view, json::Value> call_callers;
    const bool computer = hosted_types.contains("computer") || hosted_types.contains("computer_use_preview");
    const bool client_video = video_read_tool && video_read_tool->execution == "client";
    bool input_comma = false;
    auto separator = [&] { if (input_comma) body.raw(","); input_comma = true; };
    auto write_caller = [&](std::string_view id) {
      if (auto found = call_callers.find(id); found != call_callers.end())
        body.raw(",\"caller\":").value(found->second, 3);
    };
    auto captured = [&](const Message& message, bool emit_items) -> std::optional<Error> {
        if (!pending.empty()) return invalid(reason::responses_request::client_tool_results_must_precede_the_next);
        std::map<std::string_view, const ToolCall*> calls;
        for (const auto& part : message.parts) {
          if (const auto* call = std::get_if<ToolCall>(&part); call && call->kind == ToolCallKind::ApprovalRequest && call->wire_type == "mcp_approval_request") {
            // Answered by Request::mcp_approvals, not by a tool result.
            approval_requests.insert(call->id);
          } else if (call) {
            const bool action = call->wire_type == "computer_call";
            const bool video_meta = call->wire_type == "video_metadata_call";
            const bool video_frames = call->wire_type == "video_read_call";
            const bool video = video_meta || video_frames;
            const bool custom_call = call->wire_type == "custom_tool_call";
            const bool patch_call = call->wire_type == "apply_patch_call";
            const bool shell_call = call->wire_type == "shell_call";
            const bool tsearch_call = call->wire_type == "tool_search_call";
            const bool known_client_type = call->wire_type == "function_call" || action || video ||
                                           custom_call || patch_call || shell_call || tsearch_call;
            if (call->kind != ToolCallKind::ClientExecuted || !known_client_type)
              return reason::error(ErrorKind::Unsupported, reason::responses_request::only_client_function_calls_authorize_tool);
            if (action && !computer) return invalid(reason::responses_request::captured_computer_call_requires_a_declared);
            if (video && !client_video) return invalid(reason::responses_request::captured_video_requires_client_tool);
            if (patch_call && !has_apply_patch) return invalid(reason::responses_request::captured_tool_call_requires_declared_tool);
            if (shell_call && !has_local_shell) return invalid(reason::responses_request::captured_tool_call_requires_declared_tool);
            if (tsearch_call && !has_client_tool_search) return invalid(reason::responses_request::captured_tool_call_requires_declared_tool);
            bool name_ok = action || video || patch_call || shell_call || tsearch_call;
            if (call->wire_type == "function_call" || custom_call) {
              const auto ns = call->wire_metadata ? call->wire_metadata->root().get("namespace") : json::Value{};
              const auto& top = custom_call ? custom_names : tool_names;
              const auto& scoped = custom_call ? ns_customs : ns_functions;
              if (ns.valid() && !ns.is_null()) {
                if (!ns.is_string() || ns.as_string().empty()) {
                  name_ok = false;
                } else {
                  const bool in_ns = scoped.contains(ns.as_string()) && scoped.at(ns.as_string()).contains(call->name);
                  name_ok = in_ns || has_client_tool_search;
                }
              } else {
                name_ok = top.contains(call->name) || has_client_tool_search;
              }
            }
            if (call->id.empty() || call->name.empty() || !name_ok || !call->input || !call->input->root().is_object() ||
                !call_ids.insert(call->id).second || !calls.emplace(call->id, call).second) return invalid(reason::responses_request::captured_client_call_has_invalid_or);
            pending.insert(call->id);
            if (action) computer_pending.insert(call->id);
            if (video_meta) video_metadata_pending.insert(call->id);
            if (video_frames) video_read_pending.insert(call->id);
            if (custom_call) custom_pending.insert(call->id);
            if (patch_call) apply_patch_pending.insert(call->id);
            if (shell_call) shell_pending.insert(call->id);
            if (tsearch_call) tool_search_pending.insert(call->id);
          } else if (!std::holds_alternative<Text>(part) && !std::holds_alternative<Refusal>(part) &&
              !std::holds_alternative<Reasoning>(part) && !std::holds_alternative<Opaque>(part) &&
              !std::holds_alternative<Media>(part)) {
            return reason::error(ErrorKind::Unsupported, reason::responses_request::foreign_or_invalid_part_cannot_be_replayed);
          }
        }
        // Keep the entire generation in its original order, including opaque
        // server items, reasoning, function item id/call_id and assistant phase.
        auto same_optional_string = [](json::Value a, json::Value b) {
          const bool a_set = a.valid() && !a.is_null();
          const bool b_set = b.valid() && !b.is_null();
          if (!a_set && !b_set) return true;
          if (!a_set || !b_set || !a.is_string() || !b.is_string()) return false;
          return !a.as_string().empty() && a.as_string() == b.as_string();
        };
        for (const auto item : message.wire_output->root().elements()) {
          if (!item.is_object() || !item.get("type").is_string()) return invalid(reason::responses_request::captured_output_item_must_have_a_type);
          const auto id = item.get("id");
          if (id.valid() && (!id.is_string() || id.as_string().empty() || !item_ids.insert(id.as_string()).second)) return invalid(reason::responses_request::captured_output_item_ids_must_be_unique_and);
          const auto item_type = item.get("type").as_string();
          if (item_type == "function_call") {
            const auto call_id = item.get("call_id"), name = item.get("name"), arguments = item.get("arguments");
            if (!id.is_string() || !call_id.is_string() || !name.is_string() || !arguments.is_string()) return invalid(reason::responses_request::captured_function_item_lacks_its_original);
            const auto found = calls.find(call_id.as_string());
            const auto call_ns = found != calls.end() && found->second->wire_metadata ? found->second->wire_metadata->root().get("namespace") : json::Value{};
            if (found == calls.end() || found->second->wire_type != item_type || found->second->name != name.as_string() ||
                !same_optional_string(item.get("namespace"), call_ns))
              return invalid(reason::responses_request::captured_function_item_lacks_unique_client);
            if (const auto caller = item.get("caller"); caller.is_object()) call_callers[call_id.as_string()] = caller;
            calls.erase(found);
          } else if (item_type == "custom_tool_call") {
            const auto call_id = item.get("call_id"), name = item.get("name"), input = item.get("input");
            if (!id.is_string() || !call_id.is_string() || !name.is_string() || !input.is_string())
              return invalid(reason::responses_request::captured_function_item_lacks_its_original);
            const auto found = calls.find(call_id.as_string());
            const auto call_ns = found != calls.end() && found->second->wire_metadata ? found->second->wire_metadata->root().get("namespace") : json::Value{};
            if (found == calls.end() || found->second->wire_type != item_type || found->second->name != name.as_string() ||
                !same_optional_string(item.get("namespace"), call_ns))
              return invalid(reason::responses_request::captured_function_item_lacks_unique_client);
            if (const auto caller = item.get("caller"); caller.is_object()) call_callers[call_id.as_string()] = caller;
            calls.erase(found);
          } else if (item_type == "computer_call" || item_type == "apply_patch_call" ||
                     (item_type == "shell_call" &&
                      ((item.get("environment").is_object() && item.get("environment").get("type").is_string() &&
                        item.get("environment").get("type").as_string() == "local") ||
                       ((!item.get("environment").valid() || item.get("environment").is_null()) && has_local_shell))) ||
                     (item_type == "tool_search_call" && item.get("execution").is_string() &&
                      item.get("execution").as_string() == "client") ||
                     ((item_type == "video_metadata_call" || item_type == "video_read_call") &&
                      item.get("execution").is_string() && item.get("execution").as_string() == "client")) {
            const auto call_id = item.get("call_id");
            const auto found = call_id.is_string() ? calls.find(call_id.as_string()) : calls.end();
            if (!id.is_string() || found == calls.end() || found->second->wire_type != item_type) return invalid(reason::responses_request::captured_function_item_lacks_unique_client);
            if (const auto caller = item.get("caller"); caller.is_object()) call_callers[call_id.as_string()] = caller;
            calls.erase(found);
          } else if (item_type == "mcp_approval_request" && id.is_string()) {
            approval_requests.insert(id.as_string());
          }
          if (emit_items) { separator(); body.value(item, 2); }
        }
        if (!calls.empty()) return invalid(reason::responses_request::captured_function_call_is_missing_its_output);
        return std::nullopt;
    };
    if (!request.previous_response_history.empty())
      if (auto error = captured(request.previous_response_history.back(), false)) return error;
    for (const auto& message : request.messages) {
      if (message.native) {
        if (auto error = captured(message, true)) return error;
      } else {
        if (message.parts.empty()) return invalid(reason::responses_request::plain_input_messages_require_content);
        const auto role = role_name(message.role);
        const bool results = std::holds_alternative<ToolResult>(message.parts.front());
        if (results) {
          if (message.role != Role::Tool && message.role != Role::User) return invalid(reason::responses_request::tool_results_require_tool_or_user_role);
          for (const auto& part : message.parts) {
            const auto* tool_result = std::get_if<ToolResult>(&part);
            if (!tool_result || tool_result->tool_use_id.empty() || pending.erase(tool_result->tool_use_id) != 1) return invalid(reason::responses_request::tool_result_lacks_exactly_one_pending_client);
            if (apply_patch_pending.erase(tool_result->tool_use_id)) {
              if (!tool_result->content_parts.empty()) return invalid(reason::responses_request::apply_patch_result_forbids_parts);
              separator();
              body.raw("{\"type\":\"apply_patch_call_output\",\"call_id\":").quoted(tool_result->tool_use_id)
                  .raw(",\"status\":").quoted(tool_result->is_error ? "failed" : "completed");
              if (!tool_result->content.empty()) body.raw(",\"output\":").quoted(tool_result->content);
              write_caller(tool_result->tool_use_id);
              body.raw("}");
              continue;
            }
            if (tool_result->is_error) return reason::error(ErrorKind::Unsupported, reason::responses_request::responses_tool_results_have_no_typed_is);
            if (computer_pending.erase(tool_result->tool_use_id)) {
              // A computer action answers with one screenshot, and optionally the acknowledged safety checks.
              if (tool_result->content_parts.size() != 1 || !std::holds_alternative<Media>(tool_result->content_parts.front()) ||
                  std::get<Media>(tool_result->content_parts.front()).kind != MediaKind::Image)
                return invalid(reason::responses_request::a_computer_call_result_is_one_screenshot_image);
              std::optional<json::Document> extra;
              if (!tool_result->content.empty()) {
                auto parsed = json::parse(tool_result->content, {resources.request_bytes, resources.json_depth});
                auto* doc = std::get_if<json::Document>(&parsed);
                if (!doc || !doc->root().is_object() || doc->root().size() != 1 || !doc->root().get("acknowledged_safety_checks").is_array())
                  return invalid(reason::responses_request::a_computer_call_result_s_content_may_only);
                extra = std::move(*doc);
              }
              const auto& shot = std::get<Media>(tool_result->content_parts.front());
              separator(); body.raw("{\"type\":\"computer_call_output\",\"call_id\":").quoted(tool_result->tool_use_id)
                  .raw(",\"output\":{\"type\":\"computer_screenshot\",");
              if (shot.source == MediaSource::File) body.raw("\"file_id\":").quoted(shot.reference);
              else if (shot.source == MediaSource::Url) body.raw("\"image_url\":").quoted(shot.reference);
              else { body.raw("\"image_url\":"); media_input::data_uri(body, shot); }
              body.raw("}");
              if (extra) body.raw(",\"acknowledged_safety_checks\":").value(extra->root().get("acknowledged_safety_checks"), 3);
              body.raw("}");
              continue;
            }
            const bool video_meta = video_metadata_pending.erase(tool_result->tool_use_id) > 0;
            const bool video_read = !video_meta && video_read_pending.erase(tool_result->tool_use_id) > 0;
            if (video_meta || video_read) {
              if (!tool_result->content_parts.empty()) return invalid(reason::responses_request::video_call_result_forbids_parts);
              std::optional<json::Document> parsed_output;
              auto parsed = json::parse(tool_result->content, {resources.request_bytes, resources.json_depth});
              if (const auto* parse_error = std::get_if<json::ParseError>(&parsed);
                  parse_error && (parse_error->code == json::ParseCode::SizeExceeded ||
                                  parse_error->code == json::ParseCode::DepthExceeded))
                return limit_error();
              if (auto* doc = std::get_if<json::Document>(&parsed);
                  doc && (doc->root().is_object() || doc->root().is_array()))
                parsed_output = std::move(*doc);
              separator();
              body.raw("{\"type\":").quoted(video_meta ? "video_metadata_call_output" : "video_read_call_output")
                  .raw(",\"call_id\":").quoted(tool_result->tool_use_id)
                  .raw(",\"execution\":\"client\"");
              if (video_read) body.raw(",\"status\":\"completed\"");
              body.raw(",\"output\":");
              if (parsed_output) body.value(parsed_output->root(), 3);
              else body.quoted(tool_result->content);
              body.raw("}");
              continue;
            }
            if (shell_pending.erase(tool_result->tool_use_id)) {
              if (!tool_result->content_parts.empty()) return invalid(reason::responses_request::shell_call_result_invalid);
              auto parsed = json::parse(tool_result->content, {resources.request_bytes, resources.json_depth});
              if (const auto* parse_error = std::get_if<json::ParseError>(&parsed);
                  parse_error && (parse_error->code == json::ParseCode::SizeExceeded ||
                                  parse_error->code == json::ParseCode::DepthExceeded))
                return limit_error();
              auto* doc = std::get_if<json::Document>(&parsed);
              if (!doc) return invalid(reason::responses_request::shell_call_result_invalid);
              const auto root = doc->root();
              json::Value outputs;
              std::optional<std::uint64_t> max_len;
              if (root.is_array()) {
                outputs = root;
              } else if (root.is_object() && root.get("output").is_array()) {
                outputs = root.get("output");
                std::size_t expected_keys = 1u;
                if (const auto ml = root.get("max_output_length"); ml.valid()) {
                  expected_keys = 2u;
                  if (!ml.is_null()) {
                    if (!ml.is_uint() || ml.as_uint() == 0) return invalid(reason::responses_request::shell_call_result_invalid);
                    max_len = ml.as_uint();
                  }
                }
                if (root.size() != expected_keys) return invalid(reason::responses_request::shell_call_result_invalid);
              } else {
                return invalid(reason::responses_request::shell_call_result_invalid);
              }
              separator();
              body.raw("{\"type\":\"shell_call_output\",\"call_id\":").quoted(tool_result->tool_use_id)
                  .raw(",\"output\":").value(outputs, 3);
              if (max_len) body.raw(",\"max_output_length\":").raw(std::to_string(*max_len));
              write_caller(tool_result->tool_use_id);
              body.raw("}");
              continue;
            }
            if (tool_search_pending.erase(tool_result->tool_use_id)) {
              if (!tool_result->content_parts.empty()) return invalid(reason::responses_request::tool_search_result_invalid);
              auto parsed = json::parse(tool_result->content, {resources.request_bytes, resources.json_depth});
              if (const auto* parse_error = std::get_if<json::ParseError>(&parsed);
                  parse_error && (parse_error->code == json::ParseCode::SizeExceeded ||
                                  parse_error->code == json::ParseCode::DepthExceeded))
                return limit_error();
              auto* doc = std::get_if<json::Document>(&parsed);
              if (!doc) return invalid(reason::responses_request::tool_search_result_invalid);
              const auto root = doc->root();
              json::Value tools_val;
              if (root.is_array()) tools_val = root;
              else if (root.is_object() && root.size() == 1 && root.get("tools").is_array()) tools_val = root.get("tools");
              else return invalid(reason::responses_request::tool_search_result_invalid);
              separator();
              body.raw("{\"type\":\"tool_search_output\",\"call_id\":").quoted(tool_result->tool_use_id)
                  .raw(",\"execution\":\"client\",\"status\":\"completed\",\"tools\":").value(tools_val, 3);
              write_caller(tool_result->tool_use_id);
              body.raw("}");
              continue;
            }
            if (!tool_result->content_parts.empty() && !tool_result->content.empty())
              return invalid(reason::responses_request::tool_result_content_and_content_parts_are);
            const bool is_custom_output = custom_pending.erase(tool_result->tool_use_id) > 0;
            separator();
            body.raw("{\"type\":").quoted(is_custom_output ? "custom_tool_call_output" : "function_call_output")
                .raw(",\"call_id\":").quoted(tool_result->tool_use_id).raw(",\"output\":");
            if (tool_result->content_parts.empty()) body.quoted(tool_result->content);
            else {
              body.raw("["); bool nested_comma = false;
              for (const auto& nested : tool_result->content_parts) {
                if (nested_comma) body.raw(",");
                nested_comma = true;
                if (const auto* text = std::get_if<Text>(&nested))
                  body.raw("{\"type\":\"input_text\",\"text\":").quoted(text->value).raw("}");
                else write_media(body, std::get<Media>(nested), router, video_read_tool);
                if (!body.ok()) return limit_error();
              }
              body.raw("]");
            }
            write_caller(tool_result->tool_use_id);
            body.raw("}");
          }
        } else {
          if (role.empty() || !pending.empty()) return invalid(reason::responses_request::plain_input_role_or_pending_client_tool);
          separator(); body.raw("{\"role\":").quoted(role).raw(",\"content\":[");
          bool comma = false;
          for (const auto& part : message.parts) {
            if (comma) body.raw(",");
            comma = true;
            if (const auto* text = std::get_if<Text>(&part)) {
              body.raw("{\"type\":\"input_text\",\"text\":").quoted(text->value).raw("}");
            } else if (const auto* media = std::get_if<Media>(&part)) {
              write_media(body, *media, router, video_read_tool);
            } else return reason::error(ErrorKind::Unsupported, reason::responses_request::plain_responses_input_supports_typed_text);
            if (!body.ok()) return limit_error();
          }
          body.raw("]}");
        }
      }
      if (!body.ok()) return limit_error();
    }
    if (!pending.empty()) return invalid(reason::responses_request::all_client_function_calls_require_results);
    for (const auto& approval : request.mcp_approvals) {
      if (!request.previous_response_id && !approval_requests.contains(approval.request_id))
        return invalid(reason::responses_request::an_mcp_approval_answers_a_captured_approval);
      separator(); body.raw("{\"type\":\"mcp_approval_response\",\"approval_request_id\":").quoted(approval.request_id)
          .raw(",\"approve\":").raw(approval.approve ? "true" : "false");
      if (approval.reason) body.raw(",\"reason\":").quoted(*approval.reason);
      body.raw("}");
    }
    body.raw("]");
    request_controls::write_extensions(body, request.extensions);
    body.raw("}");
    if (!body.ok()) return limit_error();
    return std::nullopt;
  };
  json::BoundedWriter measured({resources.request_bytes, resources.json_depth});
  if (auto error = build(measured)) return *error;
  result.body.reserve(measured.size());
  json::BoundedWriter body({measured.size(), resources.json_depth}, &result.body);
  if (auto error = build(body)) return *error;
  result.context = std::move(context);
  result.max_output_tokens = effective.max_output_tokens;
  result.cache_marks = mark_report;
  if (request.reasoning && request.reasoning->persistent_deadline) {
    result.model_invocation_limit.reset();
  } else if (!request.hosted_tools.empty()) {
    if (!request.max_tool_calls || *request.max_tool_calls == std::numeric_limits<std::uint64_t>::max())
      result.model_invocation_limit.reset();
    else result.model_invocation_limit = *request.max_tool_calls + 1;
  }
  return result;
}
} // namespace sp::responses
