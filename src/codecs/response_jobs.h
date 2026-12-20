#pragma once
// Background responses as provider jobs (D6): converts an accepted background or incomplete
// response into a Handle, builds poll/cancel/delete requests for `openai.responses`, and reduces
// any poll/cancel/delete outcome to a jobs::Outcome.
#include "codecs/jobs.h"
#include "codecs/responses_request.h"
#include "core/value.h"
#include "descriptor/descriptor.h"
#include <optional>

namespace sp::jobs {
// A handle from a `Completion` carrying a non-empty response id; empty when not a Responses
// descriptor or no message id was captured.
std::optional<Handle> from_response(const descriptor::ValidatedDescriptor&, const Completion&);
// Requests that inspect, cancel, or delete the stored response the handle names.
responses::Request response_poll(const Handle&);
responses::Request response_cancel(const Handle&);
responses::Request response_delete(const Handle&);
// The job state of a response outcome: Pending (`queued`), Running (`in_progress`), Cancelled,
// Failed, Completed, or Unknown. Transport and protocol failures stay `Failure`.
Outcome response_state(const descriptor::ValidatedDescriptor&, const sp::Outcome&);
}  // namespace sp::jobs
