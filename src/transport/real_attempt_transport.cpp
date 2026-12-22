// The libcurl backend of the runtime client. Everything here is the only place the runtime meets
// libcurl, so sp_runtime itself stays free of it: a program that only uses an existing Client (the
// graph engine, for one) never loads libcurl or the libraries it pulls in. Constructing a Client
// through the public constructor requires linking this library.
#include "runtime/testing.h"
#include "transport/http_transport_internal.h"

namespace sp::runtime::detail {
std::shared_ptr<AttemptTransport> make_real_attempt_transport(transport::TransportOptions options) {
  return transport::detail::make_direct_http_transport(std::move(options));
}
}  // namespace sp::runtime::detail

namespace sp::runtime {
Client::Client(descriptor::ValidatedDescriptor descriptor, Options options)
    : Client((require_interface_contract(EXPECTED_INTERFACE_REVISION, capability::RequiredProvider),
              detail::ClientAccess::make(std::move(descriptor), std::move(options), {}, {}, {},
                                         &detail::make_real_attempt_transport))) {}
}  // namespace sp::runtime
