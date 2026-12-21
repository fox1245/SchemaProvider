#include "transport/realtime_session.h"
#include "descriptor/policy.h"
#include "runtime/policy.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

namespace sp::realtime {
namespace {
Error session_error(ErrorKind kind, std::string reason) {
  Error error{kind, std::string(runtime::detail::safe_message(kind))};
  error.reason = std::move(reason);
  return error;
}
// A wait for events needs a thread other than the one that delivers them: from an I/O thread, or a task of the host's
// executor, it would wait for itself, and when the host pumps its executor on the calling thread nothing else does.
std::optional<Error> blocking_refusal(const Options& options) {
  if (options.executor && options.executor->host_pumped()) return session_error(ErrorKind::Misuse, std::string(runtime::blocking_host_pumped_reason));
  if (transport::on_io_thread() || (options.executor && options.executor->in_thread()))
    return session_error(ErrorKind::Misuse, std::string(runtime::blocking_in_thread_reason));
  return std::nullopt;
}
// The kind and retry class the runtime error policy gives an HTTP status, as for a call.
Error classified(int status, const configuration::RuntimePolicy& policy) {
  transport::Result answer;
  answer.status = transport::Status::Completed;
  answer.http_status = status;
  answer.attempt.response_head_seen = true;
  const auto now = std::chrono::steady_clock::now();
  const auto info = runtime::detail::inspect_response(policy, {}, status, {}, {}, now, std::chrono::system_clock::now());
  return runtime::detail::classify_failure(answer, info, std::nullopt, false, 1, now);
}
// Why a session that did not close cleanly ended, by cause: a cancellation and a refused handshake are not network
// faults, and a host must not retry them as such.
Error ended_early(const transport::WsResult& result, const configuration::RuntimePolicy& policy) {
  if (result.transport.status == transport::Status::Cancelled) return session_error(ErrorKind::Cancelled, "runtime.realtime.cancelled");
  if (result.transport.status == transport::Status::DeadlineExceeded) return session_error(ErrorKind::DeadlineExceeded, "runtime.realtime.closed");
  // The server answered the handshake with something other than 101: an HTTP answer, classified by the runtime error
  // policy as for a call.
  if (result.http_status != 0 && result.http_status != 101) {
    auto error = classified(result.http_status, policy);
    error.reason = "runtime.realtime.refused";
    return error;
  }
  return session_error(ErrorKind::Transport, "runtime.realtime.closed");
}
// A provider ends a session that failed after the handshake with a close code of its own (Google 1007, invalid frame
// payload data, which it also sends for a wrong key; OpenAI 3000 for a wrong key). The endpoint's fact names those codes and the HTTP status each stands for; the entry with the close
// code decides, and the runtime error policy classifies the status. The close reason is the provider's free text and
// decides nothing.
std::optional<Error> ended_by_provider(const transport::WsResult& result, const std::vector<descriptor::CloseCodeFact>& closes,
                                       const configuration::RuntimePolicy& policy) {
  if (!result.closed_by_peer) return std::nullopt;
  for (const auto& close : closes) {
    if (close.code != result.close_code) continue;
    auto error = classified(close.status, policy);
    error.http_status = 0;
    error.vendor_code = std::to_string(result.close_code);
    error.reason = "runtime.realtime.provider_closed";
    return error;
  }
  return std::nullopt;
}
// What a queued event holds. Audio counts apart from the rest, and every event costs the space of the event itself, so
// a queue of events that carry nothing is bounded too.
struct Held { std::size_t media = 0, other = sizeof(Event); };
std::size_t completion_bytes(const Completion& completion) {
  std::size_t bytes = 0;
  for (const auto& message : completion.messages)
    for (const auto& part : message.parts) {
      if (const auto* text = std::get_if<sp::Text>(&part)) bytes += text->value.size();
      else if (const auto* media = std::get_if<Media>(&part)) bytes += (media->data ? media->data->size() : 0) + media->transcript.size();
      else if (const auto* call = std::get_if<ToolCall>(&part)) bytes += call->id.size() + call->name.size() + (call->input ? call->input->retained_bytes() : 0);
    }
  return bytes;
}
Held held_by(const Event& event) {
  Held held;
  if (const auto* ready = std::get_if<Ready>(&event))
    held.other += ready->session_id.size() + (ready->session ? ready->session->retained_bytes() : 0);
  else if (const auto* audio = std::get_if<AudioDelta>(&event)) held.media = audio->pcm.size();
  else if (const auto* video = std::get_if<VideoDelta>(&event)) {
    held.media = video->data.size();
    held.other += video->mime.size() + video->uri.size() + video->resolution.size() + video->event_id.size();
  }
  else if (const auto* text = std::get_if<TextDelta>(&event)) held.other += text->text.size();
  else if (const auto* transcript = std::get_if<Transcript>(&event))
    held.other += transcript->text.size() + transcript->transcript_id.size() + transcript->stream_id.size() + transcript->event_id.size();
  else if (const auto* call = std::get_if<ToolCallEvent>(&event)) held.other += call->id.size() + call->name.size() + (call->arguments ? call->arguments->retained_bytes() : 0);
  else if (const auto* cancelled = std::get_if<ToolCallsCancelled>(&event)) { for (const auto& id : cancelled->ids) held.other += id.size(); }
  else if (const auto* turn = std::get_if<TurnCommitted>(&event)) held.other += completion_bytes(turn->turn);
  else if (const auto* resumption = std::get_if<ResumptionUpdate>(&event)) held.other += resumption->handle.size();
  else if (const auto* drain = std::get_if<DrainNotice>(&event)) held.other += drain->interaction_id.size() + drain->continuation_token.size();
  else if (const auto* media_state = std::get_if<MediaState>(&event)) held.other += media_state->reason.size();
  else if (const auto* status = std::get_if<StatusUpdate>(&event)) {
    held.other += status->interaction_id.size() + status->status.size() + status->continuation_token.size() +
                  status->event_id.size() + (status->raw ? status->raw->retained_bytes() : 0);
  } else if (const auto* failure = std::get_if<ProviderError>(&event)) {
    held.other += failure->error.safe_message.size() + failure->error.vendor_code.size() +
                  failure->event_id.size() + failure->client_event_id.size() + failure->param.size() + failure->error_type.size();
  } else if (const auto* del = std::get_if<DelegationCreated>(&event)) {
    held.other += del->id.size() + del->target.size() + del->response_id.size() + del->event_id.size() + del->client_event_id.size();
  } else if (const auto* resp = std::get_if<DelegatedResponseEvent>(&event)) {
    held.other += resp->delegation_id.size() + resp->event_id.size() + resp->client_event_id.size() + resp->event_type.size() +
                  (resp->event ? resp->event->retained_bytes() : 0);
  } else if (const auto* dec = std::get_if<DelegatedDecisionEvent>(&event)) {
    held.other += dec->delegation_id.size() + dec->trigger_id.size() + dec->source_event_id.size() +
                  dec->source_event_type.size() + dec->event_id.size() + (dec->event ? dec->event->retained_bytes() : 0);
  } else if (const auto* notice = std::get_if<LiveNotice>(&event)) {
    held.other += notice->type.size() + notice->event_id.size() + notice->client_event_id.size() + notice->code.size() +
                  notice->message.size() + notice->item_id.size() + (notice->raw ? notice->raw->retained_bytes() : 0);
  } else if (const auto* tev = std::get_if<TransportEvent>(&event)) {
    held.other += tev->type.size() + tev->event_id.size() + tev->client_event_id.size() + tev->session_id.size() +
                  tev->dtmf_key.size() + tev->error_code.size() + tev->error_message.size() + tev->error_param.size() +
                  (tev->raw ? tev->raw->retained_bytes() : 0);
  } else if (const auto* raw = std::get_if<Unmodelled>(&event)) held.other += raw->raw ? raw->raw->retained_bytes() : 0;
  return held;
}
}  // namespace

struct SessionState {
  std::mutex mutex;
  std::condition_variable changed;
  std::unique_ptr<Codec> codec;
  transport::WsSession socket;
  Options options;
  struct Arrived { Event event; Held held; };
  std::deque<Arrived> events;
  Held inbound{0, 0};
  // The close codes of the endpoint's fact that report a failure.
  std::vector<descriptor::CloseCodeFact> closes;
  // Lane 2: the outbound audio ring, plus fenced turn markers queued behind it.
  struct Queued { Command command; std::size_t bytes = 0; };
  std::deque<Queued> ring;
  std::size_t ring_bytes = 0;
  std::chrono::steady_clock::time_point media_end{};
  std::chrono::steady_clock::time_point last_audio_sent{};
  // Lane 3: latest-wins video frames per `stream_id`, rate-limited to `options.video_min_interval`.
  struct VideoLane {
    std::vector<Frame> pending;
    bool has_pending = false;
    std::chrono::steady_clock::time_point last_sent{};
  };
  std::map<std::string, VideoLane> video_lanes;
  std::uint64_t dropped = 0;
  std::uint64_t video_dropped = 0;
  bool done = false, closing = false, reconnect_required = false, ready = false, lifecycle_ended = false,
       is_live_interactions = false, is_openai_live = false, is_sideband = false;
  std::optional<Error> error, last_error;
  transport::WsResult result;

