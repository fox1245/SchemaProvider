#include "grpc/client.h"

#include "grpc/compression_internal.h"
#include "sp/build_config.h"
#include "transport/http_transport.h"

#if SP_BUILD_GRPC_NGHTTP2
// Interface declared in transport/h2_transport.h (forward-only here until Phase 5 adds h2_transport.h).
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stop_token>

namespace sp::grpc {
namespace {

std::string ascii_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool header_safe_value(std::string_view s) noexcept {
  for (const char c : s) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc == '\r' || uc == '\n' || uc == '\0') return false;
  }
  return true;
}

bool valid_grpc_content_type(std::string_view ct, transport::GrpcWireMode mode) noexcept {
  const std::string lower = ascii_lower(ct);
  if (mode == transport::GrpcWireMode::NativeGrpc) {
    return lower == "application/grpc" || lower == "application/grpc+proto" ||
           lower.starts_with("application/grpc;") || lower.starts_with("application/grpc+proto;");
  }
  return lower == "application/grpc-web" || lower == "application/grpc-web+proto" ||
         lower.starts_with("application/grpc-web;") || lower.starts_with("application/grpc-web+proto;");
}

std::optional<std::string_view> find_header(const std::vector<transport::Header>& list,
                                            std::string_view lower_name) noexcept {
  for (const auto& h : list) {
    if (h.name == lower_name) return h.value;
  }
  return std::nullopt;
}

GrpcFailure make_local_failure(sp::ErrorKind kind,
                               StatusCode grpc_code,
                               std::string message,
                               sp::RetrySafety safety = sp::RetrySafety::NotSent,
                               std::string reason = {}) {
  GrpcFailure f;
  f.grpc_status = grpc_code;
  f.grpc_message = message;
  f.error.kind = kind;
  f.error.retry_class = sp::RetryClass::Never;
  f.error.retry_safety = safety;
  f.error.safe_message = std::move(message);
  f.error.reason = std::move(reason);
  return f;
}

bool validate_metadata_list(const ValidatedGrpcDescriptor& desc,
                            const std::vector<transport::Header>& list,
                            std::vector<transport::Header>& out,
                            std::string& error_out) {
  for (const auto& h : list) {
    const std::string lname = ascii_lower(h.name);
    if (!desc.metadata_allowed(lname)) {
      error_out = "metadata header not in bundle metadata_allowlist: " + lname;
      return false;
    }
    if (!header_safe_value(h.value)) {
      error_out = "metadata header contains control characters";
      return false;
    }
    if (lname.ends_with("-bin")) {
      std::string decoded;
      if (!decode_grpc_base64(h.value, decoded, 65536u)) {
        error_out = "binary metadata header (-bin) must be valid base64";
        return false;
      }
    }
    out.push_back(transport::Header{lname, h.value});
  }
  return true;
}

bool parse_trailer_status_block(const std::vector<transport::Header>& headers,
                                std::size_t max_details_bytes,
                                std::optional<StatusCode>& out_code,
                                std::string& out_message,
                                std::optional<RpcStatus>& out_details,
                                std::string& error_out) {
  std::optional<StatusCode> found_code;
  for (const auto& h : headers) {
    if (h.name == "grpc-status") {
      const auto parsed = parse_status_code(h.value);
      if (!parsed) {
        error_out = "invalid grpc-status value";
        return false;
      }
      if (found_code && *found_code != *parsed) {
        error_out = "contradictory duplicate grpc-status headers";
        return false;
      }
      found_code = *parsed;
    }
  }
  if (!found_code) return true;

  if (out_code && *out_code != *found_code) {
    error_out = "contradictory grpc-status between initial headers and trailers";
    return false;
  }
  out_code = *found_code;

  if (const auto msg_hdr = find_header(headers, "grpc-message")) {
    if (!percent_decode_grpc_message(*msg_hdr, out_message)) {
      error_out = "invalid percent-encoded UTF-8 in grpc-message";
      return false;
    }
  }
  if (const auto det_hdr = find_header(headers, "grpc-status-details-bin")) {
    std::string raw_bin;
    if (!decode_grpc_base64(*det_hdr, raw_bin, max_details_bytes)) {
      error_out = "invalid base64 in grpc-status-details-bin";
      return false;
    }
    RpcStatus parsed_status;
    if (!decode_rpc_status(raw_bin, parsed_status, max_details_bytes)) {
      error_out = "malformed google.rpc.Status in grpc-status-details-bin";
      return false;
    }
    out_details = std::move(parsed_status);
  }
  return true;
}

