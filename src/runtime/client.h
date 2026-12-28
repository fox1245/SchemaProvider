#pragma once

#include "core/endpoint_facts.h"
#include "core/interface_contract.h"
#include "core/request_facts.h"
#include "codecs/chat.h"
#include "codecs/messages_request.h"
#include "codecs/responses_request.h"
#include "codecs/gemini_request.h"
#include "codecs/interactions_request.h"
#include "codecs/images.h"
#include "codecs/decisions.h"
#include "codecs/embeddings.h"
#include "codecs/moderation.h"
#include "codecs/rerank.h"
#include "codecs/speech.h"
#include "codecs/transcription.h"
#include "codecs/videos.h"
#include "codecs/realtime_translations.h"
#include "codecs/files.h"
#include "codecs/batches.h"
#include "codecs/stores.h"
#include "codecs/tokens.h"
#include "codecs/generations.h"
#include "codecs/auth_tokens.h"
#include "codecs/live_sessions.h"
#include "codecs/skills.h"
#include "codecs/containers.h"
#include "codecs/conversations.h"
#include "codecs/voices.h"
#include "descriptor/presets.h"
#include "runtime/host.h"
#include "runtime/policy.h"
#include "transport/sse_framer.h"

#include <exception>
#include <functional>
#include <memory>
#include <stop_token>
#include <variant>

