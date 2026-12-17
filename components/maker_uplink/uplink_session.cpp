#include "uplink_session.h"

#include <sodium.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace maker_uplink::core {

namespace {
constexpr size_t kCompactAfterBytes = 16 * 1024;
}

bool StatePushGate::should_push(const StateView &view, uint64_t now_ms) {
  if (last_ && *last_ == view) return false;
  if (last_) {
    StateView without_bytes = view;
    without_bytes.bytes_sent = last_->bytes_sent;
    if (without_bytes == *last_) {
      if (last_bytes_only_ms_ && now_ms - *last_bytes_only_ms_ < kBytesOnlyEveryMs) return false;
      last_bytes_only_ms_ = now_ms;
    }
  }
  last_ = view;
  return true;
}

void Session::feed(std::span<const uint8_t> in, uint64_t now_ms, SessionHost &host) {
  size_t pos = 0;
  while (pos < in.size() && !closed()) {
    if (phase_ == Phase::Intro) {
      const size_t before = intro_len_;
      const size_t take = std::min(in.size() - pos, intro_.size() - intro_len_);
      std::memcpy(intro_.data() + intro_len_, in.data() + pos, take);
      intro_len_ += take;
      const IntroResult r = parse_app_intro(std::span<const uint8_t>(intro_.data(), intro_len_));
      if (r.status == IntroResult::Status::Invalid) {
        close();
        return;
      }
      if (r.status == IntroResult::Status::NeedMore) {
        pos += take;
        continue;
      }
      // Bytes after the intro belong to the first handshake frame.
      pos += r.consumed - before;
      intro_len_ = r.consumed;
      last_frame_ms_ = now_ms;
      accept_intro(r, now_ms, host);
      continue;
    }
    const FrameResult f = frames_->push(in.subspan(pos));
    pos += f.consumed;
    if (!f.complete) continue;
    last_frame_ms_ = now_ms;
    if (phase_ == Phase::Handshake) {
      handshake(f.frame, now_ms, host);
    } else if (!noise_->decrypt(f.frame, plain_)) {
      close();
    } else {
      host.received(*this, plain_, now_ms);
    }
  }
}

void Session::accept_intro(const IntroResult &intro, uint64_t now_ms, SessionHost &host) {
  std::array<uint8_t, 32> psk{};
  const uint8_t status = host.admit(*this, intro, psk, now_ms);
  const std::vector<uint8_t> box_intro = encode_box_intro(status, status == 0 ? kProtocolVersion : 0);
  queue(box_intro);
  if (status != 0) {
    sodium_memzero(psk.data(), psk.size());
    close();
    return;
  }
  noise_ = std::make_unique<NoiseResponder>();
  const bool ok = noise_->start(psk, prologue(std::span<const uint8_t>(intro_.data(), intro_len_), box_intro));
  sodium_memzero(psk.data(), psk.size());
  if (!ok) {
    close();
    return;
  }
  frames_ = std::make_unique<FrameReader>();
  phase_ = Phase::Handshake;
}

void Session::handshake(std::span<const uint8_t> message, uint64_t now_ms, SessionHost &host) {
  // A wrong PSK fails here. The box closes without an answer.
  if (!noise_->read_message(message) || !noise_->write_message(cipher_)) {
    close();
    return;
  }
  if (!queue_frame(cipher_)) return;
  if (!noise_->split()) {
    close();
    return;
  }
  phase_ = Phase::Open;
  host.opened(*this, now_ms);
}

void Session::send_json(std::string_view json) {
  if (!open()) return;
  // Its own buffer: the core may still read the last received plaintext.
  out_plain_.assign(1, kKindJson);
  out_plain_.insert(out_plain_.end(), json.begin(), json.end());
  if (!noise_->encrypt(out_plain_, cipher_)) {
    close();
    return;
  }
  queue_frame(cipher_);
}

void Session::push(std::string_view json) {
  if (!open()) return;
  if (data_frames_left == 0) {
    send_json(json);
  } else if (held_.size() < kMaxHeldPushes) {
    held_.emplace_back(json);
  }
}

void Session::flush_held() {
  if (data_frames_left > 0) return;
  std::vector<std::string> held = std::move(held_);
  held_.clear();
  for (const std::string &json : held) send_json(json);
}

void Session::send_last(std::string_view json) {
  if (open()) {
    data_frames_left = 0;
    pending_chunk.reset();
    flush_held();
    send_json(json);
  }
  close();
}

std::array<uint8_t, 32> Session::handshake_hash() const {
  return noise_ ? noise_->handshake_hash() : std::array<uint8_t, 32>{};
}

bool Session::queue(std::span<const uint8_t> bytes) {
  if (bytes.size() > kMaxQueuedOutputBytes - (out_.size() - out_pos_)) {
    close();
    return false;
  }
  out_.insert(out_.end(), bytes.begin(), bytes.end());
  return true;
}

bool Session::queue_frame(std::span<const uint8_t> frame) {
  if (frame.size() + 2 > kMaxQueuedOutputBytes - (out_.size() - out_pos_)) {
    close();
    return false;
  }
  // Noise keeps every message at most 65535 bytes, so the length fits.
  const uint8_t head[2] = {static_cast<uint8_t>(frame.size() >> 8), static_cast<uint8_t>(frame.size() & 0xff)};
  out_.insert(out_.end(), head, head + 2);
  out_.insert(out_.end(), frame.begin(), frame.end());
  return true;
}

size_t Session::take_output(uint8_t *out, size_t cap) {
  const size_t n = std::min(cap, out_.size() - out_pos_);
  if (n > 0) std::memcpy(out, out_.data() + out_pos_, n);
  out_pos_ += n;
  if (out_pos_ == out_.size()) {
    out_.clear();
    out_pos_ = 0;
  } else if (out_pos_ >= kCompactAfterBytes || out_pos_ * 2 >= out_.size()) {
    // Drop the part that was taken, so the buffer does not grow with it.
    out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(out_pos_));
    out_pos_ = 0;
  }
  return n;
}

void Session::close() {
  phase_ = Phase::Closed;
  noise_.reset();
  frames_.reset();
  pending_chunk.reset();
  data_frames_left = 0;
  held_.clear();
  // The buffers stay allocated: the caller may still hold a view of plain_.
  // They go with the session.
  sodium_memzero(plain_.data(), plain_.size());
  plain_.clear();
  out_plain_.clear();
  cipher_.clear();
}

}  // namespace maker_uplink::core
