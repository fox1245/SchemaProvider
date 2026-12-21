#pragma once
#include "core/value.h"
#include "core/request_controls.h"
#include "descriptor/descriptor.h"
#include <utility>

namespace sp::responses {
struct ToolDefinition {
  std::string name, description;
  std::shared_ptr<const json::Document> parameters;
  std::optional<bool> strict;
  std::optional<bool> defer_loading;
  std::vector<std::string> allowed_callers{};
  std::optional<bool> async{};
  std::shared_ptr<const json::Document> output_schema{};
};
struct ReasoningOptions {
  std::optional<std::string> effort, summary;
  std::optional<std::string> persistent_deadline, context, mode;
};
// The service's enumerations (sizes, qualities, environments, ...) are sent as given: the SDK checks their
// syntax, and the service decides which values a model accepts.
struct ApproximateLocation { std::optional<std::string> city, country, region, timezone; };
struct WebSearchImageSettings {
  std::optional<bool> caption{};
  std::optional<std::uint32_t> max_results{};
};
struct WebSearchTool {
  std::vector<std::string> allowed_domains;  // filters.allowed_domains
  std::optional<ApproximateLocation> user_location;
  std::optional<std::string> search_context_size;
  std::optional<bool> external_web_access;
  std::vector<std::string> search_content_types{};
  std::optional<WebSearchImageSettings> image_settings{};
};
struct ImageGenerationSvg {
  std::optional<std::string> model{}, reasoning_effort{};
};
struct ImageGenerationTool {
  std::optional<std::string> size, quality, output_format;
  std::optional<std::string> model, action, background, moderation, input_fidelity;
  std::optional<std::uint32_t> output_compression, partial_images;
  // input_image_mask, for an edit.
  std::optional<std::string> mask_file_id, mask_image_url;
  std::optional<std::string> complexity{};
  std::optional<std::uint32_t> frame_count{}, frame_duration_ms{};
  std::optional<ImageGenerationSvg> svg{};
};
struct FileSearchRankingOptions {
  std::optional<std::string> ranker{};
  std::optional<double> score_threshold{};
  std::optional<double> hybrid_embedding_weight{}, hybrid_text_weight{};
};
struct FileSearchTool {
  std::vector<std::string> vector_store_ids;
  std::optional<std::uint32_t> max_num_results;
  std::shared_ptr<const json::Document> filters{};
  std::optional<FileSearchRankingOptions> ranking_options{};
};
struct ToolSearchTool {
  std::optional<std::string> execution{};  // "server" | "client"
  std::optional<std::string> description{};
  std::shared_ptr<const json::Document> parameters{};
};
// A secret injected for one allow-listed domain. The value is sent but never bound to replay.
struct DomainSecret { std::string domain, name, value; };
struct ContainerNetworkPolicy {
  bool disabled = false;
  std::vector<std::string> allowed_domains;
  std::vector<DomainSecret> domain_secrets;
};
struct SkillReference {
  std::string skill_id;
  std::optional<std::string> version{};
};
struct InlineSkill {
  std::string name, description, data;
  std::string media_type = "application/zip";
};
struct LocalSkill { std::string name, description, path; };
struct LocalEnvironment { std::vector<LocalSkill> skills{}; };
struct ContainerReferenceEnvironment { std::string container_id; };
struct ContainerAutoEnvironment {
  std::vector<SkillReference> skills;
  std::vector<InlineSkill> inline_skills{};
  std::vector<std::string> file_ids{};
  std::optional<std::string> memory_limit{};
  std::optional<ContainerNetworkPolicy> network_policy{};
};
struct ShellTool {
  ContainerAutoEnvironment environment;
  std::optional<ContainerReferenceEnvironment> container_reference{};
  std::optional<LocalEnvironment> local_environment{};
  std::vector<std::string> allowed_callers{};
};
// code_interpreter: an existing container by id, or else an automatic one with these settings.
struct CodeInterpreterTool {
  std::optional<std::string> container_id;
  std::vector<std::string> file_ids;
  std::optional<std::string> memory_limit;  // "1g", "4g", ...
  std::optional<ContainerNetworkPolicy> network_policy;
  std::vector<std::string> allowed_callers{};
};
struct McpToolFilter { std::vector<std::string> tool_names; std::optional<bool> read_only; };
// A remote MCP server, or a connector or tunnel, whose tools the service calls. Exactly one of server_url,
// connector_id and tunnel_id. The authorization and header values are credentials: they are sent but never bound.
struct McpTool {
  std::string server_label;
  std::optional<std::string> server_url, connector_id, tunnel_id;
  std::optional<std::string> authorization;
  std::vector<std::pair<std::string, std::string>> headers;
  std::optional<McpToolFilter> allowed_tools;
  // "always" or "never"; or else the filters of tools that always or never need approval.
  std::optional<std::string> require_approval;
  std::optional<McpToolFilter> approval_always, approval_never;
  std::optional<std::string> server_description;
  std::optional<bool> defer_loading;
  std::vector<std::string> allowed_callers{};
};
// The model acts on a computer through computer_call items: the caller performs the actions and answers each with
// a ToolResult holding a screenshot. `computer` has no settings; `computer_use_preview` names the display.
struct ComputerTool {};
struct ComputerUsePreviewTool { std::string environment; std::uint32_t display_width = 0, display_height = 0; };
// A server tool OpenRouter runs (openrouter:web_search, openrouter:datetime, openrouter:image_generation, ...),
// sent with its parameters object as given. Declared OpenRouter origins only.
struct OpenRouterServerTool { std::string type; std::shared_ptr<const json::Document> parameters; };
// A hosted tool the SDK has no struct for: its type and its other members. The policy must admit the type as a
// generic server tool and declare the schema of those members (#32), so a new provider tool needs a data update, not
// an SDK release, and nothing the policy does not name is sent.
struct GenericHostedTool { std::string type; std::shared_ptr<const json::Document> options; };
// Persistent reasoning clock tool: {"type": "clock"}.
struct ClockTool {};
// Video reading tool: {"type": "video_read", "execution": "server" | "client"}.
struct VideoReadTool {
  std::string execution = "server";
};
// Free-form custom tool (`type: "custom"`), optional text or grammar format.
struct CustomToolFormat {
  std::string type = "text";  // "text" | "grammar"
  std::string syntax{};       // "lark" | "regex" (grammar only)
  std::string definition{};   // grammar only
};
struct CustomTool {
  std::string name, description{};
  std::optional<CustomToolFormat> format{};
  std::optional<bool> defer_loading{};
  std::optional<bool> async{};
  std::vector<std::string> allowed_callers{};
};
// Unified-diff file editing tool (`type: "apply_patch"`).
struct ApplyPatchTool {
  std::vector<std::string> allowed_callers{};
};
// Namespace grouping functions/custom tools under a shared prefix (`type: "namespace"`).
struct NamespaceTool {
  std::string name, description;
  std::vector<ToolDefinition> functions{};
  std::vector<CustomTool> custom_tools{};
};
// Hosted V8 programmatic tool orchestration (`type: "programmatic_tool_calling"`).
struct ProgrammaticToolCallingTool {};
// New alternatives go at the end: the configuration digest binds the index.
using HostedTool = std::variant<WebSearchTool, ImageGenerationTool, FileSearchTool, ToolSearchTool, ShellTool,
                                CodeInterpreterTool, McpTool, ComputerTool, ComputerUsePreviewTool, OpenRouterServerTool,
                                GenericHostedTool, ClockTool, VideoReadTool,
                                CustomTool, ApplyPatchTool, NamespaceTool, ProgrammaticToolCallingTool>;
// The type a hosted tool has on the wire, which its per-use fee is listed under in the catalogue (`tool:<type>`). The
// view borrows from the tool.
std::string_view tool_type(const HostedTool&) noexcept;
// The answer to an mcp_approval_request item of an earlier response.
struct McpApproval { std::string request_id; bool approve = false; std::optional<std::string> reason; };
// What the model may call (`tool_choice`). Auto, Required and None stand alone, or Auto and Required come with
// `allowed`, the declared tools the model is limited to: Auto lets it pick one of them or answer, Required makes it
// call one. Function, Hosted, Mcp and Custom name one declared tool. New values go at the end.
enum class ToolChoiceMode { Auto, Required, None, Function, Hosted, Mcp, Custom };
// What an allowed tool names, always a tool the request declares: a function or custom tool by its name, an MCP
// server by its label, a hosted tool by its type. New values go at the end.
enum class AllowedToolKind { Function, Mcp, Hosted, Custom };
struct AllowedTool { AllowedToolKind kind = AllowedToolKind::Function; std::string name; };
struct ToolChoice {
  ToolChoiceMode mode = ToolChoiceMode::Auto;
  // Function: the function's name. Hosted: the hosted tool's type. Mcp: the MCP server's label.
  std::string name;
  // Mcp only: one tool of that server; unset lets the model pick among the server's tools.
  std::optional<std::string> mcp_tool;
  // Auto and Required only: at least one tool, each named once.
  std::optional<std::vector<AllowedTool>> allowed;
};
// OpenRouter image output: Image in modalities, with Text when text is wanted too.
enum class OutputModality { Text, Image };
enum class Verbosity { Low, Medium, High };
enum class Truncation { Disabled, Auto };
enum class Lifecycle : std::uint8_t { Create, Get, Cancel, Delete };
enum class Include {
  ReasoningEncryptedContent, WebSearchSources, FileSearchResults,
  MessageOutputTextLogprobs, ComputerCallOutputImageUrl, CodeInterpreterCallOutputs
};
struct Request {
  std::string model, account_scope, instructions;
  std::vector<sp::Message> messages;
  std::vector<ToolDefinition> tools;
  std::optional<uint64_t> max_output_tokens;
  std::optional<ReasoningOptions> reasoning;
  std::optional<std::string> required_tool;
  std::optional<std::string> service_tier;
  std::optional<double> temperature, top_p;
  std::optional<bool> store;
  std::optional<sp::ResponseFormat> response_format;
  std::optional<sp::OpenRouterRouting> provider;
  std::vector<HostedTool> hosted_tools;
  std::optional<std::uint64_t> max_tool_calls;
  // Bounded provider-held cursor; messages contains only new input. A cursor
  // alone admits text/image input, not client tool-result or NativeReplay authority.
  std::optional<std::string> previous_response_id;
  // To authorize tool results, supply the original prefix plus the authentic
  // terminal response, or one authentic in-process cursor-produced response.
  // The last response id must equal the cursor. This history is never sent.
  std::vector<sp::Message> previous_response_history;
  std::optional<bool> parallel_tool_calls;
  std::optional<Verbosity> verbosity;
  std::optional<Truncation> truncation;
  // Absent keeps reasoning.encrypted_content; an explicit empty vector sends [].
  std::optional<std::vector<Include>> include;
  // Include selections by name beyond the typed ones (dotted tokens such as "message.output_text.logprobs"), sent
  // after them.
  std::vector<std::string> include_names;
  // Declared OpenRouter origins only.
  std::vector<OutputModality> modalities;
  std::optional<sp::OpenRouterImageConfig> image_config;
  std::vector<sp::OpenRouterPlugin> plugins;
  // Top-level members the policy admits for this origin (#32), sent as given after the typed ones.
  std::shared_ptr<const json::Document> extensions;
  // Sent as mcp_approval_response input items after the messages. Each answers an mcp_approval_request in the
  // captured history, or of the response that previous_response_id continues.
  std::vector<McpApproval> mcp_approvals;
  // What the model may call. `required_tool` stays the short form of a Function choice; setting both is refused. Like
  // `required_tool`, it is a choice of one turn and is not bound into native replay.
  std::optional<ToolChoice> tool_choice;
  // Run as a background response (POST /v1/responses with background: true).
  std::optional<bool> background;
  // Create runs a response; Get, Cancel and Delete operate on `response_id` with empty messages and no stream.
  Lifecycle lifecycle = Lifecycle::Create;
  std::string response_id;

