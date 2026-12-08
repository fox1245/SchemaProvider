#include "transport/grpc_frame.h"

#include <algorithm>
#include <limits>

namespace sp::transport {
namespace {

bool is_valid_flag(GrpcWireMode mode, unsigned char flag, GrpcFrameKind& kind, bool& compressed) noexcept {
  if (flag == 0x00) {
    kind = GrpcFrameKind::Message;
    compressed = false;
    return true;
  }
  if (flag == 0x01) {
    kind = GrpcFrameKind::Message;
    compressed = true;
    return true;
  }
  if (mode == GrpcWireMode::GrpcWeb && (flag == 0x80 || flag == 0x81)) {
    kind = GrpcFrameKind::Trailers;
    compressed = (flag == 0x81);
    return true;
  }
  return false;
}

bool is_token_char(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '!' || c == '#' ||
         c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' || c == '.' ||
         c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
}

char ascii_lower(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string_view trim_ows(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

}  // namespace

GrpcFramer::GrpcFramer(GrpcWireMode mode, GrpcFrameLimits limits) : mode_(mode), limits_(limits) {}

bool GrpcFramer::fail(GrpcFrameError error) {
  error_ = error;
  stopped_ = true;
  return false;
}

bool GrpcFramer::feed(std::string_view bytes, const Sink& sink) {
  std::size_t unused_consumed = 0;
  return feed_impl(bytes, sink, true, unused_consumed);
}

bool GrpcFramer::feed_partial(std::string_view bytes, const Sink& sink, std::size_t& consumed) {
  return feed_impl(bytes, sink, false, consumed);
}

bool GrpcFramer::feed_impl(std::string_view bytes, const Sink& sink, bool stop_on_pause, std::size_t& consumed) {
  consumed = 0;
  if (feeding_) return fail(GrpcFrameError::Misuse);
  if (stopped_) return false;
  if (!sink) return fail(GrpcFrameError::Misuse);

  const std::size_t initial_size = bytes.size();
  feeding_ = true;
  struct Guard {
    bool& flag;
    ~Guard() { flag = false; }
  } guard{feeding_};

  while (!bytes.empty()) {
    if (remaining_ == 0) {
      // Accumulate 5-byte LPM header one byte at a time so arbitrary chunk splits behave identically.
      while (header_len_ < header_.size() && !bytes.empty()) {
        if (total_bytes_ >= limits_.max_stream_bytes) return fail(GrpcFrameError::StreamTooLarge);
        const unsigned char b = static_cast<unsigned char>(bytes.front());
        bytes.remove_prefix(1);
        ++total_bytes_;
        if (header_len_ == 0) {
          if (trailers_seen_) return fail(GrpcFrameError::InvalidFlag);
          if (!is_valid_flag(mode_, b, current_kind_, current_compressed_)) {
            return fail(GrpcFrameError::InvalidFlag);
          }
        }
        header_[header_len_++] = b;
      }
      if (header_len_ < header_.size()) break;

      const std::uint32_t declared =
          (static_cast<std::uint32_t>(header_[1]) << 24) |
          (static_cast<std::uint32_t>(header_[2]) << 16) |
          (static_cast<std::uint32_t>(header_[3]) << 8) |
          static_cast<std::uint32_t>(header_[4]);
      const std::size_t frame_len = static_cast<std::size_t>(declared);
      if (frame_len > limits_.max_frame_bytes) return fail(GrpcFrameError::FrameTooLarge);
      if (frame_len > limits_.max_stream_bytes - total_bytes_) return fail(GrpcFrameError::StreamTooLarge);

      header_len_ = 0;
      if (current_kind_ == GrpcFrameKind::Trailers) trailers_seen_ = true;
      if (frame_len == 0) {
        GrpcFrame frame{current_kind_, current_compressed_, std::string_view{}};
        bool keep_going = false;
        try {
          keep_going = sink(frame);
        } catch (...) {
          stopped_ = true;
          throw;
        }
        if (!keep_going) {
          consumed = initial_size - bytes.size();
          if (stop_on_pause) stopped_ = true;
          return false;
        }
        continue;
      }
      remaining_ = frame_len;
      payload_.clear();
      payload_.reserve(std::min<std::size_t>(frame_len, 65536u));
    }

    const std::size_t take = std::min(bytes.size(), remaining_);
    if (take > limits_.max_stream_bytes - total_bytes_) return fail(GrpcFrameError::StreamTooLarge);
    payload_.append(bytes.data(), take);
    bytes.remove_prefix(take);
    total_bytes_ += take;
    remaining_ -= take;

    if (remaining_ == 0) {
      GrpcFrame frame{current_kind_, current_compressed_, std::string_view(payload_)};
      bool keep_going = false;
      try {
        keep_going = sink(frame);
      } catch (...) {
        stopped_ = true;
        payload_.clear();
        throw;
      }
      payload_.clear();
      if (payload_.capacity() > 65536u) std::string().swap(payload_);
      if (!keep_going) {
        consumed = initial_size - bytes.size();
        if (stop_on_pause) stopped_ = true;
        return false;
      }
    }
  }
  consumed = initial_size - bytes.size();
  return true;
}

bool GrpcFramer::finish() {
  if (feeding_) return fail(GrpcFrameError::Misuse);
  if (stopped_) return error_ == GrpcFrameError::None;
  stopped_ = true;
  if (has_pending_bytes()) {
    error_ = GrpcFrameError::Truncated;
    return false;
  }
  return true;
}

bool encode_grpc_frame(std::string_view payload, bool compressed, std::size_t max_frame_bytes, std::string& out) {
  if (payload.size() > max_frame_bytes || payload.size() > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  const std::uint32_t len = static_cast<std::uint32_t>(payload.size());
  const std::size_t prev = out.size();
  if (prev > std::numeric_limits<std::size_t>::max() - 5u - payload.size()) return false;
  out.reserve(prev + 5u + payload.size());
  out.push_back(static_cast<char>(compressed ? 0x01 : 0x00));
  out.push_back(static_cast<char>((len >> 24) & 0xffu));
  out.push_back(static_cast<char>((len >> 16) & 0xffu));
  out.push_back(static_cast<char>((len >> 8) & 0xffu));
  out.push_back(static_cast<char>(len & 0xffu));
  out.append(payload.data(), payload.size());
  return true;
}

bool parse_grpc_web_trailers(std::string_view payload, std::size_t max_trailer_bytes, std::vector<Header>& out) {
  if (payload.size() > max_trailer_bytes) return false;
  std::vector<Header> parsed;
  while (!payload.empty()) {
    const auto crlf = payload.find("\r\n");
    const std::string_view line = crlf == std::string_view::npos ? payload : payload.substr(0, crlf);
    if (crlf == std::string_view::npos) payload = {};
    else payload.remove_prefix(crlf + 2);

    if (line.empty()) continue;
    for (const char ch : line) {
      const unsigned char uc = static_cast<unsigned char>(ch);
      if (uc == '\r' || uc == '\n' || uc == '\0' || (uc < 0x20 && uc != '\t') || uc == 0x7f) return false;
    }
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    const std::string_view raw_name = line.substr(0, colon);
    if (raw_name.empty()) return false;
    std::string lower_name;
    lower_name.reserve(raw_name.size());
    for (const char ch : raw_name) {
      if (!is_token_char(static_cast<unsigned char>(ch))) return false;
      lower_name.push_back(ascii_lower(ch));
    }
    const std::string_view value = trim_ows(line.substr(colon + 1));
    parsed.push_back(Header{std::move(lower_name), std::string(value)});
  }
  out.insert(out.end(), std::make_move_iterator(parsed.begin()), std::make_move_iterator(parsed.end()));
  return true;
}

}  // namespace sp::transport