sp::Error map_transport_failure(const transport::Result& tr, bool output_observed) {
  sp::Error err;
  err.http_status = tr.http_status;
  err.safe_message = tr.detail.empty() ? "transport failure" : tr.detail;
  err.attempt.request_may_have_left = tr.attempt.reached >= transport::Stage::RequestStarted;
  err.attempt.request_body_bytes = tr.attempt.request_body_bytes;
  err.attempt.response_head_seen = tr.attempt.response_head_seen;
  err.attempt.transport_internal_resends = tr.attempt.transport_internal_resends;

  if (tr.status == transport::Status::Cancelled) {
    err.kind = sp::ErrorKind::Cancelled;
  } else if (tr.status == transport::Status::DeadlineExceeded) {
    err.kind = sp::ErrorKind::DeadlineExceeded;
  } else {
    switch (tr.failure) {
      case transport::FailureKind::ResponseTooLarge: err.kind = sp::ErrorKind::ResourceLimit; break;
      case transport::FailureKind::Truncated: err.kind = sp::ErrorKind::Truncated; break;
      case transport::FailureKind::Protocol: err.kind = sp::ErrorKind::ProtocolCorrupt; break;
      case transport::FailureKind::ConnectTimeout:
      case transport::FailureKind::FirstByteTimeout:
      case transport::FailureKind::IdleTimeout: err.kind = sp::ErrorKind::DeadlineExceeded; break;
      default: err.kind = sp::ErrorKind::Transport; break;
    }
  }

  if (output_observed) err.retry_safety = sp::RetrySafety::OutputObserved;
  else if (tr.attempt.reached < transport::Stage::RequestStarted) err.retry_safety = sp::RetrySafety::NotSent;
  else err.retry_safety = sp::RetrySafety::PossiblyAccepted;
  return err;
}

std::string build_url(std::string_view base_url, std::string_view path) {
  if (base_url.ends_with('/')) base_url.remove_suffix(1);
  std::string out(base_url);
  out.append(path);
  return out;
}

}  // namespace

struct GrpcCallHandle::State {
  std::mutex mu;
  std::shared_ptr<runtime::HostAttempt> attempt;
  std::unique_ptr<std::stop_callback<std::function<void()>>> stop_cb;
  bool cancelled = false;
  bool done = false;

  void cancel() noexcept {
    std::shared_ptr<runtime::HostAttempt> target;
    {
      std::lock_guard lock(mu);
      if (done || cancelled) return;
      cancelled = true;
      target = attempt;
    }
    if (target) target->cancel();
  }

  void resume() noexcept {
    std::shared_ptr<runtime::HostAttempt> target;
    {
      std::lock_guard lock(mu);
      if (!done) target = attempt;
    }
    if (target) target->resume();
  }
};

GrpcCallHandle::~GrpcCallHandle() {
  if (state_) state_->cancel();
}
void GrpcCallHandle::cancel() noexcept {
  if (state_) state_->cancel();
}
void GrpcCallHandle::resume() noexcept {
  if (state_) state_->resume();
}
void GrpcCallHandle::detach() noexcept { state_.reset(); }

struct GrpcClientStream::State {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  std::optional<GrpcUnaryOutcome> outcome;
};

GrpcClientStream::~GrpcClientStream() { state_.reset(); }
bool GrpcClientStream::send(const GrpcMessage&) { return false; }
bool GrpcClientStream::half_close() { return false; }
void GrpcClientStream::cancel() noexcept {}
void GrpcClientStream::detach() noexcept { state_.reset(); }
#if SP_BUILD_THREADS
GrpcUnaryOutcome GrpcClientStream::join() {
  if (!state_) {
    return make_local_failure(sp::ErrorKind::Misuse, StatusCode::FailedPrecondition, "invalid client stream");
  }
  std::unique_lock lock(state_->mu);
  state_->cv.wait(lock, [&] { return state_->done; });
  return *state_->outcome;
}
#endif

struct GrpcBidiStream::State {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  std::optional<GrpcStreamOutcome> outcome;
};