  // Queues the events a codec decoded, and collects the usage of turns and status updates among them.
  void take_locked(std::vector<Event>& decoded, std::vector<Usage>& renewals) {
    for (auto& event : decoded) {
      const auto held = held_by(event);
      inbound.media += held.media;
      inbound.other += held.other;
      if (std::holds_alternative<Ready>(event)) {
        ready = true;
        last_audio_sent = std::chrono::steady_clock::now();
      } else if (const auto* turn = std::get_if<TurnCommitted>(&event)) renewals.push_back(turn->turn.usage);
      else if (const auto* status = std::get_if<StatusUpdate>(&event); status) {
        if (status->usage) renewals.push_back(*status->usage);
        if (status->terminal) lifecycle_ended = true;
      } else if (const auto* drain = std::get_if<DrainNotice>(&event); drain && drain->reconnect_required) reconnect_required = true;
      events.push_back({std::move(event), held});
    }
  }
  bool write(const std::vector<Frame>& frames) {
    for (const auto& frame : frames)
      if (!(frame.binary ? socket.send_binary(frame.data) : socket.send_text(frame.data))) return false;
    return true;
  }
  // Lane 2 audio pacing + Lane 3 latest-wins video flushing + optional idle zero-PCM keepalive.
  void pump_locked() {
    const auto now = std::chrono::steady_clock::now();
    const double bytes_per_second = codec->input_bytes_per_second();
    while (!ring.empty() && !done) {
      auto& front = ring.front();
      if (const auto* audio = std::get_if<Audio>(&front.command)) {
        if (media_end > now + options.lead) break;
        auto frames = codec->encode(*audio);
        if (auto* failure = std::get_if<Error>(&frames)) { last_error = *failure; }
        else {
          write(std::get<std::vector<Frame>>(frames));
          last_audio_sent = now;
        }
        media_end = std::max(media_end, now) + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(static_cast<double>(audio->pcm.size()) / bytes_per_second));
        ring_bytes -= front.bytes;
      } else {
        auto frames = codec->encode(front.command);
        if (auto* failure = std::get_if<Error>(&frames)) last_error = *failure;
        else write(std::get<std::vector<Frame>>(frames));
      }
      ring.pop_front();
    }
    if (!done && !closing && !lifecycle_ended) {
      for (auto& [stream_id, lane] : video_lanes) {
        if (!lane.has_pending) continue;
        if (lane.last_sent != std::chrono::steady_clock::time_point{} && now - lane.last_sent < options.video_min_interval) continue;
        write(lane.pending);
        lane.pending.clear();
        lane.has_pending = false;
        lane.last_sent = now;
      }
      if (ready && !is_sideband && options.idle_keepalive_interval > std::chrono::milliseconds::zero() && ring.empty() &&
          now - last_audio_sent >= options.idle_keepalive_interval) {
        const auto bps = static_cast<std::int64_t>(codec->input_bytes_per_second());
        const auto chunk_ms = std::max<std::int64_t>(1, options.idle_keepalive_chunk.count());
        std::size_t bytes = static_cast<std::size_t>(std::max<std::int64_t>(2, (bps * chunk_ms) / 1000));
        if (bytes & 1u) ++bytes;
        auto frames = codec->encode(Audio{std::string(bytes, '\0')});
        if (auto* out = std::get_if<std::vector<Frame>>(&frames)) write(*out);
        last_audio_sent = now;
      }
    }
  }
  std::chrono::steady_clock::duration next_wait_locked(std::chrono::steady_clock::time_point now,
                                                     std::chrono::steady_clock::time_point until) const {
    auto wait = until - now;
    if (!ring.empty()) {
      wait = std::min<std::chrono::steady_clock::duration>(
          wait, std::chrono::milliseconds(config_defaults::defaults_realtime_pump_interval_ms));
    }
    if (!done && !closing && !lifecycle_ended) {
      for (const auto& [stream_id, lane] : video_lanes) {
        if (!lane.has_pending) continue;
        const auto due = lane.last_sent + options.video_min_interval;
        wait = std::min(wait, due > now ? due - now : std::chrono::steady_clock::duration::zero());
      }
      if (ready && !is_sideband && options.idle_keepalive_interval > std::chrono::milliseconds::zero() && ring.empty()) {
        const auto due = last_audio_sent + options.idle_keepalive_interval;
        wait = std::min(wait, due > now ? due - now : std::chrono::steady_clock::duration::zero());
      }
    }
    return wait;
  }
};

Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&&) noexcept = default;
Session::~Session() {
  if (state_) state_->socket.cancel();
}

