#include "core/native.h"
#include "core/interface_contract.h"
#include "core/native_archive_custody_internal.h"
#include "core/native_testing.h"
#include "crypto/crypto.h"
#include "json/json.h"
#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <span>
#include <type_traits>

namespace sp {
namespace {
using Digest = std::array<unsigned char, 32>;
struct Domains {
  std::string_view family, origin, content, prefix, output;
};
const Domains* domains(std::string_view family) {
  static constexpr Domains values[]{
      {"anthropic.messages", "sp.messages.origin.v1", "sp.messages.content.v1", "sp.messages.prefix.v1", "sp.messages.output.v1"},
      {"openai.responses", "sp.responses.origin.v1", "sp.responses.content.v1", "sp.responses.prefix.v1", "sp.responses.output.v1"},
      {"google.generate", "sp.gemini.origin.v1", "sp.gemini.content.v1", "sp.gemini.prefix.v1", "sp.gemini.output.v1"},
      {"google.interactions", "sp.interactions.origin.v1", "sp.interactions.content.v1", "sp.interactions.prefix.v1", "sp.interactions.output.v1"},
      {"openai.chat", "sp.chat.origin.v1", "sp.chat.content.v1", "sp.chat.prefix.v1", "sp.chat.output.v1"}};
  for (const auto& value : values) if (value.family == family) return &value;
  return nullptr;
}
// Domain-separated, typed, length-prefixed values avoid delimiter collisions.
// Digests are implementation-private and grant no provenance.
class Hash {
 public:
  explicit Hash(const descriptor::CodecResources& limits) : limits_(limits) {}
  void bytes(const void* data, size_t size) {
    if (!valid_ || size > limits_.native_bytes - consumed_) { valid_ = false; return; }
    consumed_ += size;
    context_.update(data, size);
  }
  void number(uint64_t value) {
    unsigned char data[8];
    for (unsigned i = 0; i < 8; ++i) data[7 - i] = static_cast<unsigned char>(value >> (8 * i));
    bytes(data, sizeof data);
  }
  void text(std::string_view value) { number(value.size()); bytes(value.data(), value.size()); }
  void document(const std::shared_ptr<const json::Document>& document) {
    number(document ? 1 : 0);
    if (document) value(document->root(), 0);
  }
  // Inline images without a name, identity or transcript keep their original digest layout, so
  // histories sealed before typed media verify unchanged. Every other media shape binds all of
  // its fields behind an empty MIME marker (an original image always carries a MIME type).
  void media(const Media& m) {
    if (m.kind == MediaKind::Image && m.source == MediaSource::Inline && m.name.empty() && m.id.empty() &&
        m.transcript.empty() && m.reference.empty()) {
      text(m.mime); number(m.data != nullptr); if (m.data) text(*m.data);
      number(static_cast<uint64_t>(m.detail));
      return;
    }
    text(""); number(static_cast<uint64_t>(m.kind)); number(static_cast<uint64_t>(m.source)); text(m.mime);
    number(m.data != nullptr); if (m.data) text(*m.data);
    text(m.reference); text(m.name); number(static_cast<uint64_t>(m.detail)); text(m.id); text(m.transcript);
  }
  void value(json::Value v, size_t depth) {
    if (depth > limits_.native_depth || !v.valid()) { valid_ = false; return; }
    if (v.is_null()) number(0);
    else if (v.is_bool()) { number(1); number(v.as_bool()); }
    else if (v.is_string()) { number(2); text(v.as_string()); }
    else if (v.is_uint()) { number(3); number(v.as_uint()); }
    else if (v.is_int()) { number(4); number(static_cast<uint64_t>(v.as_int())); }
    else if (v.is_number()) { number(5); number(std::bit_cast<uint64_t>(v.as_double())); }
    else if (v.is_array()) {
      number(6); number(v.size());
      if (v.size() > limits_.native_members) { valid_ = false; return; }
      for (auto element : v.elements()) { if (!valid_) break; value(element, depth + 1); }
    } else if (v.is_object()) {
      number(7); number(v.size());
      if (v.size() > limits_.native_members) { valid_ = false; return; }
      // Zero or one member is already in canonical order.
      if (v.size() < 2) {
        for (auto member : v.members()) { if (!valid_) break; text(member.key); value(member.value, depth + 1); }
        return;
      }
      auto hash_members = [&](std::span<json::Member> members) {
        std::sort(members.begin(), members.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
        for (auto member : members) { if (!valid_) break; text(member.key); value(member.value, depth + 1); }
      };
      if (v.size() <= 8) {
        std::array<json::Member, 8> storage;
        size_t count = 0;
        for (auto member : v.members()) storage[count++] = member;
        hash_members({storage.data(), count});
      } else {
        std::vector<json::Member> members; members.reserve(v.size());
        for (auto member : v.members()) members.push_back(member);
        hash_members(members);
      }
    } else valid_ = false;
  }
  void message(const Message& message, std::string_view output_domain) {
    text(message.id); number(static_cast<uint64_t>(message.role)); number(message.parts.size());
    for (const auto& part : message.parts) {
      if (!valid_) break;
      std::visit([&](const auto& p) {
        using P = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<P, ToolResult>)
          number(p.content_parts.empty() ? part.index() : 13);
        else number(part.index());
        if constexpr (std::is_same_v<P, Text>) text(p.value);
        else if constexpr (std::is_same_v<P, Refusal>) { text(p.text); text(p.raw_code); }
        else if constexpr (std::is_same_v<P, ToolCall> || std::is_same_v<P, InvalidToolCall>) {
          text(p.id); text(p.name); number(static_cast<uint64_t>(p.kind));
          text(p.wire_type); document(p.wire_metadata);
          if constexpr (std::is_same_v<P, ToolCall>) document(p.input);
          else { text(p.raw_fragment); number(static_cast<uint64_t>(p.reason)); }
        } else if constexpr (std::is_same_v<P, Thinking>) {
          text(p.text); number(p.signature.has_value()); if (p.signature) text(*p.signature);
        } else if constexpr (std::is_same_v<P, RedactedThinking>) text(p.data);
        else if constexpr (std::is_same_v<P, ServerToolResult>) { text(p.tool_use_id); text(p.wire_type); document(p.content); }
        else if constexpr (std::is_same_v<P, ToolResult>) {
          text(p.tool_use_id); text(p.content); number(p.is_error); number(p.host.has_value());
          if (p.host) { text(p.host->name); text(p.host->status); number(p.host->retryable); number(p.host->effect_uncertain); }
          if (!p.content_parts.empty()) {
            if (p.content_parts.size() > limits_.native_members) { valid_ = false; return; }
            number(p.content_parts.size());
            for (const auto& nested : p.content_parts) {
              if (!valid_) break;
              number(nested.index());
              if (const auto* t = std::get_if<Text>(&nested)) text(t->value);
              else if (const auto* o = std::get_if<Opaque>(&nested)) { text(o->wire_type); document(o->wire_metadata); }
              else {
                const auto& m = std::get<Media>(nested);
                number(static_cast<uint64_t>(m.kind)); number(static_cast<uint64_t>(m.source)); text(m.mime);
                number(m.data != nullptr); if (m.data) text(*m.data);
                text(m.reference); text(m.name); number(static_cast<uint64_t>(m.detail)); text(m.id); text(m.transcript);
              }
            }
          }
        }
        else if constexpr (std::is_same_v<P, Reasoning>) {
          text(p.id); number(p.summary.size()); for (const auto& s : p.summary) text(s);
          number(p.encrypted_content.has_value()); if (p.encrypted_content) text(*p.encrypted_content);
          number(p.status.has_value()); if (p.status) text(*p.status);
          number(p.content.size()); for (const auto& s : p.content) text(s);
        } else if constexpr (std::is_same_v<P, Opaque>) { text(p.wire_type); document(p.wire_metadata); }
        else if constexpr (std::is_same_v<P, Media>) {
          media(p);
        } else if constexpr (std::is_same_v<P, Thought>) {
          number(p.summary.size());
          for (const auto& summary : p.summary) { if (!valid_) break; text(summary); }
          number(p.signature.has_value()); if (p.signature) text(*p.signature);
        } else valid_ = false;
      }, part);
    }
    // No native array leaves established Messages content bytes unchanged.
    // The full ordered group also binds signatures on nonthinking Google parts.
    if (message.wire_output) { text(output_domain); document(message.wire_output); }
  }
  bool finish(Digest& digest) {
    if (!valid_) return false;
    digest = context_.finish();
    return true;
  }
 private:
  const descriptor::CodecResources& limits_;
  crypto::Sha256 context_;
  size_t consumed_ = 0;
  bool valid_ = true;
};
std::string lower(std::string_view text) {
  std::string result(text);
  for (char& c : result) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return result;
}
bool origin_digest(const descriptor::ValidatedDescriptor& descriptor, Digest& digest) {
  const auto* domain = domains(descriptor.family());
  if (!domain) return false;
  const bool messages = descriptor.family() == "anthropic.messages";
  Hash hash(descriptor.policy()->resources()); hash.text(domain->origin);
  hash.text(descriptor.policy()->identity());
  hash.text(descriptor.family()); hash.text(descriptor.id()); hash.text(descriptor.base_url());
  if (descriptor.family() == "google.generate") {
    // Both literal endpoints bind the surface; transport mode is not lineage.
    hash.text(descriptor.path(false)); hash.text(descriptor.path(true));
  }
  hash.text(descriptor.request_model_member()); hash.text(descriptor.request_messages_member());
  hash.text(descriptor.request_stream_member()); hash.text(descriptor.max_output_tokens_member());
  hash.number(descriptor.usage_path().size());
  for (const auto& segment : descriptor.usage_path()) hash.text(segment);
  hash.number(descriptor.stop_mappings().size());
  for (const auto& [raw, kind] : descriptor.stop_mappings()) { hash.text(raw); hash.number(static_cast<uint64_t>(kind)); }
  std::vector<std::pair<std::string, std::string_view>> headers;
  headers.reserve(descriptor.headers().size());
  for (const auto& [name, value] : descriptor.headers()) {
    auto key = lower(name);
    if (key != "accept" && key != "content-type" && (!messages || key != "anthropic-version")) headers.emplace_back(std::move(key), value);
  }
  std::sort(headers.begin(), headers.end());
  hash.number(headers.size());
  for (const auto& [key, value] : headers) { hash.text(key); hash.text(value); }
  if (messages) {
    std::string_view version = *descriptor.family_policy().header_version;
    for (const auto& [name, value] : descriptor.headers()) if (lower(name) == "anthropic-version") version = value;
    hash.text("anthropic-version"); hash.text(version);
  }
  return hash.finish(digest);
}
void effective_digest(Hash& hash, const descriptor::EffectiveChoices& choices) {
  auto integer = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.number(*value); };
  auto text = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.text(*value); };
  auto number = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.number(std::bit_cast<uint64_t>(*value)); };
  // Generation cap governs this dispatch's resource admission, not consumption
  // of already-sealed history. Reasoning budget and every lineage control remain
  // bound; the encoded request separately retains its actual generation cap.
  integer(choices.thinking_budget);
  integer(choices.include_thoughts); integer(choices.thinking_summaries);
  hash.number(choices.reasoning_enabled);
  if (choices.reasoning_enabled) { text(choices.reasoning_effort); text(choices.reasoning_summary); }
  text(choices.thinking_level); text(choices.service_tier);
  number(choices.temperature); number(choices.top_p);
}
void routing_digest(Hash& hash, const std::optional<OpenRouterRouting>& routing) {
  hash.number(routing.has_value());
  if (!routing) return;
  auto boolean = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.number(*value); };
  auto list = [&](const auto& values) {
    hash.number(values.size());
    for (const auto& value : values) hash.text(value);
  };
  boolean(routing->zdr); boolean(routing->allow_fallbacks); boolean(routing->require_parameters);
  list(routing->only); list(routing->order); list(routing->ignore);
  hash.number(routing->data_collection.has_value());
  if (routing->data_collection) hash.text(*routing->data_collection);
  // A price ceiling narrows the endpoints the gateway may choose, so it joins the routing
  // binding behind its own marker. Routing without one keeps its earlier digest, and
  // histories sealed before max_price existed still verify.
  if (const auto& price = routing->max_price) {
    hash.text("sp.openrouter.max_price.v1");
    for (const auto* amount : {&price->prompt_nano_usd, &price->completion_nano_usd, &price->image_nano_usd,
                               &price->audio_nano_usd, &price->request_nano_usd}) {
      hash.number(amount->has_value());
      if (*amount) hash.number(**amount);
    }
  }
}
void response_format_digest(Hash& hash, const std::optional<ResponseFormat>& format) {
  hash.number(format.has_value());
  if (!format) return;
  hash.number(static_cast<unsigned>(format->kind));
  hash.text(format->name); hash.text(format->description); hash.document(format->schema);
  hash.number(format->strict.has_value()); if (format->strict) hash.number(*format->strict);
}
// Policy-admitted extensions join the configuration when present (#32), so a request without them keeps its digest.
// An unbound member (#96) never joins it: a request whose members are all unbound keeps the digest of one without
// extensions, and one that mixes them binds only the bound members, in their order.
void extensions_digest(Hash& hash, const descriptor::ValidatedDescriptor& descriptor, const std::shared_ptr<const json::Document>& extensions) {
  if (!extensions || !extensions->root().is_object() || !extensions->root().size()) return;
  const auto& facts = descriptor.family_policy().extensions;
  const auto bound = [&](std::string_view key) {
    const auto fact = std::find_if(facts.begin(), facts.end(), [&](const auto& f) { return f.key == key; });
    return fact == facts.end() || fact->bound;
  };
  bool all = true, any = false;
  for (auto member : extensions->root().members()) {
    if (bound(member.key)) any = true;
    else all = false;
  }
  if (!any) return;
  hash.text("sp.extensions.v1");
  if (all) { hash.document(extensions); return; }
  std::string members = "{";
  for (auto member : extensions->root().members())
    if (bound(member.key)) { if (members.size() > 1) members += ','; members += json::quote(member.key); members += ':'; members += member.value.dump(); }
  hash.text("sp.extensions.bound.v1"); hash.text(members + "}");
}
bool configuration_digest(const descriptor::ValidatedDescriptor& descriptor, const chat::Request& request,
                          const descriptor::EffectiveChoices& choices, Digest& digest) {
  Hash hash(descriptor.policy()->resources()); hash.text("sp.chat.configuration.v1");
  effective_digest(hash, choices);
  hash.text(request.model);
  routing_digest(hash, request.provider);
  response_format_digest(hash, request.response_format);
  hash.number(request.reasoning.has_value());
  if (request.reasoning) {
    hash.number(request.reasoning->effort.has_value()); if (request.reasoning->effort) hash.text(*request.reasoning->effort);
    hash.number(request.reasoning->max_tokens.has_value()); if (request.reasoning->max_tokens) hash.number(*request.reasoning->max_tokens);
    hash.number(request.reasoning->exclude.has_value()); if (request.reasoning->exclude) hash.number(*request.reasoning->exclude);
    hash.number(request.reasoning->enabled.has_value()); if (request.reasoning->enabled) hash.number(*request.reasoning->enabled);
  }
  hash.number(request.include_reasoning.has_value()); if (request.include_reasoning) hash.number(*request.include_reasoning);
  hash.number(request.usage_include.has_value()); if (request.usage_include) hash.number(*request.usage_include);
  hash.number(request.models.size()); for (const auto& model : request.models) hash.text(model);
  // Plugins change what the router does with the conversation; bound only when present.
  if (!request.plugins.empty()) {
    hash.text("sp.chat.plugins.v1"); hash.number(request.plugins.size());
    for (const auto& plugin : request.plugins) { hash.text(plugin.id); hash.document(plugin.options); }
  }
  hash.number(request.modalities.size());
  for (const auto modality : request.modalities) hash.number(static_cast<uint64_t>(modality));
  hash.number(request.audio.has_value());
  if (request.audio) {
    // A custom voice id is bound behind its own marker, so it never shares a digest with a preset name of the same
    // text. Audio with a preset name keeps its earlier digest, whatever the name's text.
    if (request.audio->voice_id.empty()) hash.text(request.audio->voice);
    else { hash.text("sp.chat.voice_id.v1"); hash.text(request.audio->voice_id); }
    hash.text(request.audio->format);
  }
  hash.number(request.image_config.has_value());
  if (request.image_config) {
    const auto& image = *request.image_config;
    for (const auto* field : {&image.aspect_ratio, &image.image_size, &image.size, &image.quality, &image.background,
                              &image.output_format, &image.moderation}) {
      hash.number(field->has_value());
      if (*field) hash.text(**field);
    }
    hash.number(image.output_compression.has_value());
    if (image.output_compression) hash.number(*image.output_compression);
  }
  // tool_choice is a per-turn choice, not continuation lineage.
  hash.number(request.tools.size());
  for (const auto& tool : request.tools) {
    hash.text(tool.name); hash.text(tool.description); hash.document(tool.parameters);
  }
  extensions_digest(hash, descriptor, request.extensions);
  return hash.finish(digest);
}
bool configuration_digest(const descriptor::ValidatedDescriptor& descriptor, const messages::Request& request, const descriptor::EffectiveChoices& choices, Digest& digest) {
  Hash hash(descriptor.policy()->resources()); hash.text("sp.messages.configuration.v1");
  effective_digest(hash, choices);
  hash.text(request.model); hash.text(request.account_scope); hash.text(request.system);
  // A system prompt given as blocks is bound by its text. The blocks' cache marks are not: they change what a request
  // costs, not what it means, and a mark moves from turn to turn.
  if (!request.system_blocks.empty()) {
    hash.text("sp.messages.system_blocks.v1"); hash.number(request.system_blocks.size());
    for (const auto& block : request.system_blocks) hash.text(block.text);
  }
  hash.number(request.thinking_mode.has_value()); if (request.thinking_mode) hash.number(static_cast<unsigned>(*request.thinking_mode));
  hash.number(request.output_effort.has_value()); if (request.output_effort) hash.number(static_cast<unsigned>(*request.output_effort));
  hash.number(request.cache_control.has_value());
  if (request.cache_control) {
    hash.number(request.cache_control->ttl.has_value());
    if (request.cache_control->ttl) hash.number(static_cast<unsigned>(*request.cache_control->ttl));
  }
  routing_digest(hash, request.provider);
  hash.number(request.tools.size());
  for (const auto& tool : request.tools) {
    hash.text(tool.name); hash.text(tool.description); hash.document(tool.input_schema); hash.text(tool.type);
    hash.number(tool.max_uses.has_value()); if (tool.max_uses) hash.number(*tool.max_uses);
    // Server tool options are bound only when set, so a tool without them keeps the digest it had.
    if (!tool.allowed_callers.empty() || !tool.allowed_domains.empty() || !tool.blocked_domains.empty() || tool.user_location ||
        tool.citations || tool.max_content_tokens) {
      hash.text("sp.messages.server_tool.options.v1");
      for (const auto* list : {&tool.allowed_callers, &tool.allowed_domains, &tool.blocked_domains}) {
        hash.number(list->size()); for (const auto& value : *list) hash.text(value);
      }
      hash.number(tool.user_location.has_value());
      if (tool.user_location)
        for (const auto* field : {&tool.user_location->city, &tool.user_location->region, &tool.user_location->country, &tool.user_location->timezone}) {
          hash.number(field->has_value()); if (*field) hash.text(**field);
        }
      hash.number(tool.citations.has_value()); if (tool.citations) hash.number(*tool.citations);
      hash.number(tool.max_content_tokens.has_value()); if (tool.max_content_tokens) hash.number(*tool.max_content_tokens);
    }
    if (tool.options) { hash.text("sp.messages.tool.options.v1"); hash.document(tool.options); }
  }
  // The code-execution container is not bound (#98): its id names state the service holds and reports after the
  // first turn, so a conversation reuses it from the second turn on without changing what it means. The skills it
  // loads are what the model can use, like tools, and are bound.
  if (!request.skills.empty()) {
    hash.text("sp.messages.skills.v1"); hash.number(request.skills.size());
    for (const auto& skill : request.skills) {
      hash.text(skill.type); hash.text(skill.skill_id);
      hash.number(skill.version.has_value()); if (skill.version) hash.text(*skill.version);
    }
  }
  if (!request.betas.empty()) {
    hash.text("sp.messages.betas.v1"); hash.number(request.betas.size());
    for (const auto& beta : request.betas) hash.text(beta);
  }
  // The servers are configuration; their authorization tokens are credentials, rotated without changing it.
  if (!request.mcp_servers.empty()) {
    hash.text("sp.messages.mcp_servers.v1"); hash.number(request.mcp_servers.size());
    for (const auto& server : request.mcp_servers) { hash.text(server.name); hash.text(server.url); }
  }
  extensions_digest(hash, descriptor, request.extensions);
  return hash.finish(digest);
}
bool configuration_digest(const descriptor::ValidatedDescriptor& descriptor, const responses::Request& request, const descriptor::EffectiveChoices& choices, Digest& digest) {
  Hash hash(descriptor.policy()->resources()); hash.text("sp.responses.configuration.v1");
  effective_digest(hash, choices);
  hash.text(request.model); hash.text(request.account_scope); hash.text(request.instructions);
  hash.number(request.store.value_or(false));
  hash.number(request.max_tool_calls.has_value()); if (request.max_tool_calls) hash.number(*request.max_tool_calls);
  routing_digest(hash, request.provider);
  response_format_digest(hash, request.response_format);
  hash.number(request.parallel_tool_calls.has_value()); if (request.parallel_tool_calls) hash.number(*request.parallel_tool_calls);
  hash.number(request.verbosity.has_value()); if (request.verbosity) hash.number(static_cast<unsigned>(*request.verbosity));
  hash.number(request.truncation.has_value()); if (request.truncation) hash.number(static_cast<unsigned>(*request.truncation));
  hash.number(request.include.has_value());
  if (request.include) {
    hash.number(request.include->size());
    for (const auto value : *request.include) hash.number(static_cast<unsigned>(value));
  }
  if (!request.include_names.empty()) {
    hash.text("sp.responses.include_names.v1"); hash.number(request.include_names.size());
    for (const auto& name : request.include_names) hash.text(name);
  }
  hash.number(request.hosted_tools.size());
  auto optional_text = [&](const std::optional<std::string>& value) { hash.number(value.has_value()); if (value) hash.text(*value); };
  auto optional_number = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.number(static_cast<uint64_t>(*value)); };
  auto texts = [&](const std::vector<std::string>& values) { hash.number(values.size()); for (const auto& value : values) hash.text(value); };
  auto filter = [&](const std::optional<responses::McpToolFilter>& value) {
    hash.number(value.has_value());
    if (value) { texts(value->tool_names); optional_number(value->read_only); }
  };
  auto hash_function_tool = [&](const responses::ToolDefinition& tool) {
    const auto& defaults = descriptor::model_defaults(descriptor, request.model);
    hash.text(tool.name); hash.text(tool.description); hash.document(tool.parameters);
    // Binds the requested strictness, not the sent flag. The encoder derives the
    // sent flag from it and the schema hashed above (a policy default on an
    // incompatible schema is sent as false), so existing digests stay unchanged.
    const auto strict = tool.strict ? tool.strict : defaults.strict_tools;
    hash.number(strict.has_value()); if (strict) hash.number(*strict);
    hash.number(tool.defer_loading.value_or(false));
    if (!tool.allowed_callers.empty() || tool.async || tool.output_schema) {
      hash.text("sp.responses.function.options.v1");
      texts(tool.allowed_callers);
      optional_number(tool.async);
      hash.document(tool.output_schema);
    }
  };
  auto hash_custom_tool = [&](const responses::CustomTool& tool) {
    hash.text(tool.name); hash.text(tool.description);
    hash.number(tool.format.has_value());
    if (tool.format) {
      hash.text(tool.format->type); hash.text(tool.format->syntax); hash.text(tool.format->definition);
    }
    optional_number(tool.defer_loading);
    optional_number(tool.async);
    texts(tool.allowed_callers);
  };
  for (const auto& hosted : request.hosted_tools) {
    hash.number(hosted.index());
    std::visit([&](const auto& tool) {
      using T = std::decay_t<decltype(tool)>;
      // Options added later are bound only when set, so earlier configurations keep their digest.
      if constexpr (std::is_same_v<T, responses::ImageGenerationTool>) {
        hash.number(tool.size.has_value()); if (tool.size) hash.text(*tool.size);
        hash.number(tool.quality.has_value()); if (tool.quality) hash.text(*tool.quality);
        if (tool.output_format) { hash.text("sp.responses.image.output_format.v1"); hash.text(*tool.output_format); }
        if (tool.model || tool.action || tool.background || tool.moderation || tool.input_fidelity || tool.output_compression ||
            tool.partial_images || tool.mask_file_id || tool.mask_image_url) {
          hash.text("sp.responses.image.options.v1");
          optional_text(tool.model); optional_text(tool.action); optional_text(tool.background); optional_text(tool.moderation);
          optional_text(tool.input_fidelity); optional_number(tool.output_compression); optional_number(tool.partial_images);
          optional_text(tool.mask_file_id); optional_text(tool.mask_image_url);
        }
        if (tool.complexity || tool.frame_count || tool.frame_duration_ms || tool.svg) {
          hash.text("sp.responses.image.options.v2");
          optional_text(tool.complexity); optional_number(tool.frame_count); optional_number(tool.frame_duration_ms);
          hash.number(tool.svg.has_value());
          if (tool.svg) { optional_text(tool.svg->model); optional_text(tool.svg->reasoning_effort); }
        }
      } else if constexpr (std::is_same_v<T, responses::FileSearchTool>) {
        hash.number(tool.vector_store_ids.size());
        for (const auto& id : tool.vector_store_ids) hash.text(id);
        if (tool.max_num_results) { hash.text("sp.responses.file_search.max_num_results.v1"); hash.number(*tool.max_num_results); }
        if (tool.filters || tool.ranking_options) {
          hash.text("sp.responses.file_search.options.v1");
          hash.document(tool.filters);
          hash.number(tool.ranking_options.has_value());
          if (tool.ranking_options) {
            const auto& ro = *tool.ranking_options;
            optional_text(ro.ranker);
            hash.number(ro.score_threshold.has_value()); if (ro.score_threshold) hash.number(std::bit_cast<uint64_t>(*ro.score_threshold));
            hash.number(ro.hybrid_embedding_weight.has_value()); if (ro.hybrid_embedding_weight) hash.number(std::bit_cast<uint64_t>(*ro.hybrid_embedding_weight));
            hash.number(ro.hybrid_text_weight.has_value()); if (ro.hybrid_text_weight) hash.number(std::bit_cast<uint64_t>(*ro.hybrid_text_weight));
          }
        }
      } else if constexpr (std::is_same_v<T, responses::WebSearchTool>) {
        if (!tool.allowed_domains.empty() || tool.user_location || tool.search_context_size || tool.external_web_access) {
          hash.text("sp.responses.web_search.options.v1");
          texts(tool.allowed_domains);
          hash.number(tool.user_location.has_value());
          if (tool.user_location) {
            optional_text(tool.user_location->city); optional_text(tool.user_location->country);
            optional_text(tool.user_location->region); optional_text(tool.user_location->timezone);
          }
          optional_text(tool.search_context_size); optional_number(tool.external_web_access);
        }
        if (!tool.search_content_types.empty() || tool.image_settings) {
          hash.text("sp.responses.web_search.options.v2");
          texts(tool.search_content_types);
          hash.number(tool.image_settings.has_value());
          if (tool.image_settings) { optional_number(tool.image_settings->caption); optional_number(tool.image_settings->max_results); }
        }
      } else if constexpr (std::is_same_v<T, responses::ToolSearchTool>) {
        if (tool.execution || tool.description || tool.parameters) {
          hash.text("sp.responses.tool_search.options.v1");
          optional_text(tool.execution); optional_text(tool.description); hash.document(tool.parameters);
        }
      } else if constexpr (std::is_same_v<T, responses::CodeInterpreterTool>) {
        // The container is not bound (#101): an id, or the settings of an automatic one, names state the service
        // holds and reports, so a conversation moves to the reported container without changing what it means.
        // The tool itself is bound by its kind.
        if (!tool.allowed_callers.empty()) { hash.text("sp.responses.code_interpreter.callers.v1"); texts(tool.allowed_callers); }
      } else if constexpr (std::is_same_v<T, responses::McpTool>) {
        // The authorization and header values are credentials: a rotated one keeps history replayable.
        hash.text(tool.server_label); optional_text(tool.server_url); optional_text(tool.connector_id); optional_text(tool.tunnel_id);
        hash.number(tool.authorization.has_value());
        hash.number(tool.headers.size()); for (const auto& header : tool.headers) hash.text(header.first);
        filter(tool.allowed_tools); optional_text(tool.require_approval); filter(tool.approval_always); filter(tool.approval_never);
        optional_text(tool.server_description); optional_number(tool.defer_loading);
        if (!tool.allowed_callers.empty()) { hash.text("sp.responses.mcp.callers.v1"); texts(tool.allowed_callers); }
      } else if constexpr (std::is_same_v<T, responses::ComputerUsePreviewTool>) {
        hash.text(tool.environment); hash.number(tool.display_width); hash.number(tool.display_height);
      } else if constexpr (std::is_same_v<T, responses::OpenRouterServerTool>) {
        hash.text(tool.type); hash.document(tool.parameters);
      } else if constexpr (std::is_same_v<T, responses::GenericHostedTool>) {
        hash.text(tool.type); hash.document(tool.options);

      } else if constexpr (std::is_same_v<T, responses::ShellTool>) {
        hash.number(tool.environment.skills.size());
        for (const auto& skill : tool.environment.skills) hash.text(skill.skill_id);
        const bool any_version = std::any_of(tool.environment.skills.begin(), tool.environment.skills.end(),
                                             [](const auto& s) { return s.version.has_value(); });
        // Hosted container settings (file_ids, memory_limit, network_policy, container_reference) stay unbound
        // like CodeInterpreterTool (#101), so a conversation can move to a service-reported container.
        if (any_version || !tool.environment.inline_skills.empty() ||
            tool.local_environment.has_value() || !tool.allowed_callers.empty()) {
          hash.text("sp.responses.shell.options.v2");
          for (const auto& s : tool.environment.skills) optional_text(s.version);
          hash.number(tool.environment.inline_skills.size());
          for (const auto& s : tool.environment.inline_skills) { hash.text(s.name); hash.text(s.description); hash.text(s.media_type); hash.text(s.data); }
          hash.number(tool.local_environment.has_value());
          if (tool.local_environment) {
            hash.number(tool.local_environment->skills.size());
            for (const auto& s : tool.local_environment->skills) { hash.text(s.name); hash.text(s.description); hash.text(s.path); }
          }
          texts(tool.allowed_callers);
        }
      } else if constexpr (std::is_same_v<T, responses::ClockTool>) {
        // Bound by variant index above; ClockTool carries no options.
      } else if constexpr (std::is_same_v<T, responses::VideoReadTool>) {
        hash.text(tool.execution);
      } else if constexpr (std::is_same_v<T, responses::CustomTool>) {
        hash_custom_tool(tool);
      } else if constexpr (std::is_same_v<T, responses::ApplyPatchTool>) {
        texts(tool.allowed_callers);
      } else if constexpr (std::is_same_v<T, responses::NamespaceTool>) {
        hash.text(tool.name); hash.text(tool.description);
        hash.number(tool.functions.size());
        for (const auto& fn : tool.functions) hash_function_tool(fn);
        hash.number(tool.custom_tools.size());
        for (const auto& ct : tool.custom_tools) hash_custom_tool(ct);
      } else if constexpr (std::is_same_v<T, responses::ProgrammaticToolCallingTool>) {
        // Bound by variant index above; carries no options.
      }
    }, hosted);
  }
  // Per-turn tool selection (required_tool, tool_choice) can be cleared after the forced client call.
  hash.number(request.tools.size());
  for (const auto& tool : request.tools) hash_function_tool(tool);
  if (!request.plugins.empty()) {
    hash.text("sp.responses.plugins.v1"); hash.number(request.plugins.size());
    for (const auto& plugin : request.plugins) { hash.text(plugin.id); hash.document(plugin.options); }
  }
  // Image output is configuration; MCP approvals answer one turn and are not bound.
  if (!request.modalities.empty() || request.image_config) {
    hash.text("sp.responses.output.v1");
    hash.number(request.modalities.size());
    for (const auto modality : request.modalities) hash.number(static_cast<unsigned>(modality));
    hash.number(request.image_config.has_value());
    if (request.image_config) {
      const auto& config = *request.image_config;
      for (const auto* field : {&config.aspect_ratio, &config.image_size, &config.size, &config.quality, &config.background, &config.output_format, &config.moderation})
        optional_text(*field);
      optional_number(config.output_compression);
    }
  }
  if (request.reasoning && (request.reasoning->persistent_deadline || request.reasoning->context || request.reasoning->mode)) {
    hash.text("sp.responses.reasoning_options.v1");
    optional_text(request.reasoning->persistent_deadline);
    if (request.reasoning->persistent_deadline) optional_text(request.reasoning->summary);
    optional_text(request.reasoning->context);
    optional_text(request.reasoning->mode);
  }
  if (request.background.has_value()) {
    hash.text("sp.responses.background.v1");
    hash.number(*request.background);
  }
  extensions_digest(hash, descriptor, request.extensions);
  return hash.finish(digest);
}
bool configuration_digest(const descriptor::ValidatedDescriptor& descriptor, const gemini::Request& request, const descriptor::EffectiveChoices& choices, Digest& digest) {
  Hash hash(descriptor.policy()->resources()); hash.text("sp.gemini.configuration.v1");
  effective_digest(hash, choices);
  hash.text(request.model); hash.text(request.account_scope); hash.text(request.system);
  hash.number(request.safety_settings.size());
  for (const auto& setting : request.safety_settings) {
    hash.number(static_cast<unsigned>(setting.category));
    hash.number(static_cast<unsigned>(setting.threshold));
  }
  // required_tool is a per-turn choice, not continuation lineage.
  hash.number(request.tools.size());
  for (const auto& tool : request.tools) {
    hash.text(tool.name); hash.text(tool.description); hash.document(tool.parameters);
  }
  // Absent media controls retain the established text-only configuration layout.
  if (!request.response_modalities.empty() || request.speech_config || request.image_config || request.audio_transcription_config) {
    hash.text("sp.gemini.media.configuration.v1");
    hash.number(request.response_modalities.size());
    for (auto modality : request.response_modalities) hash.number(static_cast<unsigned>(modality));
    auto voice_digest = [&](const gemini::VoiceConfig& voice) {
      hash.number(voice.prebuilt_voice_name.has_value()); if (voice.prebuilt_voice_name) hash.text(*voice.prebuilt_voice_name);
      hash.number(voice.voice.has_value()); if (voice.voice) hash.text(*voice.voice);
    };
    hash.number(request.speech_config.has_value());
    if (request.speech_config) {
      const auto& speech = *request.speech_config;
      hash.number(speech.voice_config.has_value()); if (speech.voice_config) voice_digest(*speech.voice_config);
      hash.number(speech.speaker_voice_configs.size());
      for (const auto& speaker : speech.speaker_voice_configs) { hash.text(speaker.speaker); voice_digest(speaker.voice_config); }
      hash.number(speech.language_code.has_value()); if (speech.language_code) hash.text(*speech.language_code);
    }
    hash.number(request.image_config.has_value());
    if (request.image_config) {
      const auto& image = *request.image_config;
      hash.number(image.aspect_ratio.has_value()); if (image.aspect_ratio) hash.text(*image.aspect_ratio);
      hash.number(image.image_size.has_value()); if (image.image_size) hash.text(*image.image_size);
    }
    hash.number(request.audio_transcription_config.has_value());
    if (request.audio_transcription_config) {
      const auto& transcription = *request.audio_transcription_config;
      hash.number(transcription.language_codes.size()); for (const auto& value : transcription.language_codes) hash.text(value);
      hash.number(transcription.custom_vocabulary.size()); for (const auto& value : transcription.custom_vocabulary) hash.text(value);
      hash.number(transcription.word_timestamp.has_value()); if (transcription.word_timestamp) hash.number(*transcription.word_timestamp);
      hash.number(transcription.diarization.has_value()); if (transcription.diarization) hash.number(*transcription.diarization);
      hash.number(transcription.mode.has_value()); if (transcription.mode) hash.number(static_cast<unsigned>(*transcription.mode));
    }
  }
  // Each later control is bound only when set, so earlier configurations keep their digest.
  auto optional_text = [&](const std::optional<std::string>& value) { hash.number(value.has_value()); if (value) hash.text(*value); };
  auto optional_number = [&](const auto& value) { hash.number(value.has_value()); if (value) hash.number(static_cast<uint64_t>(*value)); };
  auto texts = [&](const std::vector<std::string>& values) { hash.number(values.size()); for (const auto& value : values) hash.text(value); };
  if (request.audio_format && (request.audio_format->mime_type || request.audio_format->sample_rate || request.audio_format->bit_rate || request.audio_format->delivery)) {
    const auto& format = *request.audio_format;
    hash.text("sp.gemini.audio_format.v1");
    optional_text(format.mime_type); optional_number(format.sample_rate); optional_number(format.bit_rate); optional_text(format.delivery);
  }
  if (request.image_config && (request.image_config->background || request.image_config->task || request.image_config->person_generation)) {
    const auto& image = *request.image_config;
    hash.text("sp.gemini.image_config.v2");
    optional_text(image.background); optional_text(image.task); optional_text(image.person_generation);
  }
  if (!request.builtin_tools.empty() || !request.mcp_servers.empty()) {
    hash.text("sp.gemini.service_tools.v1");
    hash.number(request.builtin_tools.size());
    for (const auto& tool : request.builtin_tools) {
      hash.number(tool.index());
      std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, gemini::GoogleSearchTool>) {
          optional_text(value.start_time); optional_text(value.end_time); hash.number(value.web_search); hash.number(value.image_search);
        } else if constexpr (std::is_same_v<T, gemini::GoogleMapsTool>) optional_number(value.enable_widget);
        else if constexpr (std::is_same_v<T, gemini::ComputerUseTool>) {
          hash.text(value.environment); texts(value.excluded_functions); texts(value.disabled_safety_policies); optional_number(value.prompt_injection_detection);
        } else if constexpr (std::is_same_v<T, gemini::FileSearchTool>) {
          texts(value.store_names); optional_text(value.metadata_filter); optional_number(value.top_k);
        }
      }, tool);
    }
    // Header values are credentials: they are sent but not bound, so a rotated one keeps history replayable.
    hash.number(request.mcp_servers.size());
    for (const auto& server : request.mcp_servers) {
      hash.text(server.name); hash.text(server.url);
      hash.number(server.headers.size()); for (const auto& header : server.headers) hash.text(header.first);
      optional_text(server.timeout); optional_text(server.sse_read_timeout); optional_number(server.terminate_on_close);
    }
  }
  // server_tool_invocations and retrieval_config are per-turn choices like tool_choice: they change what one answer
  // shows or where it searches, not the lineage.
  extensions_digest(hash, descriptor, request.extensions);
  return hash.finish(digest);
}
bool configuration_digest(const descriptor::ValidatedDescriptor& descriptor, const interactions::Request& request, const descriptor::EffectiveChoices& choices, Digest& digest) {
  Hash hash(descriptor.policy()->resources()); hash.text("sp.interactions.configuration.v1");
  effective_digest(hash, choices);
  hash.text(request.model); hash.text(request.account_scope); hash.text(request.system);
  // required_tool and tool_choice are deliberately excluded just as in Responses.
  hash.number(request.tools.size());
  for (const auto& tool : request.tools) {
    hash.text(tool.name); hash.text(tool.description); hash.document(tool.parameters);
  }
  if (!request.response_format.empty() || request.speech_config || request.transcription_config) {
    hash.text("sp.interactions.media.configuration.v1");
    auto optional_text = [&](const std::optional<std::string>& value) { hash.number(value.has_value()); if (value) hash.text(*value); };
    hash.number(request.response_format.size());
    for (const auto& format : request.response_format) {
      hash.number(format.index());
      std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (!std::is_same_v<T, interactions::TextResponseFormat>) {
          hash.number(value.delivery.has_value()); if (value.delivery) hash.number(static_cast<unsigned>(*value.delivery));
        }
        if constexpr (std::is_same_v<T, interactions::AudioResponseFormat>) {
          optional_text(value.mime_type);
          hash.number(value.sample_rate.has_value()); if (value.sample_rate) hash.number(static_cast<std::uint64_t>(*value.sample_rate));
          hash.number(value.bit_rate.has_value()); if (value.bit_rate) hash.number(static_cast<std::uint64_t>(*value.bit_rate));
        } else if constexpr (std::is_same_v<T, interactions::ImageResponseFormat>) {
          optional_text(value.mime_type); optional_text(value.aspect_ratio); optional_text(value.image_size);
        } else if constexpr (std::is_same_v<T, interactions::VideoResponseFormat>) {
          optional_text(value.aspect_ratio); optional_text(value.resolution); optional_text(value.duration); optional_text(value.gcs_uri);
        } else { optional_text(value.mime_type); hash.document(value.schema); }
      }, format);
    }
    hash.number(request.speech_config.has_value());
    if (request.speech_config) {
      hash.number(request.speech_config->index());
      auto speakers_digest = [&](const std::vector<interactions::SpeechConfig>& speakers) {
        hash.number(speakers.size());
        for (const auto& speaker : speakers) { optional_text(speaker.voice); optional_text(speaker.speaker); optional_text(speaker.language); }
      };
      std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, interactions::SpeakerConfig>) { speakers_digest(value.speakers); hash.number(value.conversational); }
        else speakers_digest(value);
      }, *request.speech_config);
    }
    hash.number(request.transcription_config.has_value());
    if (request.transcription_config) {
      const auto& transcription = *request.transcription_config;
      hash.number(transcription.language_codes.size()); for (const auto& value : transcription.language_codes) hash.text(value);
      hash.number(transcription.custom_vocabulary.size()); for (const auto& value : transcription.custom_vocabulary) hash.text(value);
      hash.number(transcription.mode.has_value()); if (transcription.mode) hash.number(static_cast<unsigned>(*transcription.mode));
      hash.number(transcription.speaker_diarization); hash.number(transcription.word_timestamps);
    }
  }
  // Bound only when set, so a request without them keeps the digest it had.
  if (!request.builtin_tools.empty() || request.store || request.video_task) {
    hash.text("sp.interactions.service.configuration.v1");
    hash.number(request.builtin_tools.size());
    for (const auto& tool : request.builtin_tools) {
      hash.number(tool.index());
      if (const auto* search = std::get_if<interactions::GoogleSearchTool>(&tool)) {
        hash.number(search->search_types.size());
        for (const auto& type : search->search_types) hash.text(type);
      }
    }
    hash.number(request.store.has_value()); if (request.store) hash.number(*request.store);
    hash.number(request.video_task.has_value()); if (request.video_task) hash.text(*request.video_task);
  }
  const bool has_image_bg = std::any_of(request.response_format.begin(), request.response_format.end(), [](const auto& format) {
    const auto* img = std::get_if<interactions::ImageResponseFormat>(&format);
    return img && img->background.has_value();
  });
  if (has_image_bg || request.image_task) {
    hash.text("sp.interactions.image_config.v2");
    hash.number(request.response_format.size());
    for (const auto& format : request.response_format) {
      const auto* img = std::get_if<interactions::ImageResponseFormat>(&format);
      hash.number(img && img->background.has_value());
      if (img && img->background) hash.text(*img->background);
    }
    hash.number(request.image_task.has_value());
    if (request.image_task) hash.text(*request.image_task);
  }
  if (request.input_mode) {
    hash.text("sp.interactions.input_mode.v1");
    hash.text(*request.input_mode);
  }
  extensions_digest(hash, descriptor, request.extensions);
  return hash.finish(digest);
}
bool content_digest(const Message& message, Digest& digest, std::string_view family, const descriptor::CodecResources& resources) {
  const auto* domain = domains(family);
  if (!domain) return false;
  Hash hash(resources); hash.text(domain->content);
  hash.message(message, domain->output); return hash.finish(digest);
}
bool append_prefix(Digest& prefix, const Digest& content, size_t index, std::string_view family, const descriptor::CodecResources& resources) {
  const auto* domain = domains(family);
  if (!domain) return false;
  Hash hash(resources); hash.text(domain->prefix); hash.number(index);
  hash.bytes(prefix.data(), prefix.size()); hash.bytes(content.data(), content.size());
  return hash.finish(prefix);
}
} // namespace
namespace native_testing {
std::optional<Digest> origin_digest_of(const descriptor::ValidatedDescriptor& descriptor) {
  Digest digest{};
  if (!origin_digest(descriptor, digest)) return std::nullopt;
  return digest;
}
std::optional<Digest> chat_configuration_digest_of(const descriptor::ValidatedDescriptor& descriptor, const chat::Request& request,
                                                   const descriptor::EffectiveChoices& choices) {
  Digest digest{};
  if (!configuration_digest(descriptor, request, choices, digest)) return std::nullopt;
  return digest;
}
std::string_view ContextAccess::route(const NativeContext& context) noexcept { return context.route_; }
} // namespace native_testing
// The route a turn binds: on a model-routed descriptor the buffered path with the model in it, in both modes, as a
// Generate turn always binds; on any other the path of the turn's mode. It is empty for a model that resolved_path
// refuses, and a context with an empty route is not valid.
static std::string bound_route(const descriptor::ValidatedDescriptor& descriptor, bool streaming, std::string_view model) {
  return descriptor.resolved_path(descriptor.model_routed() ? false : streaming, model);
}
NativeContext::NativeContext(Family family, std::string model, std::string route, size_t prefix_count, descriptor::PolicySnapshot policy)
    : family_(family), model_(std::move(model)), route_(std::move(route)), prefix_count_(prefix_count), policy_(std::move(policy)) {}