namespace sp::runtime {

// Out-of-line capability gate checks the actually linked runtime and core.
InterfaceContract interface_contract() noexcept;
class InterfaceContractError final : public std::exception {
 public:
  const char* what() const noexcept override;
};
void require_interface_contract(std::uint32_t expected_revision, std::uint64_t required_capabilities);

using Request = std::variant<chat::Request, messages::Request, responses::Request, gemini::Request, interactions::Request>;
// Immutable outcome owner; messages/raw JSON/native carry can outlive Client.
using Result = std::shared_ptr<const Outcome>;
using sp::as_completion;
using sp::as_error;
using sp::as_failure;
using sp::is_completion;
using sp::is_failure;
using sp::joined_text;

struct RunOptions {
  bool streaming = true;
  // Absolute monotonic deadline, fixed at preparation; includes encoding/waits.
  // If omitted, prepare computes now + Options::default_timeout once.
  std::optional<SteadyTime> deadline;
  std::stop_token stop_token;
  std::optional<RetryPolicy> retry;
  // Per-run overrides of the client-wide stall bounds in Options::transport (transport::
  // TransportOptions documents each). Unset = the client default; zero = disabled for this run;
  // otherwise a positive duration no longer than the admitted ceiling (the default_timeout_ms
  // admission ceiling), else the run starts as an InvalidRequest failure. The bounds apply to every
  // attempt and never extend `deadline`. Typical use: raise `deadline` for a long generation and set
  // idle_timeout so a stalled stream is still noticed in seconds.
  std::optional<std::chrono::milliseconds> connect_timeout;
  std::optional<std::chrono::milliseconds> first_byte_timeout;
  std::optional<std::chrono::milliseconds> idle_timeout;
};

struct Limits {
  std::size_t max_operations = config_defaults::defaults_max_operations;
  std::size_t queued_body_chunks = config_defaults::defaults_queued_body_chunks;
  std::size_t queued_body_bytes = config_defaults::defaults_queued_body_bytes;
  std::size_t max_response_bytes = config_defaults::defaults_max_response_bytes;
  std::size_t max_error_bytes = config_defaults::defaults_max_error_bytes;
  SemanticLimits semantic;
  transport::SseLimits sse;
};

struct Options {
  Options(configuration::PolicySnapshot = configuration::builtin_runtime_policy());
  static Options with_api_key(
      std::string key,
      configuration::PolicySnapshot runtime_policy = configuration::builtin_runtime_policy()) {
    Options options(std::move(runtime_policy));
    options.api_key = std::move(key);
    return options;
  }
  configuration::PolicySnapshot policy;
  std::size_t workers = config_defaults::defaults_workers;
  transport::TransportOptions transport;
  transport::HttpVersion http_version = transport::HttpVersion::Auto;
  std::string ca_file;
  // Host-provided credential; family code selects the auth header. Never log it.
  std::string api_key;
  std::chrono::milliseconds default_timeout{config_defaults::defaults_default_timeout_ms};
  std::chrono::milliseconds slow_callback_threshold{config_defaults::defaults_slow_callback_threshold_ms};
  std::size_t retry_tokens = config_defaults::defaults_retry_tokens;
  double retry_tokens_per_second = config_defaults::defaults_retry_tokens_per_second;
  Limits limits;
};

struct Callbacks {
  // Nonterminal semantic events only. Views are borrowed; callbacks must not block.
  // Ordering: a PartDelta is in the retained partial output before on_event receives it, so every delta a
  // callback was shown is in Failure::partial of a call that then fails, is cancelled or times out. A cancel,
  // stop request or deadline is acted on when the running callback returns (also a cancel made from inside
  // it), and no later event is delivered; a cancel made from another thread between two events lets at most
  // one more event through, and that event is retained too. Wire content received but not yet delivered when
  // the call is cut is not reported. A text PartDelta with empty text is applied but never delivered, so the
  // first text delta of a part carries text; the part's PartBegin and PartSeal are delivered either way.
  std::function<void(const Event&)> on_event;
  // Exactly once, after all events. Result may be retained beyond callback/join.
  std::function<void(Result)> on_outcome;
};

struct Diagnostics {
  std::uint64_t slow_callbacks = 0;
  std::uint64_t callback_exceptions = 0;
};

namespace detail {
struct ClientState;
struct OperationState;
class ClientAccess;
}

// No operation/callback is accepted when the runtime cannot reserve a slot.
class AdmissionError final : public std::exception {
 public:
  const char* what() const noexcept override;
  Result outcome() const noexcept { return outcome_; }
 private:
  explicit AdmissionError(ErrorKind);
  Result outcome_;
  friend class Client;
};

class Operation {
  // Destruction requests nonblocking cancellation; detach relinquishes without it.
 public:
  Operation() = default;
  ~Operation();
  Operation(Operation&&) noexcept;
  Operation& operator=(Operation&&) noexcept;
  Operation(const Operation&) = delete;
  Operation& operator=(const Operation&) = delete;
  void cancel() noexcept;
  void detach() noexcept;
  bool valid() const noexcept;
  // Fences callback return and admission-slot release. Library I/O workers get Misuse, and so does a caller
  // whose Client has a host-pumped executor (runtime/host.h): a Failure of kind Misuse with the reason
  // `runtime.blocking.in_thread` or `runtime.blocking.host_pumped`, returned at once without waiting.
  Result join() const;
 private:
  explicit Operation(std::shared_ptr<detail::OperationState>);
  std::shared_ptr<detail::OperationState> state_;
  friend class Client;
  friend class detail::ClientAccess;
};

// Move-only pre-dispatch admission. Encoding/native validation happens once;
// no executor callback, timer, transport or provider request runs before start().
// The bounded preparation slot is released on abandonment. Views are borrowed
// from this handle; encoded_body may contain sensitive native provider state.
class PreparedRequest {
 public:
  PreparedRequest() = default;
  ~PreparedRequest();
  PreparedRequest(PreparedRequest&&) noexcept;
  PreparedRequest& operator=(PreparedRequest&&) noexcept;
  PreparedRequest(const PreparedRequest&) = delete;
  PreparedRequest& operator=(const PreparedRequest&) = delete;
  // valid() means owned state, not successful preflight; inspect error() as well.
  bool valid() const noexcept;
  const Error* error() const noexcept;
  std::string_view family() const noexcept;
  std::string_view model() const noexcept;
  std::string_view encoded_body() const noexcept;
  SteadyTime deadline() const noexcept;
  const descriptor::ValidatedDescriptor* descriptor() const noexcept;
  const RetryPolicy* retry_policy() const noexcept;
  std::optional<std::uint64_t> max_output_tokens() const noexcept;
  const Limits* limits() const noexcept;
  const NativeContext* native_context() const noexcept;
  std::optional<std::uint64_t> model_invocation_limit() const noexcept;
  // What the typed chat request commits to beyond its body: the service tier, fallback models, plugins, routing and
  // the tools the service runs with their caps. Empty for an endpoint call and for a default-constructed handle.
  const RequestFacts& facts() const noexcept;
  // What the encoder did with the request's cache marks: how many the typed request carried on what it sends, how
  // many were written, and whether the request-level Messages mark was left out for them. A mark the policy says to
  // ignore at this origin is requested and not written. Empty for an endpoint call.
  const CacheMarkReport& cache_marks() const noexcept;
  // The non-chat endpoint a prepared call reaches (`images`, D6), empty for a chat request. It names the codec that
  // reads the answer, which a job's poll shares with its submit; endpoint_facts() names the policy fact and operation.
  std::string_view endpoint() const noexcept;
  // What a prepared endpoint call bills by: the policy fact and operation it reaches (`videos` and `poll`), whether the
  // policy says the provider bills that operation, the model the request names, the client's family, origin and
  // whether that origin is a routing gateway, and for an operation that bills its model the quantities and dimensions
  // of its request (runtime::endpoint_worst_case_cost prices them). Empty for a chat request, for a call that did not
  // prepare and for a default-constructed handle.
  const EndpointFacts& endpoint_facts() const noexcept;
  // The HTTP method and URL the call sends. With the body, they identify a call whose body is empty or read from a
  // file (`GET .../files/{id}`, a part of an upload). Like encoded_body, the URL may be secret: a resumable upload's
  // session URL is as sensitive as the API key, so hash it rather than store or log it.
  std::string_view method() const noexcept;
  std::string_view url() const noexcept;
 private:
  explicit PreparedRequest(std::shared_ptr<detail::OperationState>);
  void release() noexcept;
  std::shared_ptr<detail::OperationState> state_;
  friend class Client;
  friend class detail::ClientAccess;
};

// A prepared non-chat endpoint call (D6) whose outcome is typed. It holds the same admission slot and absolute
// deadline as a PreparedRequest, and a host journals it the same way, from `prepared()`.
template <class Outcome>
class PreparedEndpoint {
 public:
  PreparedEndpoint() = default;
  const PreparedRequest& prepared() const noexcept { return prepared_; }
  bool valid() const noexcept { return prepared_.valid(); }
  const Error* error() const noexcept { return prepared_.error(); }
  // The untyped call, with its slot and deadline, for a host that runs every call through one path:
  // `Client::start(PreparedRequest, Callbacks)` runs it and delivers the untyped Result, and the endpoint's
  // `typed()` (`images::typed`, ...) turns that Result, or one the host journaled and restored, into Outcome.
  PreparedRequest release() && noexcept { return std::move(prepared_); }
 private:
  explicit PreparedEndpoint(PreparedRequest prepared) : prepared_(std::move(prepared)) {}
  PreparedRequest prepared_;
  friend class Client;
};

namespace detail {
inline images::Outcome typed_outcome(const sp::Outcome& outcome, const images::Outcome*) { return images::typed(outcome); }
inline decisions::Outcome typed_outcome(const sp::Outcome& outcome, const decisions::Outcome*) { return decisions::typed(outcome); }
inline embeddings::Outcome typed_outcome(const sp::Outcome& outcome, const embeddings::Outcome*) { return embeddings::typed(outcome); }
inline rerank::Outcome typed_outcome(const sp::Outcome& outcome, const rerank::Outcome*) { return rerank::typed(outcome); }
inline moderation::Outcome typed_outcome(const sp::Outcome& outcome, const moderation::Outcome*) { return moderation::typed(outcome); }
inline speech::Outcome typed_outcome(const sp::Outcome& outcome, const speech::Outcome*) { return speech::typed(outcome); }
inline transcription::Outcome typed_outcome(const sp::Outcome& outcome, const transcription::Outcome*) { return transcription::typed(outcome); }
inline jobs::Outcome typed_outcome(const sp::Outcome& outcome, const jobs::Outcome*) { return jobs::typed(outcome); }
inline jobs::DownloadOutcome typed_outcome(const sp::Outcome& outcome, const jobs::DownloadOutcome*) { return jobs::typed_content(outcome); }
inline videos::PageOutcome typed_outcome(const sp::Outcome& outcome, const videos::PageOutcome*) { return videos::typed_page(outcome); }
inline videos::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const videos::DeleteOutcome*) { return videos::typed_deleted(outcome); }
inline realtime_translations::Outcome typed_outcome(const sp::Outcome& outcome, const realtime_translations::Outcome*) { return realtime_translations::typed(outcome); }
inline files::Outcome typed_outcome(const sp::Outcome& outcome, const files::Outcome*) { return files::typed(outcome); }
inline files::PageOutcome typed_outcome(const sp::Outcome& outcome, const files::PageOutcome*) { return files::typed_page(outcome); }
inline files::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const files::DeleteOutcome*) { return files::typed_deleted(outcome); }
inline files::ProgressOutcome typed_outcome(const sp::Outcome& outcome, const files::ProgressOutcome*) { return files::typed_progress(outcome); }
inline batches::Outcome typed_outcome(const sp::Outcome& outcome, const batches::Outcome*) { return batches::typed(outcome); }
inline batches::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const batches::DeleteOutcome*) { return batches::typed_deleted(outcome); }
inline stores::StoreOutcome typed_outcome(const sp::Outcome& outcome, const stores::StoreOutcome*) { return stores::typed_store(outcome); }
inline stores::FileOutcome typed_outcome(const sp::Outcome& outcome, const stores::FileOutcome*) { return stores::typed_file(outcome); }
inline stores::BatchOutcome typed_outcome(const sp::Outcome& outcome, const stores::BatchOutcome*) { return stores::typed_batch(outcome); }
inline stores::PageOutcome typed_outcome(const sp::Outcome& outcome, const stores::PageOutcome*) { return stores::typed_page(outcome); }
inline stores::SearchOutcome typed_outcome(const sp::Outcome& outcome, const stores::SearchOutcome*) { return stores::typed_search(outcome); }
inline stores::ContentOutcome typed_outcome(const sp::Outcome& outcome, const stores::ContentOutcome*) { return stores::typed_content(outcome); }
inline stores::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const stores::DeleteOutcome*) { return stores::typed_deleted(outcome); }
inline batches::PageOutcome typed_outcome(const sp::Outcome& outcome, const batches::PageOutcome*) { return batches::typed_page(outcome); }
inline tokens::Outcome typed_outcome(const sp::Outcome& outcome, const tokens::Outcome*) { return tokens::typed(outcome); }
inline generations::Outcome typed_outcome(const sp::Outcome& outcome, const generations::Outcome*) { return generations::typed(outcome); }
inline auth_tokens::Outcome typed_outcome(const sp::Outcome& outcome, const auth_tokens::Outcome*) { return auth_tokens::typed(outcome); }
inline auth_tokens::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const auth_tokens::DeleteOutcome*) { return auth_tokens::typed_deleted(outcome); }
inline live_sessions::SessionOutcome typed_outcome(const sp::Outcome& outcome, const live_sessions::SessionOutcome*) { return live_sessions::typed_session(outcome); }
inline live_sessions::ActionOutcome typed_outcome(const sp::Outcome& outcome, const live_sessions::ActionOutcome*) { return live_sessions::typed_action(outcome); }
inline skills::SkillOutcome typed_outcome(const sp::Outcome& outcome, const skills::SkillOutcome*) { return skills::typed_skill(outcome); }
inline skills::VersionOutcome typed_outcome(const sp::Outcome& outcome, const skills::VersionOutcome*) { return skills::typed_version(outcome); }
inline skills::PageOutcome typed_outcome(const sp::Outcome& outcome, const skills::PageOutcome*) { return skills::typed_page(outcome); }
inline skills::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const skills::DeleteOutcome*) { return skills::typed_deleted(outcome); }
inline containers::ContainerOutcome typed_outcome(const sp::Outcome& outcome, const containers::ContainerOutcome*) { return containers::typed_container(outcome); }
inline containers::FileOutcome typed_outcome(const sp::Outcome& outcome, const containers::FileOutcome*) { return containers::typed_file(outcome); }
inline containers::PageOutcome typed_outcome(const sp::Outcome& outcome, const containers::PageOutcome*) { return containers::typed_page(outcome); }
inline containers::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const containers::DeleteOutcome*) { return containers::typed_deleted(outcome); }
inline conversations::ConversationOutcome typed_outcome(const sp::Outcome& outcome, const conversations::ConversationOutcome*) { return conversations::typed_conversation(outcome); }
inline conversations::ItemOutcome typed_outcome(const sp::Outcome& outcome, const conversations::ItemOutcome*) { return conversations::typed_item(outcome); }
inline conversations::PageOutcome typed_outcome(const sp::Outcome& outcome, const conversations::PageOutcome*) { return conversations::typed_page(outcome); }
inline conversations::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const conversations::DeleteOutcome*) { return conversations::typed_deleted(outcome); }
inline voices::VoiceOutcome typed_outcome(const sp::Outcome& outcome, const voices::VoiceOutcome*) { return voices::typed_voice(outcome); }
inline voices::ConsentOutcome typed_outcome(const sp::Outcome& outcome, const voices::ConsentOutcome*) { return voices::typed_consent(outcome); }
inline voices::PageOutcome typed_outcome(const sp::Outcome& outcome, const voices::PageOutcome*) { return voices::typed_page(outcome); }
inline voices::DeleteOutcome typed_outcome(const sp::Outcome& outcome, const voices::DeleteOutcome*) { return voices::typed_deleted(outcome); }
}  // namespace detail
// A started non-chat endpoint call. Like an Operation, destruction requests cancellation and detach relinquishes it;
// join waits for the typed outcome, the one the callback received; like Operation::join it is refused at once, as a
// `Misuse` failure, where it could not be waited for (a library thread, or a host-pumped executor).
template <class Outcome>
class EndpointCall {
 public:
  EndpointCall() = default;
  void cancel() noexcept { operation_.cancel(); }
  void detach() noexcept { operation_.detach(); }
  bool valid() const noexcept { return operation_.valid(); }
  Outcome join() const { return detail::typed_outcome(*operation_.join(), static_cast<const Outcome*>(nullptr)); }
 private:
  explicit EndpointCall(Operation operation) : operation_(std::move(operation)) {}
  Operation operation_;
  friend class Client;
};