bool Session::send(Command command) {
  if (!state_) return false;
  bool notify = false;
  {
    std::lock_guard lock(state_->mutex);
    auto& s = *state_;
    if (s.done || s.closing) return false;
    if (control(command)) {
      if (s.lifecycle_ended && (std::holds_alternative<WorldSetup>(command) || std::holds_alternative<UserAction>(command)))
        return false;
      // Lane 1: control goes ahead of queued audio and video.
      auto frames = s.codec->encode(command);
      if (auto* failure = std::get_if<Error>(&frames)) { s.last_error = *failure; return false; }
      const bool ends_lifecycle =
          std::holds_alternative<Complete>(command) || std::holds_alternative<Disconnect>(command) ||
          (s.is_live_interactions && std::holds_alternative<Cancel>(command));
      const bool sent = s.write(std::get<std::vector<Frame>>(frames));
      if (sent && ends_lifecycle) s.lifecycle_ended = true;
      return sent;
    }
    if (s.lifecycle_ended) return false;
    if (const auto* video = std::get_if<VideoFrame>(&command)) {
      // Lane 3: validate eagerly, then coalesce latest-wins per stream_id at video_min_interval.
      auto frames = s.codec->encode(command);
      if (auto* failure = std::get_if<Error>(&frames)) { s.last_error = *failure; return false; }
      auto& lane = s.video_lanes[video->stream_id];
      if (lane.has_pending) ++s.video_dropped;
      lane.pending = std::move(std::get<std::vector<Frame>>(frames));
      lane.has_pending = true;
      s.pump_locked();
      notify = lane.has_pending;
    } else {
      if (const auto* audio = std::get_if<Audio>(&command)) {
        const auto bytes = audio->pcm.size();
        if (bytes > s.options.media_bytes) { s.last_error = session_error(ErrorKind::InvalidRequest, "runtime.realtime.audio_too_large"); return false; }
        if (s.ring_bytes + bytes > s.options.media_bytes) {
          if (s.options.media_policy == MediaPolicy::Refuse) return false;
          // Only the audio queued after the last turn marker, the current turn's, can go: the audio before a marker is
          // what the marker commits. When dropping all of it would still leave no room, the new audio is refused.
          const auto fence = std::find_if(s.ring.rbegin(), s.ring.rend(), [](const SessionState::Queued& q) { return turn_marker(q.command); }).base() - s.ring.begin();
          std::size_t fenced = 0;
          for (auto it = s.ring.begin(); it != s.ring.begin() + fence; ++it) fenced += it->bytes;
          if (fenced + bytes > s.options.media_bytes) return false;
          while (s.ring_bytes + bytes > s.options.media_bytes) {
            const auto oldest = std::find_if(s.ring.begin() + fence, s.ring.end(), [](const SessionState::Queued& q) { return std::holds_alternative<Audio>(q.command); });
            s.ring_bytes -= oldest->bytes;
            s.dropped += oldest->bytes;
            s.ring.erase(oldest);
          }
        }
        s.ring.push_back({std::move(command), bytes});
        s.ring_bytes += bytes;
      } else {
        s.ring.push_back({std::move(command), 0});
      }
      s.pump_locked();
      notify = !s.ring.empty();
    }
  }
  if (notify) state_->changed.notify_all();
  return true;
}

