#include "codecs/response_jobs.h"
#include "codecs/reason.h"

namespace sp::jobs {
namespace {
std::optional<Handle> handle_of(const descriptor::ValidatedDescriptor& descriptor, const std::vector<Message>& messages,
                                const ServedModel& model) {
  if (descriptor.family() != "openai.responses") return std::nullopt;
  for (const auto& message : messages)
    if (!message.id.empty()) return Handle{"responses", std::string(descriptor.base_url()), message.id, model.requested};
  return std::nullopt;
}
responses::Request lifecycle_request(const Handle& handle, responses::Lifecycle lifecycle) {
  responses::Request request;
  request.model = handle.model;
  request.lifecycle = lifecycle;
  request.response_id = handle.id;
  return request;
}
}  // namespace

std::optional<Handle> from_response(const descriptor::ValidatedDescriptor& descriptor, const Completion& completion) {
  return handle_of(descriptor, completion.messages, completion.model);
}
responses::Request response_poll(const Handle& handle) {
  return lifecycle_request(handle, responses::Lifecycle::Get);
}
responses::Request response_cancel(const Handle& handle) {
  return lifecycle_request(handle, responses::Lifecycle::Cancel);
}
responses::Request response_delete(const Handle& handle) {
  return lifecycle_request(handle, responses::Lifecycle::Delete);
}
Outcome response_state(const descriptor::ValidatedDescriptor& descriptor, const sp::Outcome& outcome) {
  State state;
  if (const auto* failure = std::get_if<Failure>(&outcome)) {
    const bool terminal_remote = failure->error.reason == reason::responses::remote_failure.code ||
                                 failure->error.reason == reason::responses::remote_failure_status.code;
    if (!terminal_remote) return *failure;
    const bool cancelled = failure->error.kind == ErrorKind::Cancelled;
    state.status = cancelled ? Status::Cancelled : Status::Failed;
    state.raw_status = cancelled ? "cancelled" : "failed";
    if (auto handle = handle_of(descriptor, failure->partial.messages, failure->partial.model)) state.handle = std::move(*handle);
    state.attempt = failure->error.attempt;
    state.raw_events = failure->partial.raw_events;
    return state;
  }
  const auto& completion = std::get<Completion>(outcome);
  if (auto handle = from_response(descriptor, completion)) state.handle = std::move(*handle);
  state.raw_status = completion.stop.raw;
  state.status = completion.stop.kind == StopKind::Pending ? (completion.stop.raw == "queued" ? Status::Pending : Status::Running)
               : completion.stop.raw == "cancelled" ? Status::Cancelled
               : completion.stop.raw == "deleted" ? Status::Completed
               : completion.stop.kind == StopKind::Unknown ? Status::Unknown
               : Status::Completed;
  state.usage = completion.usage;
  state.model = completion.model;
  state.attempt = completion.attempt;
  state.raw_events = completion.raw_events;
  return state;
}
}  // namespace sp::jobs