class Client {
 public:
  // One immutable descriptor/credential-origin and one shared retry budget.
  // Invalid options throw ConfigError with fixed, non-sensitive diagnostics.
  // This constructor runs the call on the default worker pool over libcurl, and is defined by sp_transport.
  explicit Client(descriptor::ValidatedDescriptor, Options = {});
  Client(descriptor::ValidatedDescriptor descriptor, std::string api_key)
      : Client(std::move(descriptor), Options::with_api_key(std::move(api_key))) {}
  // The host seam (runtime/host.h), defined by sp_runtime and independent of libcurl: the Client runs its work on
  // `executor` and sends every HTTP attempt through `transport`. A null `executor` selects the default worker pool,
  // which a build without threads (SP_THREADS=OFF) does not have; a null `transport` has no default. The constructor
  // throws descriptor::ConfigError, at `/executor` or `/transport`, and builds nothing.
  Client(descriptor::ValidatedDescriptor, Options, std::shared_ptr<Executor> executor, std::shared_ptr<HostTransport> transport);
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  Client(Client&&) noexcept;
  Client& operator=(Client&&) noexcept;
  // Holds a bounded slot and the original absolute deadline. An initial error
  // is observable before a durable dispatch receipt or money reservation.
  PreparedRequest prepare(Request, RunOptions = {});
  // Consumes a preparation belonging to this Client; never re-encodes it.
  Operation start(PreparedRequest, Callbacks = {});
  // Accepted operations always deliver on the executor, including preflight failures.
  // Capacity/shutdown/moved-client rejection throws AdmissionError; no callback runs.
  Operation start(Request, RunOptions = {}, Callbacks = {});
  // AdmissionError is translated to the same owned Failure result.
  // `complete`, in all its forms below, waits for the call to finish, so it needs a thread that is not the one the
  // call's work runs on. It never runs a loop of its own: from an I/O or executor thread, or when the executor is
  // host-pumped (`Executor::host_pumped`), it returns a Failure of kind Misuse at once, with the reason
  // `runtime.blocking.in_thread` or `runtime.blocking.host_pumped`, and sends nothing. A host-pumped host calls
  // `start` and takes the outcome in `Callbacks::on_outcome`. The destructor does not wait in that case either.
  Result complete(Request, RunOptions = {});
  Result complete(PreparedRequest);
  // Non-chat endpoints (D6). A call uses this client's origin, credential and descriptor headers, and shares its
  // admission slots, retry budget, deadline handling and error classification. The policy's endpoint fact for the
  // origin admits it. A call the provider charges for once it accepts it is not retried once it may have reached
  // the provider. Calls are buffered.
  PreparedEndpoint<images::Outcome> prepare(images::Request, RunOptions = {});
  images::Outcome complete(images::Request, RunOptions = {});
  images::Outcome complete(PreparedEndpoint<images::Outcome>);
  EndpointCall<images::Outcome> start(PreparedEndpoint<images::Outcome>, std::function<void(images::Outcome)> on_outcome = {});
  PreparedEndpoint<decisions::Outcome> prepare(decisions::Request, RunOptions = {});
  decisions::Outcome complete(decisions::Request, RunOptions = {});
  decisions::Outcome complete(PreparedEndpoint<decisions::Outcome>);
  EndpointCall<decisions::Outcome> start(PreparedEndpoint<decisions::Outcome>, std::function<void(decisions::Outcome)> on_outcome = {});
  PreparedEndpoint<embeddings::Outcome> prepare(embeddings::Request, RunOptions = {});
  embeddings::Outcome complete(embeddings::Request, RunOptions = {});
  embeddings::Outcome complete(PreparedEndpoint<embeddings::Outcome>);
  EndpointCall<embeddings::Outcome> start(PreparedEndpoint<embeddings::Outcome>, std::function<void(embeddings::Outcome)> on_outcome = {});
  PreparedEndpoint<rerank::Outcome> prepare(rerank::Request, RunOptions = {});
  rerank::Outcome complete(rerank::Request, RunOptions = {});
  rerank::Outcome complete(PreparedEndpoint<rerank::Outcome>);
  EndpointCall<rerank::Outcome> start(PreparedEndpoint<rerank::Outcome>, std::function<void(rerank::Outcome)> on_outcome = {});
  PreparedEndpoint<moderation::Outcome> prepare(moderation::Request, RunOptions = {});
  moderation::Outcome complete(moderation::Request, RunOptions = {});
  moderation::Outcome complete(PreparedEndpoint<moderation::Outcome>);
  EndpointCall<moderation::Outcome> start(PreparedEndpoint<moderation::Outcome>, std::function<void(moderation::Outcome)> on_outcome = {});
  PreparedEndpoint<speech::Outcome> prepare(speech::Request, RunOptions = {});
  speech::Outcome complete(speech::Request, RunOptions = {});
  speech::Outcome complete(PreparedEndpoint<speech::Outcome>);
  EndpointCall<speech::Outcome> start(PreparedEndpoint<speech::Outcome>, std::function<void(speech::Outcome)> on_outcome = {});
  PreparedEndpoint<transcription::Outcome> prepare(transcription::Request, RunOptions = {});
  transcription::Outcome complete(transcription::Request, RunOptions = {});
  transcription::Outcome complete(PreparedEndpoint<transcription::Outcome>);
  EndpointCall<transcription::Outcome> start(PreparedEndpoint<transcription::Outcome>, std::function<void(transcription::Outcome)> on_outcome = {});
  // Provider jobs: a video submit answers with the job's state. Poll its handle until the job finishes, then
  // download each output. A poll and a download are never charged, so they retry as ordinary reads do.
  PreparedEndpoint<jobs::Outcome> prepare(videos::Request, RunOptions = {});
  PreparedEndpoint<videos::PageOutcome> prepare(videos::List, RunOptions = {});
  PreparedEndpoint<videos::DeleteOutcome> prepare(videos::Delete, RunOptions = {});
  PreparedEndpoint<jobs::Outcome> prepare(videos::Remix, RunOptions = {});
  PreparedEndpoint<jobs::Outcome> prepare(jobs::Poll, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(jobs::Download, RunOptions = {});
  jobs::Outcome complete(videos::Request, RunOptions = {});
  videos::PageOutcome complete(videos::List, RunOptions = {});
  videos::DeleteOutcome complete(videos::Delete, RunOptions = {});
  jobs::Outcome complete(videos::Remix, RunOptions = {});
  jobs::Outcome complete(jobs::Poll, RunOptions = {});
  jobs::DownloadOutcome complete(jobs::Download, RunOptions = {});
  jobs::Outcome complete(PreparedEndpoint<jobs::Outcome>);
  videos::PageOutcome complete(PreparedEndpoint<videos::PageOutcome>);
  videos::DeleteOutcome complete(PreparedEndpoint<videos::DeleteOutcome>);
  jobs::DownloadOutcome complete(PreparedEndpoint<jobs::DownloadOutcome>);
  EndpointCall<jobs::Outcome> start(PreparedEndpoint<jobs::Outcome>, std::function<void(jobs::Outcome)> on_outcome = {});
  EndpointCall<videos::PageOutcome> start(PreparedEndpoint<videos::PageOutcome>, std::function<void(videos::PageOutcome)> on_outcome = {});
  EndpointCall<videos::DeleteOutcome> start(PreparedEndpoint<videos::DeleteOutcome>, std::function<void(videos::DeleteOutcome)> on_outcome = {});
  EndpointCall<jobs::DownloadOutcome> start(PreparedEndpoint<jobs::DownloadOutcome>, std::function<void(jobs::DownloadOutcome)> on_outcome = {});
  // Provider files (D7) at this client's origin: upload, get, list, delete, and download the content of a file the
  // provider made. None is charged. An upload is not retried once it may have reached the provider, unless the
  // retry policy accepts duplicate risk; reads are.
  PreparedEndpoint<files::Outcome> prepare(files::Upload, RunOptions = {});
  PreparedEndpoint<files::Outcome> prepare(files::Get, RunOptions = {});
  PreparedEndpoint<files::PageOutcome> prepare(files::List, RunOptions = {});
  PreparedEndpoint<files::DeleteOutcome> prepare(files::Delete, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(files::Download, RunOptions = {});
  files::Outcome complete(files::Upload, RunOptions = {});
  files::Outcome complete(files::Get, RunOptions = {});
  files::PageOutcome complete(files::List, RunOptions = {});
  files::DeleteOutcome complete(files::Delete, RunOptions = {});
  jobs::DownloadOutcome complete(files::Download, RunOptions = {});
  files::Outcome complete(PreparedEndpoint<files::Outcome>);
  files::PageOutcome complete(PreparedEndpoint<files::PageOutcome>);
  files::DeleteOutcome complete(PreparedEndpoint<files::DeleteOutcome>);
  EndpointCall<files::Outcome> start(PreparedEndpoint<files::Outcome>, std::function<void(files::Outcome)> on_outcome = {});
  EndpointCall<files::PageOutcome> start(PreparedEndpoint<files::PageOutcome>, std::function<void(files::PageOutcome)> on_outcome = {});
  EndpointCall<files::DeleteOutcome> start(PreparedEndpoint<files::DeleteOutcome>, std::function<void(files::DeleteOutcome)> on_outcome = {});
  // A chunked upload, one step per call; each answers with the advanced session, and the file once it is whole.
  PreparedEndpoint<files::ProgressOutcome> prepare(files::Start, RunOptions = {});
  PreparedEndpoint<files::ProgressOutcome> prepare(files::Part, RunOptions = {});
  PreparedEndpoint<files::ProgressOutcome> prepare(files::Complete, RunOptions = {});
  PreparedEndpoint<files::ProgressOutcome> prepare(files::Query, RunOptions = {});
  PreparedEndpoint<files::ProgressOutcome> prepare(files::Cancel, RunOptions = {});
  files::ProgressOutcome complete(files::Start, RunOptions = {});
  files::ProgressOutcome complete(files::Part, RunOptions = {});
  files::ProgressOutcome complete(files::Complete, RunOptions = {});
  files::ProgressOutcome complete(files::Query, RunOptions = {});
  files::ProgressOutcome complete(files::Cancel, RunOptions = {});
  files::ProgressOutcome complete(PreparedEndpoint<files::ProgressOutcome>);
  EndpointCall<files::ProgressOutcome> start(PreparedEndpoint<files::ProgressOutcome>, std::function<void(files::ProgressOutcome)> on_outcome = {});
  // Batches (D7) at this client's origin. A submit is charged once the provider accepts it; a get, a cancel, a
  // deletion and a download of the results are not.
  PreparedEndpoint<batches::Outcome> prepare(batches::Submit, RunOptions = {});
  PreparedEndpoint<batches::Outcome> prepare(batches::Get, RunOptions = {});
  PreparedEndpoint<batches::Outcome> prepare(batches::Cancel, RunOptions = {});
  PreparedEndpoint<batches::DeleteOutcome> prepare(batches::Delete, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(batches::Results, RunOptions = {});
  PreparedEndpoint<batches::PageOutcome> prepare(batches::List, RunOptions = {});
  batches::Outcome complete(batches::Submit, RunOptions = {});
  batches::Outcome complete(batches::Get, RunOptions = {});
  batches::Outcome complete(batches::Cancel, RunOptions = {});
  batches::DeleteOutcome complete(batches::Delete, RunOptions = {});
  jobs::DownloadOutcome complete(batches::Results, RunOptions = {});
  batches::PageOutcome complete(batches::List, RunOptions = {});
  batches::PageOutcome complete(PreparedEndpoint<batches::PageOutcome>);
  batches::Outcome complete(PreparedEndpoint<batches::Outcome>);
  batches::DeleteOutcome complete(PreparedEndpoint<batches::DeleteOutcome>);
  EndpointCall<batches::Outcome> start(PreparedEndpoint<batches::Outcome>, std::function<void(batches::Outcome)> on_outcome = {});
  EndpointCall<batches::DeleteOutcome> start(PreparedEndpoint<batches::DeleteOutcome>, std::function<void(batches::DeleteOutcome)> on_outcome = {});
  // Provider-side search stores (D7): OpenAI vector stores and Google file search stores, each call resolved from the
  // policy's `stores` facts by its operation. A call that may store or index (OpenAI create, search, file_add,
  // batch_create; Google import) is billed by a fee that is not per request, so it has no cost bound, and it is not sent
  // again once it may have reached the provider. The others are free, and retried as reads.
  PreparedEndpoint<stores::StoreOutcome> prepare(stores::Create, RunOptions = {});
  PreparedEndpoint<stores::StoreOutcome> prepare(stores::Get, RunOptions = {});
  PreparedEndpoint<stores::PageOutcome> prepare(stores::List, RunOptions = {});
  PreparedEndpoint<stores::StoreOutcome> prepare(stores::Update, RunOptions = {});
  PreparedEndpoint<stores::DeleteOutcome> prepare(stores::Delete, RunOptions = {});
  PreparedEndpoint<stores::SearchOutcome> prepare(stores::Search, RunOptions = {});
  PreparedEndpoint<stores::FileOutcome> prepare(stores::AddFile, RunOptions = {});
  PreparedEndpoint<stores::FileOutcome> prepare(stores::GetFile, RunOptions = {});
  PreparedEndpoint<stores::PageOutcome> prepare(stores::ListFiles, RunOptions = {});
  PreparedEndpoint<stores::FileOutcome> prepare(stores::UpdateFile, RunOptions = {});
  PreparedEndpoint<stores::DeleteOutcome> prepare(stores::DeleteFile, RunOptions = {});
  PreparedEndpoint<stores::ContentOutcome> prepare(stores::FileContent, RunOptions = {});
  PreparedEndpoint<stores::BatchOutcome> prepare(stores::CreateBatch, RunOptions = {});
  PreparedEndpoint<stores::BatchOutcome> prepare(stores::Import, RunOptions = {});
  PreparedEndpoint<stores::BatchOutcome> prepare(stores::Poll, RunOptions = {});
  PreparedEndpoint<stores::BatchOutcome> prepare(stores::Cancel, RunOptions = {});
  stores::StoreOutcome complete(stores::Create, RunOptions = {});
  stores::StoreOutcome complete(stores::Get, RunOptions = {});
  stores::PageOutcome complete(stores::List, RunOptions = {});
  stores::StoreOutcome complete(stores::Update, RunOptions = {});
  stores::DeleteOutcome complete(stores::Delete, RunOptions = {});
  stores::SearchOutcome complete(stores::Search, RunOptions = {});
  stores::FileOutcome complete(stores::AddFile, RunOptions = {});
  stores::FileOutcome complete(stores::GetFile, RunOptions = {});
  stores::PageOutcome complete(stores::ListFiles, RunOptions = {});
  stores::FileOutcome complete(stores::UpdateFile, RunOptions = {});
  stores::DeleteOutcome complete(stores::DeleteFile, RunOptions = {});
  stores::ContentOutcome complete(stores::FileContent, RunOptions = {});
  stores::BatchOutcome complete(stores::CreateBatch, RunOptions = {});
  stores::BatchOutcome complete(stores::Import, RunOptions = {});
  stores::BatchOutcome complete(stores::Poll, RunOptions = {});
  stores::BatchOutcome complete(stores::Cancel, RunOptions = {});
  stores::StoreOutcome complete(PreparedEndpoint<stores::StoreOutcome>);
  stores::FileOutcome complete(PreparedEndpoint<stores::FileOutcome>);
  stores::BatchOutcome complete(PreparedEndpoint<stores::BatchOutcome>);
  stores::PageOutcome complete(PreparedEndpoint<stores::PageOutcome>);
  stores::SearchOutcome complete(PreparedEndpoint<stores::SearchOutcome>);
  stores::ContentOutcome complete(PreparedEndpoint<stores::ContentOutcome>);
  stores::DeleteOutcome complete(PreparedEndpoint<stores::DeleteOutcome>);
  EndpointCall<stores::StoreOutcome> start(PreparedEndpoint<stores::StoreOutcome>, std::function<void(stores::StoreOutcome)> on_outcome = {});
  EndpointCall<stores::FileOutcome> start(PreparedEndpoint<stores::FileOutcome>, std::function<void(stores::FileOutcome)> on_outcome = {});
  EndpointCall<stores::BatchOutcome> start(PreparedEndpoint<stores::BatchOutcome>, std::function<void(stores::BatchOutcome)> on_outcome = {});
  EndpointCall<stores::PageOutcome> start(PreparedEndpoint<stores::PageOutcome>, std::function<void(stores::PageOutcome)> on_outcome = {});
  EndpointCall<stores::SearchOutcome> start(PreparedEndpoint<stores::SearchOutcome>, std::function<void(stores::SearchOutcome)> on_outcome = {});
  EndpointCall<stores::ContentOutcome> start(PreparedEndpoint<stores::ContentOutcome>, std::function<void(stores::ContentOutcome)> on_outcome = {});
  EndpointCall<stores::DeleteOutcome> start(PreparedEndpoint<stores::DeleteOutcome>, std::function<void(stores::DeleteOutcome)> on_outcome = {});
  EndpointCall<batches::PageOutcome> start(PreparedEndpoint<batches::PageOutcome>, std::function<void(batches::PageOutcome)> on_outcome = {});
  // Token counting (D7): the input tokens of a chat request of this client's family, without running it. Free.
  PreparedEndpoint<tokens::Outcome> prepare(tokens::Count, RunOptions = {});
  tokens::Outcome complete(tokens::Count, RunOptions = {});
  PreparedEndpoint<tokens::Outcome> prepare(tokens::GooglePrompt, RunOptions = {});
  tokens::Outcome complete(tokens::GooglePrompt, RunOptions = {});
  tokens::Outcome complete(PreparedEndpoint<tokens::Outcome>);
  EndpointCall<tokens::Outcome> start(PreparedEndpoint<tokens::Outcome>, std::function<void(tokens::Outcome)> on_outcome = {});
  // OpenRouter generation statistics, by generation id. A read: free, and retried as one.
  PreparedEndpoint<generations::Outcome> prepare(generations::Get, RunOptions = {});
  generations::Outcome complete(generations::Get, RunOptions = {});
  generations::Outcome complete(PreparedEndpoint<generations::Outcome>);
  EndpointCall<generations::Outcome> start(PreparedEndpoint<generations::Outcome>, std::function<void(generations::Outcome)> on_outcome = {});
  // Ephemeral auth tokens for Google Live Interactions (`POST/DELETE .../interactions/{id}/auth_tokens`).
  PreparedEndpoint<auth_tokens::Outcome> prepare(auth_tokens::Create, RunOptions = {});
  PreparedEndpoint<auth_tokens::DeleteOutcome> prepare(auth_tokens::Delete, RunOptions = {});
  auth_tokens::Outcome complete(auth_tokens::Create, RunOptions = {});
  auth_tokens::DeleteOutcome complete(auth_tokens::Delete, RunOptions = {});
  auth_tokens::Outcome complete(PreparedEndpoint<auth_tokens::Outcome>);
  auth_tokens::DeleteOutcome complete(PreparedEndpoint<auth_tokens::DeleteOutcome>);
  EndpointCall<auth_tokens::Outcome> start(PreparedEndpoint<auth_tokens::Outcome>, std::function<void(auth_tokens::Outcome)> on_outcome = {});
  EndpointCall<auth_tokens::DeleteOutcome> start(PreparedEndpoint<auth_tokens::DeleteOutcome>, std::function<void(auth_tokens::DeleteOutcome)> on_outcome = {});
  // OpenAI GPT-Live HTTP REST endpoints (D8-rev3): WebRTC SDP create/fork, stored recording download, and SIP controls.
  PreparedEndpoint<live_sessions::SessionOutcome> prepare(live_sessions::Create, RunOptions = {});
  PreparedEndpoint<live_sessions::SessionOutcome> prepare(live_sessions::Fork, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(live_sessions::DownloadRecording, RunOptions = {});
  PreparedEndpoint<live_sessions::ActionOutcome> prepare(live_sessions::Accept, RunOptions = {});
  PreparedEndpoint<live_sessions::ActionOutcome> prepare(live_sessions::Reject, RunOptions = {});
  PreparedEndpoint<live_sessions::ActionOutcome> prepare(live_sessions::Hangup, RunOptions = {});
  PreparedEndpoint<live_sessions::ActionOutcome> prepare(live_sessions::Refer, RunOptions = {});
  live_sessions::SessionOutcome complete(live_sessions::Create, RunOptions = {});
  live_sessions::SessionOutcome complete(live_sessions::Fork, RunOptions = {});
  jobs::DownloadOutcome complete(live_sessions::DownloadRecording, RunOptions = {});
  live_sessions::ActionOutcome complete(live_sessions::Accept, RunOptions = {});
  live_sessions::ActionOutcome complete(live_sessions::Reject, RunOptions = {});
  live_sessions::ActionOutcome complete(live_sessions::Hangup, RunOptions = {});
  live_sessions::ActionOutcome complete(live_sessions::Refer, RunOptions = {});
  live_sessions::SessionOutcome complete(PreparedEndpoint<live_sessions::SessionOutcome>);
  live_sessions::ActionOutcome complete(PreparedEndpoint<live_sessions::ActionOutcome>);
  EndpointCall<live_sessions::SessionOutcome> start(PreparedEndpoint<live_sessions::SessionOutcome>, std::function<void(live_sessions::SessionOutcome)> on_outcome = {});
  EndpointCall<live_sessions::ActionOutcome> start(PreparedEndpoint<live_sessions::ActionOutcome>, std::function<void(live_sessions::ActionOutcome)> on_outcome = {});
  // OpenAI Skills (`/v1/skills`, versions, and binary bundle content).
  PreparedEndpoint<skills::SkillOutcome> prepare(skills::Create, RunOptions = {});
  PreparedEndpoint<skills::SkillOutcome> prepare(skills::Get, RunOptions = {});
  PreparedEndpoint<skills::PageOutcome> prepare(skills::List, RunOptions = {});
  PreparedEndpoint<skills::SkillOutcome> prepare(skills::Update, RunOptions = {});
  PreparedEndpoint<skills::DeleteOutcome> prepare(skills::Delete, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(skills::DownloadContent, RunOptions = {});
  PreparedEndpoint<skills::VersionOutcome> prepare(skills::CreateVersion, RunOptions = {});
  PreparedEndpoint<skills::VersionOutcome> prepare(skills::GetVersion, RunOptions = {});
  PreparedEndpoint<skills::PageOutcome> prepare(skills::ListVersions, RunOptions = {});
  PreparedEndpoint<skills::DeleteOutcome> prepare(skills::DeleteVersion, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(skills::DownloadVersionContent, RunOptions = {});
  skills::SkillOutcome complete(skills::Create, RunOptions = {});
  skills::SkillOutcome complete(skills::Get, RunOptions = {});
  skills::PageOutcome complete(skills::List, RunOptions = {});
  skills::SkillOutcome complete(skills::Update, RunOptions = {});
  skills::DeleteOutcome complete(skills::Delete, RunOptions = {});
  jobs::DownloadOutcome complete(skills::DownloadContent, RunOptions = {});
  skills::VersionOutcome complete(skills::CreateVersion, RunOptions = {});
  skills::VersionOutcome complete(skills::GetVersion, RunOptions = {});
  skills::PageOutcome complete(skills::ListVersions, RunOptions = {});
  skills::DeleteOutcome complete(skills::DeleteVersion, RunOptions = {});
  jobs::DownloadOutcome complete(skills::DownloadVersionContent, RunOptions = {});
  skills::SkillOutcome complete(PreparedEndpoint<skills::SkillOutcome>);
  skills::VersionOutcome complete(PreparedEndpoint<skills::VersionOutcome>);
  skills::PageOutcome complete(PreparedEndpoint<skills::PageOutcome>);
  skills::DeleteOutcome complete(PreparedEndpoint<skills::DeleteOutcome>);
  EndpointCall<skills::SkillOutcome> start(PreparedEndpoint<skills::SkillOutcome>, std::function<void(skills::SkillOutcome)> on_outcome = {});
  EndpointCall<skills::VersionOutcome> start(PreparedEndpoint<skills::VersionOutcome>, std::function<void(skills::VersionOutcome)> on_outcome = {});
  EndpointCall<skills::PageOutcome> start(PreparedEndpoint<skills::PageOutcome>, std::function<void(skills::PageOutcome)> on_outcome = {});
  EndpointCall<skills::DeleteOutcome> start(PreparedEndpoint<skills::DeleteOutcome>, std::function<void(skills::DeleteOutcome)> on_outcome = {});
  // OpenAI Containers (`/v1/containers`, container files, and binary file content).
  PreparedEndpoint<containers::ContainerOutcome> prepare(containers::Create, RunOptions = {});
  PreparedEndpoint<containers::ContainerOutcome> prepare(containers::Get, RunOptions = {});
  PreparedEndpoint<containers::PageOutcome> prepare(containers::List, RunOptions = {});
  PreparedEndpoint<containers::DeleteOutcome> prepare(containers::Delete, RunOptions = {});
  PreparedEndpoint<containers::FileOutcome> prepare(containers::CreateFile, RunOptions = {});
  PreparedEndpoint<containers::FileOutcome> prepare(containers::GetFile, RunOptions = {});
  PreparedEndpoint<containers::PageOutcome> prepare(containers::ListFiles, RunOptions = {});
  PreparedEndpoint<containers::DeleteOutcome> prepare(containers::DeleteFile, RunOptions = {});
  PreparedEndpoint<jobs::DownloadOutcome> prepare(containers::DownloadFileContent, RunOptions = {});
  containers::ContainerOutcome complete(containers::Create, RunOptions = {});
  containers::ContainerOutcome complete(containers::Get, RunOptions = {});
  containers::PageOutcome complete(containers::List, RunOptions = {});
  containers::DeleteOutcome complete(containers::Delete, RunOptions = {});
  containers::FileOutcome complete(containers::CreateFile, RunOptions = {});
  containers::FileOutcome complete(containers::GetFile, RunOptions = {});
  containers::PageOutcome complete(containers::ListFiles, RunOptions = {});
  containers::DeleteOutcome complete(containers::DeleteFile, RunOptions = {});
  jobs::DownloadOutcome complete(containers::DownloadFileContent, RunOptions = {});
  containers::ContainerOutcome complete(PreparedEndpoint<containers::ContainerOutcome>);
  containers::FileOutcome complete(PreparedEndpoint<containers::FileOutcome>);
  containers::PageOutcome complete(PreparedEndpoint<containers::PageOutcome>);
  containers::DeleteOutcome complete(PreparedEndpoint<containers::DeleteOutcome>);
  EndpointCall<containers::ContainerOutcome> start(PreparedEndpoint<containers::ContainerOutcome>, std::function<void(containers::ContainerOutcome)> on_outcome = {});
  EndpointCall<containers::FileOutcome> start(PreparedEndpoint<containers::FileOutcome>, std::function<void(containers::FileOutcome)> on_outcome = {});
  EndpointCall<containers::PageOutcome> start(PreparedEndpoint<containers::PageOutcome>, std::function<void(containers::PageOutcome)> on_outcome = {});
  EndpointCall<containers::DeleteOutcome> start(PreparedEndpoint<containers::DeleteOutcome>, std::function<void(containers::DeleteOutcome)> on_outcome = {});
  // OpenAI Conversations (`/v1/conversations` and `/v1/conversations/{id}/items`).
  PreparedEndpoint<conversations::ConversationOutcome> prepare(conversations::Create, RunOptions = {});
  PreparedEndpoint<conversations::ConversationOutcome> prepare(conversations::Get, RunOptions = {});
  PreparedEndpoint<conversations::ConversationOutcome> prepare(conversations::Update, RunOptions = {});
  PreparedEndpoint<conversations::DeleteOutcome> prepare(conversations::Delete, RunOptions = {});
  PreparedEndpoint<conversations::PageOutcome> prepare(conversations::CreateItems, RunOptions = {});
  PreparedEndpoint<conversations::ItemOutcome> prepare(conversations::GetItem, RunOptions = {});
  PreparedEndpoint<conversations::PageOutcome> prepare(conversations::ListItems, RunOptions = {});
  PreparedEndpoint<conversations::ConversationOutcome> prepare(conversations::DeleteItem, RunOptions = {});
  conversations::ConversationOutcome complete(conversations::Create, RunOptions = {});
  conversations::ConversationOutcome complete(conversations::Get, RunOptions = {});
  conversations::ConversationOutcome complete(conversations::Update, RunOptions = {});
  conversations::DeleteOutcome complete(conversations::Delete, RunOptions = {});
  conversations::PageOutcome complete(conversations::CreateItems, RunOptions = {});
  conversations::ItemOutcome complete(conversations::GetItem, RunOptions = {});
  conversations::PageOutcome complete(conversations::ListItems, RunOptions = {});
  conversations::ConversationOutcome complete(conversations::DeleteItem, RunOptions = {});
  conversations::ConversationOutcome complete(PreparedEndpoint<conversations::ConversationOutcome>);
  conversations::ItemOutcome complete(PreparedEndpoint<conversations::ItemOutcome>);
  conversations::PageOutcome complete(PreparedEndpoint<conversations::PageOutcome>);
  conversations::DeleteOutcome complete(PreparedEndpoint<conversations::DeleteOutcome>);
  EndpointCall<conversations::ConversationOutcome> start(PreparedEndpoint<conversations::ConversationOutcome>, std::function<void(conversations::ConversationOutcome)> on_outcome = {});
  EndpointCall<conversations::ItemOutcome> start(PreparedEndpoint<conversations::ItemOutcome>, std::function<void(conversations::ItemOutcome)> on_outcome = {});
  EndpointCall<conversations::PageOutcome> start(PreparedEndpoint<conversations::PageOutcome>, std::function<void(conversations::PageOutcome)> on_outcome = {});
  EndpointCall<conversations::DeleteOutcome> start(PreparedEndpoint<conversations::DeleteOutcome>, std::function<void(conversations::DeleteOutcome)> on_outcome = {});
  // OpenAI Voices & Voice Consents (`/v1/audio/voices`, `/v1/audio/voice_consents`).
  PreparedEndpoint<voices::VoiceOutcome> prepare(voices::Create, RunOptions = {});
  PreparedEndpoint<voices::VoiceOutcome> prepare(voices::Get, RunOptions = {});
  PreparedEndpoint<voices::PageOutcome> prepare(voices::List, RunOptions = {});
  PreparedEndpoint<voices::DeleteOutcome> prepare(voices::Delete, RunOptions = {});
  PreparedEndpoint<voices::ConsentOutcome> prepare(voices::CreateConsent, RunOptions = {});
  PreparedEndpoint<voices::ConsentOutcome> prepare(voices::GetConsent, RunOptions = {});
  PreparedEndpoint<voices::PageOutcome> prepare(voices::ListConsents, RunOptions = {});
  PreparedEndpoint<voices::ConsentOutcome> prepare(voices::UpdateConsent, RunOptions = {});
  PreparedEndpoint<voices::DeleteOutcome> prepare(voices::DeleteConsent, RunOptions = {});
  voices::VoiceOutcome complete(voices::Create, RunOptions = {});
  voices::VoiceOutcome complete(voices::Get, RunOptions = {});
  voices::PageOutcome complete(voices::List, RunOptions = {});
  voices::DeleteOutcome complete(voices::Delete, RunOptions = {});
  voices::ConsentOutcome complete(voices::CreateConsent, RunOptions = {});
  voices::ConsentOutcome complete(voices::GetConsent, RunOptions = {});
  voices::PageOutcome complete(voices::ListConsents, RunOptions = {});
  voices::ConsentOutcome complete(voices::UpdateConsent, RunOptions = {});
  voices::DeleteOutcome complete(voices::DeleteConsent, RunOptions = {});
  voices::VoiceOutcome complete(PreparedEndpoint<voices::VoiceOutcome>);
  voices::ConsentOutcome complete(PreparedEndpoint<voices::ConsentOutcome>);
  voices::PageOutcome complete(PreparedEndpoint<voices::PageOutcome>);
  voices::DeleteOutcome complete(PreparedEndpoint<voices::DeleteOutcome>);
  EndpointCall<voices::VoiceOutcome> start(PreparedEndpoint<voices::VoiceOutcome>, std::function<void(voices::VoiceOutcome)> on_outcome = {});
  EndpointCall<voices::ConsentOutcome> start(PreparedEndpoint<voices::ConsentOutcome>, std::function<void(voices::ConsentOutcome)> on_outcome = {});
  EndpointCall<voices::PageOutcome> start(PreparedEndpoint<voices::PageOutcome>, std::function<void(voices::PageOutcome)> on_outcome = {});
  EndpointCall<voices::DeleteOutcome> start(PreparedEndpoint<voices::DeleteOutcome>, std::function<void(voices::DeleteOutcome)> on_outcome = {});
  // Ephemeral client secrets for OpenAI Realtime Translations (`POST /v1/realtime/translations/client_secrets`).
  PreparedEndpoint<realtime_translations::Outcome> prepare(realtime_translations::CreateClientSecret, RunOptions = {});
  realtime_translations::Outcome complete(realtime_translations::CreateClientSecret, RunOptions = {});
  realtime_translations::Outcome complete(PreparedEndpoint<realtime_translations::Outcome>);
  EndpointCall<realtime_translations::Outcome> start(PreparedEndpoint<realtime_translations::Outcome>, std::function<void(realtime_translations::Outcome)> on_outcome = {});
  Diagnostics diagnostics() const noexcept;
 private:
  explicit Client(std::shared_ptr<detail::ClientState>);
  // The admission and option checks every call shares; `encode` fills the operation's wire request and model.
  PreparedRequest prepare_call(RunOptions, const std::function<void(detail::OperationState&, std::optional<Error>&)>& encode);
  // An endpoint call's wire request from its encoder's result (D6). `endpoint` names the codec that reads the answer;
  // `facts` gives what endpoint_facts() reports once the call encoded.
  template <class Encoded> PreparedRequest prepare_endpoint(RunOptions, std::string_view endpoint,
                                                           const std::function<std::variant<Encoded, Error>()>& encode,
                                                           const std::function<EndpointFacts()>& facts);
  // `complete` and `start` for a prepared endpoint call of any typed outcome.
  template <class Outcome> Outcome complete_endpoint(PreparedEndpoint<Outcome>);
  template <class Outcome> EndpointCall<Outcome> start_endpoint(PreparedEndpoint<Outcome>, std::function<void(Outcome)>);
  std::shared_ptr<detail::ClientState> state_;
  friend class detail::ClientAccess;
};

}  // namespace sp::runtime