std::optional<Event> Session::next_event(std::chrono::milliseconds timeout) {
  if (!state_) return std::nullopt;
  auto& s = *state_;
  const auto until = std::chrono::steady_clock::now() + timeout;
  std::unique_lock lock(s.mutex);
  if (auto refusal = blocking_refusal(s.options)) {
    s.last_error = std::move(refusal);
    return std::nullopt;
  }
  for (;;) {
    s.pump_locked();
    if (!s.events.empty()) {
      auto arrived = std::move(s.events.front());
      s.events.pop_front();
      s.inbound.media -= std::min(s.inbound.media, arrived.held.media);
      s.inbound.other -= std::min(s.inbound.other, arrived.held.other);
      return std::move(arrived.event);
    }
    if (s.done) return std::nullopt;
    const auto now = std::chrono::steady_clock::now();
    if (now >= until) return std::nullopt;
    const auto wait = s.next_wait_locked(now, until);
    s.changed.wait_for(lock, wait);
  }
}

bool Session::ended() const {
  if (!state_) return true;
  std::lock_guard lock(state_->mutex);
  return state_->done && state_->events.empty();
}
std::optional<Error> Session::last_error() const {
  if (!state_) return std::nullopt;
  std::lock_guard lock(state_->mutex);
  return state_->last_error;
}
void Session::close() {
  if (!state_) return;
  {
    std::lock_guard lock(state_->mutex);
    state_->closing = true;
  }
  state_->socket.close();
}
void Session::cancel() noexcept {
  if (state_) state_->socket.cancel();
}
Outcome Session::join() {
  if (!state_) return {session_error(ErrorKind::Misuse, "runtime.realtime.invalid")};
  if (auto refusal = blocking_refusal(state_->options)) {
    {
      std::lock_guard lock(state_->mutex);
      state_->last_error = refusal;
    }
    return {std::move(refusal)};
  }
  state_->socket.join();
  std::unique_lock lock(state_->mutex);
  state_->changed.wait(lock, [&] { return state_->done; });
  Outcome outcome;
  outcome.error = state_->error;
  outcome.close_code = state_->result.close_code;
  outcome.close_reason = state_->result.close_reason;
  outcome.clean = state_->result.clean;
  outcome.media_dropped = state_->dropped;
  outcome.video_dropped = state_->video_dropped;
  outcome.reconnect_required = state_->reconnect_required;
  return outcome;
}

