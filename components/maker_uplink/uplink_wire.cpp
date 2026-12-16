#include "uplink_wire.h"

#include <algorithm>
#include <cstring>

namespace maker_uplink::core {

namespace {
constexpr uint8_t kMagic[4] = {'M', 'K', 'U', 'P'};
}

IntroResult parse_app_intro(std::span<const uint8_t> bytes) {
  IntroResult r;
  if (bytes.empty()) return r;
  const size_t magic_seen = std::min<size_t>(bytes.size(), 4);
  if (std::memcmp(bytes.data(), kMagic, magic_seen) != 0) {
    r.status = IntroResult::Status::Invalid;
    return r;
  }
  if (bytes.size() < 5) return r;
  const size_t n = bytes[4];
  if (n == 0 || n > kMaxIntroVersions) {
    r.status = IntroResult::Status::Invalid;
    return r;
  }
  // Versions must be strictly ascending. Check what is there already.
  const size_t versions_seen = std::min(n, bytes.size() - 5);
  for (size_t i = 1; i < versions_seen; i++) {
    if (bytes[5 + i] <= bytes[5 + i - 1]) {
      r.status = IntroResult::Status::Invalid;
      return r;
    }
  }
  const size_t total = 5 + n + 16;
  if (bytes.size() < total) return r;
  for (size_t i = 0; i < n; i++) r.versions[i] = bytes[5 + i];
  r.version_count = n;
  std::copy_n(bytes.begin() + 5 + n, 16, r.key_id.begin());
  r.consumed = total;
  r.status = IntroResult::Status::Ok;
  return r;
}

std::vector<uint8_t> encode_box_intro(uint8_t status, uint8_t version) {
  return {kMagic[0], kMagic[1], kMagic[2], kMagic[3], status, version, 1, kProtocolVersion};
}

void FrameReader::reset() {
  hdr_have_ = 0;
  len_ = 0;
  have_ = 0;
  done_ = false;
}

FrameResult FrameReader::push(std::span<const uint8_t> in) {
  if (done_) reset();
  FrameResult r;
  size_t pos = 0;
  while (hdr_have_ < 2 && pos < in.size()) hdr_[hdr_have_++] = in[pos++];
  if (hdr_have_ < 2) {
    r.consumed = pos;
    return r;
  }
  len_ = (static_cast<size_t>(hdr_[0]) << 8) | hdr_[1];
  const size_t take = std::min(len_ - have_, in.size() - pos);
  if (take > 0) std::memcpy(buf_.data() + have_, in.data() + pos, take);
  have_ += take;
  pos += take;
  r.consumed = pos;
  if (have_ == len_) {
    r.complete = true;
    r.frame = std::span<const uint8_t>(buf_.data(), len_);
    done_ = true;
  }
  return r;
}

size_t encode_frame(std::span<const uint8_t> payload, uint8_t *out, size_t cap) {
  if (payload.size() > kMaxFrameBytes || cap < payload.size() + 2) return 0;
  out[0] = static_cast<uint8_t>(payload.size() >> 8);
  out[1] = static_cast<uint8_t>(payload.size() & 0xff);
  if (!payload.empty()) std::memcpy(out + 2, payload.data(), payload.size());
  return payload.size() + 2;
}

}  // namespace maker_uplink::core