  static Request simple(std::string model_name, std::string user_prompt,
                        std::optional<uint64_t> max_tokens = std::nullopt,
                        std::string system_instructions = {}) {
    Request request;
    request.model = std::move(model_name);
    request.instructions = std::move(system_instructions);
    request.messages.push_back(sp::Message::user_text(std::move(user_prompt)));
    request.max_output_tokens = max_tokens;
    return request;
  }
  static Request simple(std::string model_name, std::vector<sp::Message> history,
                        std::optional<uint64_t> max_tokens = std::nullopt,
                        std::string system_instructions = {}) {
    Request request;
    request.model = std::move(model_name);
    request.instructions = std::move(system_instructions);
    request.messages = std::move(history);
    request.max_output_tokens = max_tokens;
    return request;
  }
};
struct EncodedRequest {
  std::string method, path;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::shared_ptr<const NativeContext> context;
  std::optional<std::uint64_t> max_output_tokens{};
  std::optional<std::uint64_t> model_invocation_limit{1};
  // The cache marks of the messages' parts are dropped here and reported (core/cache_marks.h).
  CacheMarkReport cache_marks{};
};
using EncodeResult = std::variant<EncodedRequest, Error>;
EncodeResult encode(const descriptor::ValidatedDescriptor&, const Request&, bool streaming);
} // namespace sp::responses