std::variant<Session, Error> open(transport::Transport& transport, const descriptor::ValidatedDescriptor& descriptor, std::string_view api_key,
                                  Setup setup, Options options) {
  auto connection = connect(descriptor, setup, api_key);
  if (auto* error = std::get_if<Error>(&connection)) return *error;
  auto state = std::make_shared<SessionState>();
  state->codec = make_codec(descriptor, setup.endpoint, setup.live_role, options.limits);
  state->options = std::move(options);
  if (!state->options.runtime_policy) state->options.runtime_policy = configuration::builtin_runtime_policy();
  const std::string_view endpoint =
      setup.endpoint == Endpoint::OpenAILive
          ? "live_sessions"
          : (setup.endpoint == Endpoint::OpenAITranslations
                 ? "realtime_translations"
                 : (descriptor.family() == "google.interactions" ? "live_interactions" : "realtime"));
  state->is_live_interactions = endpoint == "live_interactions";
  state->is_openai_live = endpoint == "live_sessions";
  state->is_sideband = state->is_openai_live && setup.live_role == LiveRole::Sideband;
  if (const auto* fact = descriptor.policy()->endpoint(endpoint, descriptor.base_url())) state->closes = fact->close_codes;
  auto opening = state->codec->open(setup);
  if (auto* error = std::get_if<Error>(&opening)) return *error;
  state->last_audio_sent = std::chrono::steady_clock::now();
  transport::WsRequest request;
  request.url = std::get<Connection>(connection).url;
  for (auto& [name, value] : std::get<Connection>(connection).headers) request.headers.push_back({std::move(name), std::move(value)});
  if (state->options.deadline) request.deadline = *state->options.deadline;
  else {
    const auto now = std::chrono::steady_clock::now();
    request.deadline = state->options.max_duration >= std::chrono::steady_clock::time_point::max() - now
                           ? std::chrono::steady_clock::time_point::max() : now + state->options.max_duration;
  }
  request.ca_file = state->options.ca_file;
  std::weak_ptr<SessionState> weak = state;
  transport::WsCallbacks callbacks;
  callbacks.on_message = [weak](transport::WsMessageKind kind, std::string_view data) {
    auto s = weak.lock();
    if (!s) return;
    std::vector<Usage> renewals;
    bool overflow = false, failed = false;
    {
      std::lock_guard lock(s->mutex);
      auto decoded = s->codec->decode(kind == transport::WsMessageKind::Binary, data);
      if (auto* error = std::get_if<Error>(&decoded)) {
        s->error = *error;
        failed = true;
      } else {
        s->take_locked(std::get<std::vector<Event>>(decoded), renewals);
        if (s->inbound.media > s->options.inbound_media_bytes || s->inbound.other > s->options.inbound_event_bytes) {
          s->error = session_error(ErrorKind::ResourceLimit, "runtime.realtime.inbound_overflow");
          overflow = true;
        }
      }
    }
    s->changed.notify_all();
    if (failed || overflow) { s->socket.close(failed ? transport::ws_close::ProtocolError : transport::ws_close::TooBig); return; }
    // The host's budget renews the lease after each turn or StatusUpdate usage, outside the session's lock.
    if (s->options.renew)
      for (const auto& usage : renewals)
        if (!s->options.renew(usage)) {
          {
            std::lock_guard lock(s->mutex);
            if (!s->error) s->error = session_error(ErrorKind::ResourceLimit, "runtime.realtime.lease_refused");
            s->closing = true;
          }
          s->socket.close(transport::ws_close::Normal, "budget");
          return;
        }
  };
  callbacks.on_done = [weak](const transport::WsResult& result) {
    auto s = weak.lock();
    if (!s) return;
    // A turn that waited for a message the session did not get settles now, and the host's budget sees its usage.
    std::vector<Usage> renewals;
    {
      std::lock_guard lock(s->mutex);
      if (!s->error)
        if (auto tail = s->codec->finish(); std::holds_alternative<std::vector<Event>>(tail)) s->take_locked(std::get<std::vector<Event>>(tail), renewals);
    }
    if (s->options.renew)
      for (const auto& usage : renewals)
        if (!s->options.renew(usage)) {
          std::lock_guard lock(s->mutex);
          if (!s->error) s->error = session_error(ErrorKind::ResourceLimit, "runtime.realtime.lease_refused");
          break;
        }
    {
      std::lock_guard lock(s->mutex);
      s->done = true;
      s->result = result;
      if (!s->error && !s->closing) {
        if (s->reconnect_required && result.clean && result.close_code == transport::ws_close::Normal) {
          // Normal Live Interactions reconnection handoff (`interaction.requires_reconnection` + close 1000).
        } else if (!result.clean) {
          s->error = ended_early(result, *s->options.runtime_policy);
        } else {
          s->error = ended_by_provider(result, s->closes, *s->options.runtime_policy);
        }
      }
    }
    s->changed.notify_all();
  };
  state->socket = transport::open_websocket(transport, std::move(request), std::move(callbacks));
  // Messages sent before the handshake completes are queued by the socket and written after it.
  {
    std::lock_guard lock(state->mutex);
    state->write(std::get<std::vector<Frame>>(opening));
  }
  return Session(std::move(state));
}
}  // namespace sp::realtime