std::shared_ptr<const NativeContext> NativeContext::decoding_only() const {
  auto context = std::shared_ptr<NativeContext>(new NativeContext(family_, model_, route_, prefix_count_, policy_));
  context->origin_ = origin_;
  context->prefix_ = prefix_;
  context->root_ = root_;
  context->valid_ = valid_;
  context->history_valid_ = history_valid_;
  context->pending_server_tools_ = pending_server_tools_;
  context->client_tools_ = client_tools_;
  context->replay_eligible_ = false;
  context->thinking_disabled_ = thinking_disabled_;
  context->service_functions_ = service_functions_;
  context->audio_format_ = audio_format_;
  context->interaction_lifecycle_ = interaction_lifecycle_;
  context->responses_lifecycle_ = responses_lifecycle_;
  context->responses_background_ = responses_background_;
  context->responses_local_shell_ = responses_local_shell_;
  return context;
}
NativeReplay::NativeReplay(std::shared_ptr<const NativeContext> context, StopKind stop, Digest content, bool complete)
    : context_(std::move(context)), stop_(stop), content_(content), complete_(complete) {}
bool NativeReplay::archive_valid(const Message& message) const {
  Digest content{};
  if (!context_ || !context_->valid_ || !context_->policy_ || !context_->replay_eligible_) return false;
  // An incomplete genuine capsule remains incomplete; persisting its partial
  // bytes never upgrades it to replay authority.
  if (!complete_) return true;
  return context_->history_valid_ &&
      content_digest(message, content, NativeContext::family_name(context_->family_), context_->policy_->resources()) &&
      content == content_;
}
std::string_view NativeContext::family_name(Family family) {
  switch (family) {
    case Family::Messages: return "anthropic.messages";
    case Family::Responses: return "openai.responses";
    case Family::Gemini: return "google.generate";
    case Family::Interactions: return "google.interactions";
    case Family::Chat: return "openai.chat";
  }
  return {};
}
// The last captured Messages answer that carries a summary (`compaction`): the history is sent and bound from it.
static size_t history_start(const descriptor::ValidatedDescriptor& descriptor, const std::vector<Message>& history) {
  for (size_t i = history.size(); i-- > 0;) if (messages::opens_history(descriptor.family_policy(), history[i])) return i;
  return 0;
}
NativeContext::NativeContext(const descriptor::ValidatedDescriptor& descriptor, const messages::Request& request, const descriptor::EffectiveChoices& choices, bool streaming)
    : family_(Family::Messages), model_(request.model), route_(bound_route(descriptor, streaming, request.model)),
      prefix_count_(request.messages.size() - history_start(descriptor, request.messages)), policy_(descriptor.policy()) {
  valid_ = !route_.empty() && descriptor.family() == "anthropic.messages" && origin_digest(descriptor, origin_) && configuration_digest(descriptor, request, choices, prefix_);
  if (!request_controls::extensions_replay_eligible(descriptor, request.extensions)) replay_eligible_ = false;
  root_ = prefix_;
  if (valid_) bind_history(request.messages, false, history_start(descriptor, request.messages));
}
NativeContext::NativeContext(const descriptor::ValidatedDescriptor& descriptor, const responses::Request& request, const descriptor::EffectiveChoices& choices, bool streaming)
    : family_(Family::Responses), model_(request.model), route_(bound_route(descriptor, streaming, request.model)), prefix_count_(request.messages.size()), policy_(descriptor.policy()) {
  responses_lifecycle_ = static_cast<std::uint8_t>(request.lifecycle);
  responses_background_ = request.background.value_or(false);
  responses_local_shell_ = std::any_of(request.hosted_tools.begin(), request.hosted_tools.end(),
                                       [](const responses::HostedTool& tool) {
                                         const auto* shell = std::get_if<responses::ShellTool>(&tool);
                                         return shell && shell->local_environment.has_value();
                                       });
  valid_ = !route_.empty() && descriptor.family() == "openai.responses" && origin_digest(descriptor, origin_) && configuration_digest(descriptor, request, choices, prefix_);
  if (request.lifecycle != responses::Lifecycle::Create || !request_controls::extensions_replay_eligible(descriptor, request.extensions))
    replay_eligible_ = false;
  if (!valid_) return;
  if (request.lifecycle != responses::Lifecycle::Create) return;
  configuration_ = prefix_;
  if (request.previous_response_id) {
    replay_eligible_ = false;
    cursor_authority_ = true;
    if (!request.previous_response_history.empty()) {
      const auto& previous = request.previous_response_history.back();
      if (previous.role != Role::Assistant || previous.id != *request.previous_response_id ||
          !previous.native || !previous.wire_output || !previous.wire_output->root().is_array()) {
        history_valid_ = false; return;
      }
      const auto& seal = *previous.native;
      if (seal.context_ && seal.context_->cursor_authority_) {
        Digest content{};
        if (request.previous_response_history.size() != 1 || !seal.continuation_complete_ ||
            !seal.context_->valid_ || !seal.context_->history_valid_ ||
            seal.context_->family_ != family_ || seal.context_->model_ != model_ ||
            seal.context_->route_ != route_ || seal.context_->origin_ != origin_ ||
            seal.context_->configuration_ != configuration_ ||
            !content_digest(previous, content, family_name(family_), policy_->resources()) ||
            content != seal.content_) { history_valid_ = false; return; }
        prefix_ = seal.context_->prefix_;
        if (!append_prefix(prefix_, content, 0, family_name(family_), policy_->resources())) { valid_ = false; return; }
      } else {
        bind_history(request.previous_response_history);
        if (!valid_ || !history_valid_) return;
      }
    }
    Hash cursor(policy_->resources());
    cursor.text("sp.responses.cursor.v1"); cursor.bytes(prefix_.data(), prefix_.size());
    cursor.text(*request.previous_response_id);
    if (!cursor.finish(prefix_)) { valid_ = false; return; }
  }
  bind_history(request.messages);
}
NativeContext::NativeContext(const descriptor::ValidatedDescriptor& descriptor, const gemini::Request& request, const descriptor::EffectiveChoices& choices, bool)
    : family_(Family::Gemini), model_(request.model), route_(descriptor.resolved_path(false, request.model)), prefix_count_(request.messages.size()), policy_(descriptor.policy()) {
  valid_ = !route_.empty() && descriptor.family() == family_name(family_) && origin_digest(descriptor, origin_) && configuration_digest(descriptor, request, choices, prefix_);
  if (!request_controls::extensions_replay_eligible(descriptor, request.extensions)) replay_eligible_ = false;
  thinking_disabled_ = choices.thinking_budget && *choices.thinking_budget == 0 && !choices.thinking_level;
  service_functions_ = std::any_of(request.builtin_tools.begin(), request.builtin_tools.end(),
                                   [](const gemini::BuiltinTool& tool) { return std::holds_alternative<gemini::ComputerUseTool>(tool); });
  if (valid_) {
    client_tools_.reserve(request.tools.size());
    for (const auto& tool : request.tools) client_tools_.push_back(tool.name);
    std::sort(client_tools_.begin(), client_tools_.end());
    bind_history(request.messages, request.history_mode == gemini::HistoryMode::PortableForeign);
  }
}
NativeContext::NativeContext(const descriptor::ValidatedDescriptor& descriptor, const interactions::Request& request, const descriptor::EffectiveChoices& choices, bool streaming)
    : family_(Family::Interactions), model_(request.model), route_(bound_route(descriptor, streaming, request.model)), prefix_count_(request.messages.size()), policy_(descriptor.policy()) {
  valid_ = !route_.empty() && descriptor.family() == family_name(family_) && origin_digest(descriptor, origin_) && configuration_digest(descriptor, request, choices, prefix_);
  if (!request_controls::extensions_replay_eligible(descriptor, request.extensions)) replay_eligible_ = false;
  // A continued interaction's history is held by the service, so its output has no client-held replay authority;
  // neither has a stored interaction read back by id.
  interaction_lifecycle_ = static_cast<std::uint8_t>(request.lifecycle);
  if (request.previous_interaction_id || request.lifecycle != interactions::Lifecycle::Create ||
      (request.allow_empty_input && request.messages.empty()))
    replay_eligible_ = false;
  if (!valid_ || request.lifecycle != interactions::Lifecycle::Create) return;
  client_tools_.reserve(request.tools.size());
  for (const auto& tool : request.tools) client_tools_.push_back(tool.name);
  std::sort(client_tools_.begin(), client_tools_.end());
  bind_history(request.messages);
}
NativeContext::NativeContext(const descriptor::ValidatedDescriptor& descriptor, const chat::Request& request, const descriptor::EffectiveChoices& choices, bool streaming)
    : family_(Family::Chat), model_(request.model), route_(bound_route(descriptor, streaming, request.model)),
      prefix_count_(request.canonical_messages.empty() ? request.messages.size() : request.canonical_messages.size()), policy_(descriptor.policy()) {
  valid_ = !route_.empty() && descriptor.family() == family_name(family_) && origin_digest(descriptor, origin_) && configuration_digest(descriptor, request, choices, prefix_);
  if (!request_controls::extensions_replay_eligible(descriptor, request.extensions)) replay_eligible_ = false;
  if (!valid_) return;
  if (request.audio) audio_format_ = request.audio->format;
  if (!request.canonical_messages.empty()) { bind_history(request.canonical_messages); return; }
  // Hash typed portable inputs using the same normalized ordered Message
  // representation without allocating/copying strings or image payloads.
  const auto* domain = domains(family_name(family_));
  for (size_t index = 0; index < request.messages.size(); ++index) {
    const auto& m = request.messages[index];
    Hash hash(policy_->resources()); hash.text(domain->content); hash.text(""); hash.number(static_cast<uint64_t>(m.role));
    if (m.role == Role::Tool) {
      hash.number(1); hash.number(7); hash.text(m.tool_call_id); hash.text(m.text); hash.number(0); hash.number(0);
    } else {
      const bool text = m.media.empty() || !m.text.empty();
      hash.number(m.media.size() + (text ? 1 : 0) + m.tool_calls.size());
      for (const auto& media : m.media) { hash.number(10); hash.media(media); }
      if (text) { hash.number(0); hash.text(m.text); }
      for (const auto& call : m.tool_calls) {
        hash.number(2); hash.text(call.id); hash.text(call.name); hash.number(static_cast<uint64_t>(call.kind));
        hash.text(call.wire_type); hash.document(call.wire_metadata); hash.document(call.input);
      }
    }
    Digest content{};
    if (!hash.finish(content) || !append_prefix(prefix_, content, index, family_name(family_), policy_->resources())) { valid_ = false; return; }
  }
}
void NativeContext::bind_history(const std::vector<Message>& messages, bool portable_gemini, size_t start) {
  std::map<std::string, std::string> pending;
  for (size_t at = start; at < messages.size(); ++at) {
    const auto& message = messages[at];
    const size_t index = at - start;
    // A Messages block kept whole (`fallback`, `mcp_tool_listing`) is an Opaque part of a captured assistant message.
    if (family_ == Family::Messages && (message.wire_output || std::any_of(message.parts.begin(), message.parts.end(), [&](const Part& part) {
          return std::holds_alternative<Reasoning>(part) || std::holds_alternative<Thought>(part) ||
                 // A user message's block is one the caller writes (`search_result`), admitted by the encoder.
                 (std::holds_alternative<Opaque>(part) && (message.role == Role::Assistant) != static_cast<bool>(message.native));
        }))) { history_valid_ = false; return; }
    if (family_ != Family::Messages && family_ != Family::Chat) {
      if (message.native) {
        if (message.role != Role::Assistant || !message.wire_output || !message.wire_output->root().is_array()) {
          history_valid_ = false; return;
        }
      } else {
        const bool portable = family_ == Family::Gemini && portable_gemini && message.role == Role::Assistant;
        if (message.wire_output || (message.role == Role::Assistant && !portable) ||
            std::any_of(message.parts.begin(), message.parts.end(), [portable](const Part& part) {
              if (portable) {
                if (std::holds_alternative<Text>(part)) return false;
                const auto* call = std::get_if<ToolCall>(&part);
                return !call || call->kind != ToolCallKind::ClientExecuted ||
                    !call->wire_type.empty() || call->wire_metadata;
              }
              return !std::holds_alternative<Text>(part) && !std::holds_alternative<Media>(part) && !std::holds_alternative<ToolResult>(part);
            })) { history_valid_ = false; return; }
      }
    }
    Digest content{};
    if (!content_digest(message, content, family_name(family_), policy_->resources())) { valid_ = false; return; }
    if (message.native) {
      const auto& seal = *message.native;
      // A captured Messages answer that carries a summary (`compaction`) stands for the conversation before it: it
      // begins the bound history wherever it is kept, under the configuration it was answered with. Later answers
      // bind the history from it, so the messages before it may be dropped.
      const auto* family = family_ == Family::Messages ? policy_->family(family_name(family_)) : nullptr;
      const bool root = index == 0 && family && seal.context_ && seal.context_->family_ == Family::Messages &&
          messages::opens_history(*family, message) && seal.context_->root_ == root_;
      if (!seal.complete_ || !seal.context_ || !seal.context_->valid_ || !seal.context_->replay_eligible_ ||
          seal.context_->family_ != family_ || seal.context_->route_ != route_ || seal.context_->origin_ != origin_ ||
          (!root && (seal.context_->prefix_count_ != index || seal.context_->prefix_ != prefix_)) ||
          seal.content_ != content) { history_valid_ = false; return; }
    }
    // One bounded content hash per history message, not one rehash per capsule.
    if (!append_prefix(prefix_, content, index, family_name(family_), policy_->resources())) { valid_ = false; return; }
    for (const auto& part : message.parts) {
      // A Messages MCP call is answered by `mcp_tool_result`, so it pairs as a call of the tool `mcp`.
      if (const auto* call = std::get_if<ToolCall>(&part); call && call->kind == ToolCallKind::ServerExecuted)
        pending.emplace(call->id, call->wire_type == "mcp_tool_use" ? std::string("mcp") : call->name);
      if (const auto* result = std::get_if<ServerToolResult>(&part)) pending.erase(result->tool_use_id);
    }
  }
  pending_server_tools_.reserve(pending.size());
  for (auto& entry : pending) pending_server_tools_.emplace_back(entry.first, std::move(entry.second));
}
bool NativeContext::matches_descriptor(const descriptor::ValidatedDescriptor& descriptor) const {
  Digest digest{};
  // The route binds the model on a model-routed descriptor, so a seal never replays to another model.
  return valid_ && !route_.empty() && (route_ == descriptor.resolved_path(false, model_) || route_ == descriptor.resolved_path(true, model_)) &&
         origin_digest(descriptor, digest) && digest == origin_;
}
std::optional<std::string_view> NativeContext::server_tool_name(std::string_view id) const {
  const auto found = std::lower_bound(pending_server_tools_.begin(), pending_server_tools_.end(), id,
      [](const auto& entry, std::string_view key) { return std::string_view(entry.first) < key; });
  if (found != pending_server_tools_.end() && found->first == id) return found->second;
  return std::nullopt;
}
bool NativeContext::client_tool_declared(std::string_view name) const {
  const auto found = std::lower_bound(client_tools_.begin(), client_tools_.end(), name,
      [](const auto& entry, std::string_view key) { return std::string_view(entry) < key; });
  return found != client_tools_.end() && *found == name;
}
NativeReplay::NativeReplay(std::shared_ptr<const NativeContext> context, const Message& message, const StopReason* stop, bool complete)
    : context_(std::move(context)), stop_(stop ? stop->kind : StopKind::Unknown) {
  const bool atomic = context_ && context_->family_ != NativeContext::Family::Messages && context_->family_ != NativeContext::Family::Chat;
  const bool eligible = !atomic || (message.role == Role::Assistant && message.wire_output && message.wire_output->root().is_array() &&
      stop && (stop->kind == StopKind::EndTurn || stop->kind == StopKind::ToolUse || stop->kind == StopKind::Refusal));
  const bool invalid_call = context_ && context_->family_ == NativeContext::Family::Gemini &&
      std::any_of(message.parts.begin(), message.parts.end(), [](const Part& part) {
        return std::holds_alternative<InvalidToolCall>(part);
      });
  const bool terminal = complete && eligible && !invalid_call && context_ && context_->valid_ &&
      context_->history_valid_ && stop &&
      content_digest(message, content_, NativeContext::family_name(context_->family_), context_->policy_->resources());
  complete_ = terminal && context_->replay_eligible_;
  continuation_complete_ = terminal && context_->family_ == NativeContext::Family::Responses &&
      context_->cursor_authority_;
}
InterfaceContract core_interface_contract() noexcept {
  std::uint64_t capabilities = capability::NullableUsage |
      capability::All5Native | capability::TrustedArchive | capability::OrderedWireEvents |
      capability::OpenRouterRoutingMaxPrice | capability::ErrorReason | capability::PolicyAdmittedExtensions |
      capability::CompletionSecret | capability::PartCacheMarks | capability::ServedByUpstream |
      capability::TransportConnectionCache | capability::ModelControlFacts | capability::TypedToolChoice |
      capability::RealtimeRuntimeDefaults | capability::ChatVoiceId | capability::PricedExtensions | capability::EndpointTierAndPin |
      capability::RealtimeResponseBound | capability::CachedAudioPrice | capability::DecisionAssets | capability::ProviderFileShape |
      capability::GatewayEndpointRows | capability::ResponseTrailers | capability::ResponsesPersistentAndLifecycle |
      capability::LiveInteractionsDuplex | capability::OpenAILiveSessions | capability::ResponsesToolsParity |
      capability::OpenAISkillsAndContainers | capability::OpenAITranslationsAndVideos |
      capability::OpenAIConversationsAndVoices | capability::OpenAIResponsesWebSocket |
      capability::GoogleAudioAndImageParity | capability::GenieWorldStreaming | capability::GooglePromptCount;
  if (json::retained_size_contract() == 1) capabilities |= capability::RetainedJsonSize;
  if (custody_ops::available()) capabilities |= capability::HostArchiveCustody;
#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
  return {7, capabilities | capability::NativeSocketRuntime};
#else
  return {7, capabilities};
#endif
}
} // namespace sp
