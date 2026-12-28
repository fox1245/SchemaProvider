#pragma once
#include <cstdint>

namespace sp {
// This scalar ABI handshake is intentionally independent of request/value layout.
// The implementation is out-of-line, so a consumer checks the library it loaded,
// not just the headers it compiled. The package remains pre-stable.
struct InterfaceContract {
  std::uint32_t revision;
  std::uint64_t capabilities;
};
inline constexpr std::uint32_t EXPECTED_INTERFACE_REVISION = 7;
namespace capability {
inline constexpr std::uint64_t TypedRuntime = 1ULL << 0;
inline constexpr std::uint64_t PreparedAdmission = 1ULL << 1;
inline constexpr std::uint64_t NullableUsage = 1ULL << 2;
inline constexpr std::uint64_t All5Native = 1ULL << 3;
inline constexpr std::uint64_t TrustedArchive = 1ULL << 4;
inline constexpr std::uint64_t OrderedWireEvents = 1ULL << 5;
// The transport has a native socket implementation for this platform: POSIX descriptors on
// Linux and macOS, Winsock events on Windows. A platform without one is not granted this bit,
// so provider construction fails closed there.
inline constexpr std::uint64_t NativeSocketRuntime = 1ULL << 6;
inline constexpr std::uint64_t RetainedJsonSize = 1ULL << 7;
inline constexpr std::uint64_t CompleteAttemptEvidence = 1ULL << 8;
// The library sends OpenRouterRouting::max_price and binds it into native replay. A library
// built before the field has smaller request layouts and would not send the cap. It lacks this
// bit, so a consumer's require_interface_contract call with RequiredProvider refuses it; its own
// Client construction checks only the constants it was built with.
inline constexpr std::uint64_t OpenRouterRoutingMaxPrice = 1ULL << 9;
// sp::Error carries `reason`. A library built before the member has a smaller Error, which a consumer
// built with this header would read past, so it lacks this bit and a require_interface_contract call
// with RequiredProvider refuses it.
inline constexpr std::uint64_t ErrorReason = 1ULL << 10;
// Every request has `extensions`, the top-level members the policy admits (#32). A library built before the member has
// smaller requests and would not send them, so it lacks this bit and a require_interface_contract call with
// RequiredProvider refuses it.
inline constexpr std::uint64_t PolicyAdmittedExtensions = 1ULL << 11;
// sp::Completion carries `secret` (#132). A library built before the member has a smaller Completion, which a
// consumer built with this header would read past, so it lacks this bit and a require_interface_contract call
// with RequiredProvider refuses it.
inline constexpr std::uint64_t CompletionSecret = 1ULL << 12;
// The runtime has the public host seam (runtime/host.h): Executor with `host_pumped`, HostTransport and
// Client(descriptor, options, executor, transport). A library built before it has no such constructor and an
// Executor without the virtual, so a host that supplies its own executor requires this bit itself; the bit is not
// part of RequiredProvider, which a consumer that never uses the seam keeps meeting.
inline constexpr std::uint64_t HostSeam = 1ULL << 13;
// Text, Media and ToolResult carry `cache`, Messages tool definitions carry `cache` and a Messages request carries
// `system_blocks`: the typed cache marks. A library built before them has smaller part and request layouts, which a
// consumer built with this header would read past, so it lacks this bit and a require_interface_contract call with
// RequiredProvider refuses it.
inline constexpr std::uint64_t PartCacheMarks = 1ULL << 14;
// ServedModel (Completion::model, PartialCompletion::model) carries `served_by`, the upstream a routing gateway named. A
// library built before the member has a smaller ServedModel, which a consumer built with this header would read past, so
// it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t ServedByUpstream = 1ULL << 15;
// transport::TransportOptions carries `connection_cache_size`, the size of libcurl's connection cache. A library built
// before the member has a smaller TransportOptions (and so a smaller runtime::Options), which a consumer built with this
// header would read past, and it keeps idle connections only up to libcurl's own default; it lacks this bit and a
// require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t TransportConnectionCache = 1ULL << 16;
// The archive has the libsodium-backed host custody (core/native_archive.h): create_header,
// rotate_header, retire_key_in_header, NativeArchive::open_custody, seal and open. A build
// without libsodium lacks this bit and answers those calls with ErrorKind::Unsupported
// (reason "archive.custody.unavailable"). The bit is not part of RequiredProvider, so an
// embedder that uses only local file custody keeps meeting RequiredProvider.
inline constexpr std::uint64_t HostArchiveCustody = 1ULL << 17;
// descriptor::CatalogueEntry carries `control_values`, and the policy reads temperature and control values from the
// model catalogue. A library built before them has a smaller CatalogueEntry, which a consumer built with this header
// would read past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t ModelControlFacts = 1ULL << 18;
// Chat, Responses and Interactions requests carry `tool_choice`, the typed choice of what the model may call. A library
// built before the member has smaller requests and would send no choice, so it lacks this bit and a
// require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t TypedToolChoice = 1ULL << 19;
// runtime::worst_case_cost bounds a non-chat endpoint call that bills its model from the quantities and dimensions its
// prepared facts state (PreparedRequest::endpoint_facts), and runtime::endpoint_worst_case_cost returns that bound with
// its lines. A library built before them answers `Unmodeled` for every billed endpoint call, so a host that admits
// endpoint calls by their bound requires this bit itself; the bit is not part of RequiredProvider, which a host that
// refuses endpoint calls keeps meeting.
inline constexpr std::uint64_t EndpointCostBounds = 1ULL << 20;
// configuration::RuntimeValues and configuration::AdmissionValues carry the realtime and WebSocket members
// (`realtime_*` and `ws_*`), and the option structs of realtime sessions and of the WebSocket transport read their
// defaults from them. A library built before the members has smaller value structs, which a consumer built with this
// header would read past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t RealtimeRuntimeDefaults = 1ULL << 21;
// chat::AudioOutput carries `voice_id`, a custom voice sent as {"id": ...}, and `voice` is always sent as a preset name.
// A library built before the member has a smaller AudioOutput, which a consumer built with this header would read
// past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t ChatVoiceId = 1ULL << 22;
// descriptor::ExtensionFact carries `prices`, the extension values that change the price of a call, and RequestFacts
// carries `priced_extensions`, which the cost bound and the estimate read. A library built before the members has a
// smaller ExtensionFact and RequestFacts, which a consumer built with this header would read past, so it lacks this
// bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t PricedExtensions = 1ULL << 23;
// EndpointFacts carries `service_tier` and `max_price`, and pricing::EndpointBound carries `route_ceiling`, `pinned` and
// `pin`. A library built before the members has smaller structs, which a consumer built with this header would read
// past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t EndpointTierAndPin = 1ULL << 24;
// descriptor::EndpointFact carries `output_cap`, the realtime option that caps a response's output tokens, which
// realtime::response_bound and pricing::realtime_response_bound read, and realtime::Setup carries `turn_detection`. A
// library built before the members has a smaller EndpointFact and Setup, which a consumer built with this header would
// read past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t RealtimeResponseBound = 1ULL << 25;
// pricing::ModelPrice carries `cache_read_audio`, the rate of a cached audio input token, which the estimate and the
// bounds read. A library built before the member has a smaller ModelPrice, which a consumer built with this header would
// read past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t CachedAudioPrice = 1ULL << 26;
// decisions::Request carries `assets`, the images OpenRouter's Decisions request takes under a key (decisions::Asset holds
// one), and descriptor::EndpointFact carries `asset_formats`, the image types the member takes and the format each is sent
// under. A library built before the members has a smaller Request and EndpointFact, which a consumer built with this
// header would read past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t DecisionAssets = 1ULL << 27;
// files::File carries `shape`, the wire shape of the endpoint that held the file, and descriptor::EndpointFact carries
// `max_file_bytes` and `file_names`, a files endpoint's file size limit and file name rules, which files::encode reads. A
// library built before the members has a smaller File and EndpointFact, which a consumer built with this header would read
// past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t ProviderFileShape = 1ULL << 28;
// descriptor::CatalogueEntry carries `endpoints`, a routing gateway's endpoint rows (descriptor::EndpointRow), which
// ModelCatalogue::endpoints reads, and transport::SourceReport carries `endpoint_rows` and `endpoint_gaps`. A library built
// before the members has a smaller CatalogueEntry and SourceReport, which a consumer built with this header would read
// past, so it lacks this bit and a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t GatewayEndpointRows = 1ULL << 29;
// transport::Result carries `trailers`, transport::Callbacks carries `on_trailers`, and transport::TransportOptions
// carries `max_trailer_bytes`. A library built before the members has smaller transport structs, which a consumer
// built with this header would read past, so it lacks this bit and require_interface_contract refuses it.
inline constexpr std::uint64_t ResponseTrailers = 1ULL << 30;
// responses::ReasoningOptions carries `persistent_deadline`/`context`/`mode`, HostedTool carries ClockTool and
// VideoReadTool, responses::Request carries `background`/`lifecycle`/`response_id`, and pricing::ModelPrice carries
// `cache_write_12h`. A library built before the members has smaller structs, which a consumer built with this header
// would read past, so it lacks this bit and require_interface_contract refuses it.
inline constexpr std::uint64_t ResponsesPersistentAndLifecycle = 1ULL << 31;
// Live Interactions full-duplex codec (`GoogleLiveInteractionsCodec`), 3-lane `realtime::Session` pacing,
// `auth_tokens` endpoint, and hybrid duration+token pricing (D8-rev2). A library built before them lacks these
// fields and endpoints, so a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t LiveInteractionsDuplex = 1ULL << 32;
// OpenAI GPT-Live full-duplex codec (`OpenAILiveCodec`), `realtime::Endpoint::OpenAILive`, `realtime::LiveRole`,
// `sp::live_sessions` REST operations (WebRTC SDP create/fork, recording download, SIP accept/reject/hangup/refer),
// and GPT-Live `realtime::Command`/`Event` extensions (D8-rev3). A library built before them lacks these fields and
// endpoints, so a require_interface_contract call with RequiredProvider refuses it.
inline constexpr std::uint64_t OpenAILiveSessions = 1ULL << 33;
// OpenAI Responses active tools parity: CustomTool, ApplyPatchTool, NamespaceTool, ProgrammaticToolCallingTool,
// ShellTool local/container_reference/inline skills, BYOT client ToolSearchTool, allowed_callers/async/output_schema,
// image_generation gif/svg/complexity, file_search filters/ranking_options, and web_search content/image settings.
inline constexpr std::uint64_t ResponsesToolsParity = 1ULL << 34;
// OpenAI Skills (/v1/skills, versions, binary content) and Containers (/v1/containers, files, binary content).
inline constexpr std::uint64_t OpenAISkillsAndContainers = 1ULL << 35;
// OpenAI Realtime Translations (/v1/realtime/translations, client_secrets) and OpenAI Videos (/v1/videos,
// jobs::State progress/metadata, jobs::Download::variant).
inline constexpr std::uint64_t OpenAITranslationsAndVideos = 1ULL << 36;
// OpenAI Conversations (/v1/conversations, items) and Voices/Voice Consents (/v1/audio/voices, /v1/audio/voice_consents).
inline constexpr std::uint64_t OpenAIConversationsAndVoices = 1ULL << 37;
// OpenAI Responses WebSocket (wss://api.openai.com/v1/responses: multiplexing, steering, content_part_buffer).
inline constexpr std::uint64_t OpenAIResponsesWebSocket = 1ULL << 38;
// Google Live Translate (echo_target_language), Google Transcribe Live (transcription_language_codes,
// transcription_vocabulary), and Nano Banana 3 image controls (gemini::ImageConfig background/task/person_generation,
// interactions::ImageResponseFormat::background, interactions::Request::image_task).
inline constexpr std::uint64_t GoogleAudioAndImageParity = 1ULL << 39;
// Genie 4 interactive world streaming over Live Interactions: WorldSetup, WorldReferenceImage, UserAction,
// VideoDelta, AudioDelta::{sample_rate,channels}, and step.delta/step.stop media and cumulative usage decoding.
inline constexpr std::uint64_t GenieWorldStreaming = 1ULL << 40;
// Google contents-only counting and tokens::Result::billable_characters grow the token counting interface.
inline constexpr std::uint64_t GooglePromptCount = 1ULL << 41;
inline constexpr std::uint64_t RequiredProvider = TypedRuntime | PreparedAdmission |
    NullableUsage | All5Native | TrustedArchive | OrderedWireEvents | NativeSocketRuntime |
    RetainedJsonSize | CompleteAttemptEvidence | OpenRouterRoutingMaxPrice | ErrorReason | PolicyAdmittedExtensions |
    CompletionSecret | PartCacheMarks | ServedByUpstream | TransportConnectionCache | ModelControlFacts | TypedToolChoice |
    RealtimeRuntimeDefaults | ChatVoiceId | PricedExtensions | EndpointTierAndPin | RealtimeResponseBound | CachedAudioPrice | DecisionAssets | ProviderFileShape |
    GatewayEndpointRows | ResponseTrailers | ResponsesPersistentAndLifecycle | LiveInteractionsDuplex | OpenAILiveSessions |
    ResponsesToolsParity | OpenAISkillsAndContainers | OpenAITranslationsAndVideos | OpenAIConversationsAndVoices |
    OpenAIResponsesWebSocket | GoogleAudioAndImageParity | GenieWorldStreaming | GooglePromptCount;
}
InterfaceContract core_interface_contract() noexcept;
std::uint32_t codec_interface_revision() noexcept;
} // namespace sp