GrpcBidiStream::~GrpcBidiStream() { state_.reset(); }
bool GrpcBidiStream::send(const GrpcMessage&) { return false; }
bool GrpcBidiStream::half_close() { return false; }
void GrpcBidiStream::resume() noexcept {}
void GrpcBidiStream::cancel() noexcept {}
void GrpcBidiStream::detach() noexcept { state_.reset(); }
#if SP_BUILD_THREADS
GrpcStreamOutcome GrpcBidiStream::join() {
  if (!state_) {
    return make_local_failure(sp::ErrorKind::Misuse, StatusCode::FailedPrecondition, "invalid bidi stream");
  }
  std::unique_lock lock(state_->mu);
  state_->cv.wait(lock, [&] { return state_->done; });
  return *state_->outcome;
}
#endif

GrpcClient::GrpcClient(ValidatedGrpcDescriptor descriptor,
                       ClientOptions options,
                       std::shared_ptr<runtime::HostTransport> transport,
                       std::shared_ptr<transport::H2StreamTransport> h2_transport)
    : descriptor_(std::move(descriptor)),
      options_(std::move(options)),
      transport_(std::move(transport)),
      h2_transport_(std::move(h2_transport)) {}

GrpcClient::~GrpcClient() = default;

GrpcCallHandle GrpcClient::unary_async(std::string_view method_path,
                                       const GrpcMessage& request,
                                       std::function<void(const GrpcUnaryOutcome&)> on_done,
                                       CallOptions call_options) {
  auto latest = std::make_shared<std::optional<GrpcMessage>>();
  ServerStreamCallbacks cbs;
  cbs.on_message = [latest](const GrpcMessage& msg) {
    *latest = msg;
    return true;
  };
  cbs.on_done = [latest, cb = std::move(on_done)](const GrpcStreamOutcome& outcome) {
    if (!cb) return;
    if (const auto* fail = std::get_if<GrpcFailure>(&outcome)) {
      cb(*fail);
      return;
    }
    const auto& ok = std::get<GrpcStreamCompletion>(outcome);
    if (ok.message_count != 1 || !*latest) {
      cb(make_local_failure(sp::ErrorKind::Truncated, StatusCode::Internal,
                            "unary RPC completed without exactly 1 message",
                            sp::RetrySafety::OutputObserved));
      return;
    }
    cb(GrpcUnaryCompletion{std::move(**latest), ok.initial_metadata, ok.trailing_metadata});
  };
  // Reject non-Unary methods before dispatching; share implementation with server_stream.
  return start_unary_or_server_stream(method_path, RpcKind::Unary, request, std::move(cbs),
                                      std::move(call_options));
}

#if SP_BUILD_THREADS
GrpcUnaryOutcome GrpcClient::unary(std::string_view method_path,
                                   const GrpcMessage& request,
                                   CallOptions call_options) {
  if (transport::on_io_thread()) {
    return make_local_failure(sp::ErrorKind::Misuse, StatusCode::FailedPrecondition,
                              "blocking unary() cannot run on transport I/O thread",
                              sp::RetrySafety::NotSent, "grpc.blocking.in_thread");
  }
  struct WaitState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::optional<GrpcUnaryOutcome> outcome;
  };
  auto ws = std::make_shared<WaitState>();
  auto handle = unary_async(
      method_path, request,
      [ws](const GrpcUnaryOutcome& res) {
        std::lock_guard lock(ws->mu);
        ws->outcome = res;
        ws->done = true;
        ws->cv.notify_all();
      },
      std::move(call_options));
  handle.detach();
  std::unique_lock lock(ws->mu);
  ws->cv.wait(lock, [&] { return ws->done; });
  return *ws->outcome;
}
#endif

GrpcCallHandle GrpcClient::server_stream(std::string_view method_path,
                                         const GrpcMessage& request,
                                         ServerStreamCallbacks callbacks,
                                         CallOptions call_options) {
  return start_unary_or_server_stream(method_path, RpcKind::ServerStream, request, std::move(callbacks),
                                      std::move(call_options));
}

