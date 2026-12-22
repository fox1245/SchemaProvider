#pragma once

// Private direct seam between sp_transport and real_attempt_transport.cpp.
// Not part of an installed interface.
#include "runtime/testing.h"
#include "transport/http_transport.h"

#include <memory>

namespace sp::transport::detail {

std::shared_ptr<runtime::detail::DirectAttemptTransport> make_direct_http_transport(TransportOptions options);

}  // namespace sp::transport::detail