GrpcCallHandle GrpcClient::start_unary_or_server_stream(std::string_view method_path,
                                                        RpcKind expected_kind,
                                                        const GrpcMessage& request,
                                                        ServerStreamCallbacks callbacks,
                                                        CallOptions call_options) {
  auto fail_immediate = [&](GrpcFailure f) -> GrpcCallHandle {
    if (callbacks.on_done) callbacks.on_done(f);
    return {};
  };

  if (!transport_) {
    return fail_immediate(make_local_failure(sp::ErrorKind::InvalidConfig, StatusCode::FailedPrecondition,
                                             "no HostTransport configured"));
  }
  if (!descriptor::valid_origin(options_.base_url)) {
    return fail_immediate(make_local_failure(sp::ErrorKind::InvalidConfig, StatusCode::InvalidArgument,
                                             "invalid or non-HTTPS non-loopback base_url"));
  }
  const MethodDef* method = descriptor_.find_method(method_path);
  if (!method) {
    return fail_immediate(make_local_failure(sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                                             "method not found in schema bundle"));
  }
  const RpcKind kind = method->kind();
  if (kind != expected_kind) {
    const std::string msg = expected_kind == RpcKind::Unary
                                ? "method is not Unary"
                                : "method is not ServerStream (use unary/unary_async or open_client_stream/open_bidi_stream)";
    return fail_immediate(make_local_failure(sp::ErrorKind::InvalidRequest, StatusCode::InvalidArgument, msg));
  }
  if (call_options.stop_token.stop_requested()) {
    return fail_immediate(make_local_failure(sp::ErrorKind::Cancelled, StatusCode::Cancelled,
                                             "call cancelled before dispatch"));
  }

  const Compression comp = call_options.compression.value_or(options_.compression);
  if (comp == Compression::Gzip && !detail::gzip_supported()) {
    return fail_immediate(make_local_failure(sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                                             "gzip compression not enabled in this build"));
  }

  const auto now = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point deadline;
  if (call_options.deadline) {
    deadline = *call_options.deadline;
  } else {
    const auto timeout = call_options.timeout.value_or(options_.default_timeout);
    if (timeout.count() <= 0) {
      return fail_immediate(make_local_failure(sp::ErrorKind::InvalidRequest, StatusCode::InvalidArgument,
                                               "non-positive gRPC timeout"));
    }
    deadline = now + timeout;
  }
  if (deadline <= now) {
    return fail_immediate(make_local_failure(sp::ErrorKind::DeadlineExceeded, StatusCode::DeadlineExceeded,
                                             "deadline already expired before dispatch"));
  }

  std::vector<transport::Header> outgoing_headers;
  std::string meta_err;
  if (!validate_metadata_list(descriptor_, options_.default_metadata, outgoing_headers, meta_err) ||
      !validate_metadata_list(descriptor_, call_options.metadata, outgoing_headers, meta_err)) {
    return fail_immediate(make_local_failure(sp::ErrorKind::InvalidRequest, StatusCode::InvalidArgument, meta_err));
  }

  std::string encoded_msg;
  if (auto cerr = encode_message(descriptor_, method->input_index, request, encoded_msg, options_.limits.codec)) {
    const auto ek = cerr->code == CodecErrorCode::ResourceLimit ? sp::ErrorKind::ResourceLimit
                                                                : sp::ErrorKind::InvalidRequest;
    return fail_immediate(make_local_failure(ek, StatusCode::InvalidArgument, cerr->message));
  }

  std::string payload = std::move(encoded_msg);
  const bool compressed = (comp == Compression::Gzip);
  if (compressed) {
    std::string gz;
    const auto cs = detail::gzip_compress_bounded(payload, options_.limits.max_frame_bytes, gz);
    if (cs == detail::CompressionStatus::Unsupported) {
      return fail_immediate(make_local_failure(sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                                               "gzip compression unavailable"));
    }
    if (cs == detail::CompressionStatus::ResourceLimit) {
      return fail_immediate(make_local_failure(sp::ErrorKind::ResourceLimit, StatusCode::ResourceExhausted,
                                               "compressed request exceeds max_frame_bytes"));
    }
    if (cs != detail::CompressionStatus::Ok) {
      return fail_immediate(make_local_failure(sp::ErrorKind::InvalidRequest, StatusCode::Internal,
                                               "gzip compression failed"));
    }
    payload = std::move(gz);
  }

  std::string framed_body;
  if (!transport::encode_grpc_frame(payload, compressed, options_.limits.max_frame_bytes, framed_body)) {
    return fail_immediate(make_local_failure(sp::ErrorKind::ResourceLimit, StatusCode::InvalidArgument,
                                             "encoded request exceeds max_frame_bytes"));
  }

  transport::HttpRequest req;
  req.method = "POST";
  req.url = build_url(options_.base_url, method->path);
  req.body = std::move(framed_body);
  req.deadline = deadline;
  req.ca_file = options_.ca_file;
  req.connect_timeout = call_options.connect_timeout.value_or(options_.connect_timeout.value_or(std::chrono::milliseconds{0}));
  if (req.connect_timeout->count() <= 0) req.connect_timeout.reset();
  req.first_byte_timeout = call_options.first_byte_timeout.value_or(options_.first_byte_timeout.value_or(std::chrono::milliseconds{0}));
  if (req.first_byte_timeout->count() <= 0) req.first_byte_timeout.reset();
  req.idle_timeout = call_options.idle_timeout.value_or(options_.idle_timeout.value_or(std::chrono::milliseconds{0}));
  if (req.idle_timeout->count() <= 0) req.idle_timeout.reset();

  if (options_.wire_mode == transport::GrpcWireMode::NativeGrpc) {
    if (req.url.starts_with("http://") && options_.allow_cleartext_h2_loopback) {
      req.http_version = transport::HttpVersion::Http2PriorKnowledge;
    } else {
      req.http_version = transport::HttpVersion::Auto;
    }
    req.headers.push_back({"content-type", "application/grpc+proto"});
    req.headers.push_back({"te", "trailers"});
  } else {
    req.http_version = transport::HttpVersion::Auto;
    req.headers.push_back({"content-type", "application/grpc-web+proto"});
  }
  req.headers.push_back({"grpc-timeout", format_grpc_timeout(deadline - now)});
  req.headers.push_back({"grpc-encoding", compressed ? "gzip" : "identity"});
  req.headers.push_back({"grpc-accept-encoding", detail::gzip_supported() ? "gzip,identity" : "identity"});
  for (auto& h : outgoing_headers) req.headers.push_back(std::move(h));

  struct CallCtx {
    CallCtx(ValidatedGrpcDescriptor d,
            GrpcLimits lim,
            transport::GrpcWireMode wm,
            RpcKind rk,
            std::size_t out_idx,
            ServerStreamCallbacks cb)
        : desc(std::move(d)),
          limits(lim),
          wire_mode(wm),
          rpc_kind(rk),
          output_index(out_idx),
          user_cb(std::move(cb)),
          framer(wm, {lim.max_frame_bytes, lim.max_stream_bytes}) {}

    ValidatedGrpcDescriptor desc;
    GrpcLimits limits;
    transport::GrpcWireMode wire_mode;
    RpcKind rpc_kind;
    std::size_t output_index;
    ServerStreamCallbacks user_cb;
    transport::GrpcFramer framer;

    bool head_seen = false;
    int http_status = 0;
    std::string response_encoding = "identity";
    std::vector<transport::Header> initial_metadata;
    std::vector<transport::Header> trailing_metadata;
    std::optional<StatusCode> head_status;
    std::optional<StatusCode> trailer_status;
    std::string grpc_message;
    std::optional<RpcStatus> rpc_details;

    std::size_t msg_count = 0;
    std::size_t replayed_skip = 0;
    bool output_observed = false;
    std::optional<GrpcFailure> local_protocol_error;
    std::atomic<bool> delivered{false};
  };

  auto ctx = std::make_shared<CallCtx>(
      descriptor_,
      options_.limits,
      options_.wire_mode,
      kind,
      method->output_index,
      std::move(callbacks));

  auto handle_state = std::make_shared<GrpcCallHandle::State>();
  std::weak_ptr<GrpcCallHandle::State> weak_state(handle_state);

  transport::Callbacks tcb;
  tcb.on_head = [ctx, weak_state](const transport::ResponseHead& head) {
    auto abort_call = [&weak_state]() {
      if (auto hs = weak_state.lock()) hs->cancel();
    };
    ctx->head_seen = true;
    ctx->http_status = head.status;
    ctx->initial_metadata = head.headers;

    if (ctx->wire_mode == transport::GrpcWireMode::NativeGrpc &&
        head.version != transport::ResponseVersion::Http2 &&
        head.version != transport::ResponseVersion::Http3) {
      ctx->local_protocol_error = make_local_failure(
          sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
          "native gRPC requires HTTP/2 or HTTP/3 (HTTP/1.x refused)",
          sp::RetrySafety::PossiblyAccepted);
      ctx->local_protocol_error->initial_metadata = head.headers;
      abort_call();
      return;
    }

    if (head.status == 200) {
      const auto ct = find_header(head.headers, "content-type");
      if (!ct || !valid_grpc_content_type(*ct, ctx->wire_mode)) {
        ctx->local_protocol_error = make_local_failure(
            sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
            "missing or invalid gRPC content-type",
            sp::RetrySafety::PossiblyAccepted);
        ctx->local_protocol_error->initial_metadata = head.headers;
        abort_call();
        return;
      }
      if (const auto enc = find_header(head.headers, "grpc-encoding")) {
        const std::string lenc = ascii_lower(*enc);
        if (lenc != "identity" && lenc != "gzip") {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
              "unsupported grpc-encoding: " + lenc,
              sp::RetrySafety::PossiblyAccepted);
          ctx->local_protocol_error->initial_metadata = head.headers;
          abort_call();
          return;
        }
        ctx->response_encoding = lenc;
      }
    }

    std::string parse_err;
    if (!parse_trailer_status_block(head.headers, ctx->limits.max_trailer_bytes,
                                    ctx->head_status, ctx->grpc_message, ctx->rpc_details, parse_err)) {
      ctx->local_protocol_error = make_local_failure(
          sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal, parse_err,
          sp::RetrySafety::PossiblyAccepted);
      ctx->local_protocol_error->initial_metadata = head.headers;
      abort_call();
      return;
    }

    if (ctx->user_cb.on_head) ctx->user_cb.on_head(head.headers);
  };

  tcb.on_body = [ctx, weak_state](std::string_view chunk) -> bool {
    auto abort_call = [&weak_state]() {
      if (auto hs = weak_state.lock()) hs->cancel();
    };
    if (ctx->local_protocol_error) return true;
    if (ctx->http_status != 200) return true;
    if (ctx->head_status && !chunk.empty()) {
      ctx->local_protocol_error = make_local_failure(
          sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
          "received response body after Trailers-Only grpc-status",
          sp::RetrySafety::PossiblyAccepted);
      abort_call();
      return true;
    }
    if (ctx->replayed_skip > chunk.size()) {
      ctx->local_protocol_error = make_local_failure(
          sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
          "paused replay chunk shorter than previously consumed slice",
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
      abort_call();
      return true;
    }
    if (ctx->replayed_skip == chunk.size() && ctx->replayed_skip > 0) {
      ctx->replayed_skip = 0;
      return true;
    }

    const std::string_view unread = chunk.substr(ctx->replayed_skip);
    bool paused = false;
    std::size_t consumed = 0;
    const bool ok = ctx->framer.feed_partial(unread, [&](const transport::GrpcFrame& frame) -> bool {
      if (frame.kind == transport::GrpcFrameKind::Trailers) {
        std::string payload_bytes;
        std::string_view trailer_view = frame.payload;
        if (frame.compressed) {
          if (ctx->response_encoding == "identity") {
            ctx->local_protocol_error = make_local_failure(
                sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
                "compressed gRPC-Web trailer frame under identity encoding",
                ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
            return false;
          }
          const auto cs = detail::gzip_decompress_bounded(
              frame.payload, ctx->limits.max_trailer_bytes, payload_bytes);
          if (cs == detail::CompressionStatus::Unsupported) {
            ctx->local_protocol_error = make_local_failure(
                sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                "gzip trailer decompression unsupported",
                ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
            return false;
          }
          if (cs != detail::CompressionStatus::Ok) {
            ctx->local_protocol_error = make_local_failure(
                cs == detail::CompressionStatus::ResourceLimit ? sp::ErrorKind::ResourceLimit
                                                               : sp::ErrorKind::ProtocolCorrupt,
                StatusCode::Internal, "invalid compressed gRPC-Web trailers",
                ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
            return false;
          }
          trailer_view = payload_bytes;
        }
        std::vector<transport::Header> parsed_tr;
        if (!transport::parse_grpc_web_trailers(trailer_view, ctx->limits.max_trailer_bytes, parsed_tr)) {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
              "malformed or oversized gRPC-Web trailer frame",
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        ctx->trailing_metadata = parsed_tr;
        std::string err_msg;
        if (!parse_trailer_status_block(parsed_tr, ctx->limits.max_trailer_bytes,
                                        ctx->trailer_status, ctx->grpc_message, ctx->rpc_details, err_msg)) {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal, err_msg,
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        return true;
      }

      // Message frame
      std::string decompressed;
      std::string_view wire_msg = frame.payload;
      if (frame.compressed) {
        if (ctx->response_encoding == "identity") {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
              "compressed gRPC frame received under identity encoding",
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        const auto cs = detail::gzip_decompress_bounded(
            frame.payload, ctx->limits.max_decompressed_message_bytes, decompressed);
        if (cs == detail::CompressionStatus::Unsupported) {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
              "gzip compressed response unsupported in this build",
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        if (cs == detail::CompressionStatus::ResourceLimit) {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::ResourceLimit, StatusCode::ResourceExhausted,
              "decompressed response message exceeded max_decompressed_message_bytes",
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        if (cs != detail::CompressionStatus::Ok) {
          ctx->local_protocol_error = make_local_failure(
              sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
              "corrupt gzip compressed gRPC frame",
              ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
          return false;
        }
        wire_msg = decompressed;
      }

      auto decoded = decode_message(ctx->desc, ctx->output_index, wire_msg, ctx->limits.codec);
      if (auto* cerr = std::get_if<CodecError>(&decoded)) {
        const auto ek = cerr->code == CodecErrorCode::ResourceLimit ? sp::ErrorKind::ResourceLimit
                        : cerr->code == CodecErrorCode::Truncated   ? sp::ErrorKind::Truncated
                                                                    : sp::ErrorKind::ProtocolCorrupt;
        ctx->local_protocol_error = make_local_failure(
            ek, StatusCode::Internal, cerr->message,
            ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
        return false;
      }

      ++ctx->msg_count;
      if (ctx->rpc_kind == RpcKind::Unary && ctx->msg_count > 1) {
        ctx->local_protocol_error = make_local_failure(
            sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal,
            "unary RPC received multiple response messages",
            sp::RetrySafety::OutputObserved);
        return false;
      }

      ctx->output_observed = true;
      if (ctx->user_cb.on_message) {
        if (!ctx->user_cb.on_message(std::get<GrpcMessage>(decoded))) {
          paused = true;
          return false;
        }
      }
      return true;
    }, consumed);

    if (!ok && !paused && !ctx->local_protocol_error) {
      const auto ferr = ctx->framer.error();
      const auto ek = (ferr == transport::GrpcFrameError::FrameTooLarge ||
                       ferr == transport::GrpcFrameError::StreamTooLarge)
                          ? sp::ErrorKind::ResourceLimit
                          : sp::ErrorKind::ProtocolCorrupt;
      ctx->local_protocol_error = make_local_failure(
          ek, StatusCode::Internal, "gRPC framing error",
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
    }
    if (ctx->local_protocol_error) {
      ctx->replayed_skip = 0;
      abort_call();
      return true;
    }
    if (paused) {
      ctx->replayed_skip += consumed;
      return false;
    }
    ctx->replayed_skip = 0;
    return true;
  };

  tcb.on_trailers = [ctx, weak_state](const std::vector<transport::Header>& trailers) {
    if (ctx->local_protocol_error) return;
    std::size_t total = 0;
    for (const auto& h : trailers) {
      const std::size_t entry = h.name.size() + h.value.size() + 4u;
      if (entry > ctx->limits.max_trailer_bytes || total > ctx->limits.max_trailer_bytes - entry) {
        ctx->local_protocol_error = make_local_failure(
            sp::ErrorKind::ResourceLimit, StatusCode::ResourceExhausted,
            "response trailers exceeded max_trailer_bytes",
            ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
        if (auto hs = weak_state.lock()) hs->cancel();
        return;
      }
      total += entry;
    }
    ctx->trailing_metadata = trailers;
    std::string parse_err;
    if (!parse_trailer_status_block(trailers, ctx->limits.max_trailer_bytes,
                                    ctx->trailer_status, ctx->grpc_message, ctx->rpc_details, parse_err)) {
      ctx->local_protocol_error = make_local_failure(
          sp::ErrorKind::ProtocolCorrupt, StatusCode::Internal, parse_err,
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted);
      if (auto hs = weak_state.lock()) hs->cancel();
    }
  };

  tcb.on_done = [ctx, handle_state](const transport::Result& tr) {
    std::unique_ptr<std::stop_callback<std::function<void()>>> retired_stop_cb;
    std::shared_ptr<runtime::HostAttempt> retired_attempt;
    {
      std::lock_guard lock(handle_state->mu);
      handle_state->done = true;
      retired_stop_cb = std::move(handle_state->stop_cb);
      retired_attempt = std::move(handle_state->attempt);
    }
    retired_stop_cb.reset();
    retired_attempt.reset();
    if (ctx->delivered.exchange(true)) return;

    auto finish_fail = [&](GrpcFailure f) {
      if (f.initial_metadata.empty()) f.initial_metadata = ctx->initial_metadata;
      if (f.trailing_metadata.empty()) f.trailing_metadata = ctx->trailing_metadata;
      if (ctx->user_cb.on_done) ctx->user_cb.on_done(f);
    };

    if (ctx->local_protocol_error) {
      finish_fail(std::move(*ctx->local_protocol_error));
      return;
    }
    if (tr.status != transport::Status::Completed) {
      GrpcFailure f;
      f.error = map_transport_failure(tr, ctx->output_observed);
      f.grpc_status = tr.status == transport::Status::Cancelled ? StatusCode::Cancelled
                      : tr.status == transport::Status::DeadlineExceeded ? StatusCode::DeadlineExceeded
                                                                         : StatusCode::Unavailable;
      f.grpc_message = f.error.safe_message;
      finish_fail(std::move(f));
      return;
    }
    if (ctx->http_status != 200) {
      const StatusCode code = ctx->head_status.value_or(map_http_status_to_grpc(ctx->http_status));
      GrpcFailure f;
      f.grpc_status = code;
      f.grpc_message = ctx->grpc_message.empty() ? ("HTTP " + std::to_string(ctx->http_status)) : ctx->grpc_message;
      f.details = ctx->rpc_details;
      f.error = classify_grpc_error(code, f.grpc_message, f.details, tr.attempt.reached,
                                    ctx->output_observed, ctx->http_status);
      finish_fail(std::move(f));
      return;
    }
    if (!ctx->framer.finish()) {
      finish_fail(make_local_failure(
          sp::ErrorKind::Truncated, StatusCode::Internal,
          "incomplete gRPC frame at END_STREAM",
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted));
      return;
    }

    const std::optional<StatusCode> final_code = ctx->trailer_status ? ctx->trailer_status : ctx->head_status;
    if (!final_code) {
      finish_fail(make_local_failure(
          sp::ErrorKind::Truncated, StatusCode::Internal,
          "missing grpc-status terminal evidence",
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted));
      return;
    }
    if (*final_code != StatusCode::Ok) {
      GrpcFailure f;
      f.grpc_status = *final_code;
      f.grpc_message = ctx->grpc_message;
      f.details = ctx->rpc_details;
      f.error = classify_grpc_error(*final_code, ctx->grpc_message, ctx->rpc_details, tr.attempt.reached,
                                    ctx->output_observed, ctx->http_status);
      finish_fail(std::move(f));
      return;
    }
    if (ctx->rpc_kind == RpcKind::Unary && ctx->msg_count != 1) {
      finish_fail(make_local_failure(
          sp::ErrorKind::Truncated, StatusCode::Internal,
          "unary RPC returned OK with zero messages",
          ctx->output_observed ? sp::RetrySafety::OutputObserved : sp::RetrySafety::PossiblyAccepted));
      return;
    }

    if (ctx->user_cb.on_done) {
      ctx->user_cb.on_done(GrpcStreamCompletion{
          std::move(ctx->initial_metadata),
          std::move(ctx->trailing_metadata),
          ctx->msg_count,
      });
    }
  };

  std::shared_ptr<runtime::HostAttempt> attempt = transport_->start(std::move(req), std::move(tcb));
  std::unique_ptr<std::stop_callback<std::function<void()>>> stop_cb;
  if (attempt && call_options.stop_token.stop_possible()) {
    stop_cb = std::make_unique<std::stop_callback<std::function<void()>>>(
        call_options.stop_token, [handle_state]() { handle_state->cancel(); });
  }
  bool cancel_after_unlock = false;
  {
    std::lock_guard lock(handle_state->mu);
    if (handle_state->done || handle_state->cancelled) {
      cancel_after_unlock = (attempt != nullptr);
    } else {
      handle_state->attempt = attempt;
      handle_state->stop_cb = std::move(stop_cb);
    }
  }
  if (cancel_after_unlock) {
    stop_cb.reset();
    if (attempt) attempt->cancel();
  }
  return GrpcCallHandle(std::move(handle_state));
}

GrpcClientStream GrpcClient::open_client_stream(std::string_view,
                                                std::function<void(const GrpcUnaryOutcome&)> on_done,
                                                CallOptions) {
  if (on_done) {
    on_done(make_local_failure(sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                               "Client-Stream requires H2StreamTransport (SP_GRPC_NGHTTP2)"));
  }
  return {};
}

GrpcBidiStream GrpcClient::open_bidi_stream(std::string_view,
                                            BidiStreamCallbacks callbacks,
                                            CallOptions) {
  if (callbacks.on_done) {
    callbacks.on_done(make_local_failure(sp::ErrorKind::Unsupported, StatusCode::Unimplemented,
                                         "Bidi-Stream requires H2StreamTransport (SP_GRPC_NGHTTP2)"));
  }
  return {};
}

}  // namespace sp::grpc
