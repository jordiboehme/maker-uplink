// The intro and the frame codec. Numbers on the wire are big-endian.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace maker_uplink::core {

constexpr uint8_t kProtocolVersion = 1;
constexpr size_t kMaxFrameBytes = 65535;
constexpr size_t kMaxIntroVersions = 8;

struct IntroResult {
  enum class Status { Ok, NeedMore, Invalid };
  Status status = Status::NeedMore;
  // Only when status is Ok.
  std::array<uint8_t, kMaxIntroVersions> versions{};
  size_t version_count = 0;
  std::array<uint8_t, 16> key_id{};
  size_t consumed = 0;  // bytes of the intro, so the caller can go on after it
};

// Reads the app intro from the bytes received so far (from the first byte).
// Invalid as soon as the bytes seen so far cannot be a valid intro.
IntroResult parse_app_intro(std::span<const uint8_t> bytes);

// The box intro. The box speaks version 1 only.
std::vector<uint8_t> encode_box_intro(uint8_t status, uint8_t version);

struct FrameResult {
  size_t consumed = 0;       // bytes taken from the input
  bool complete = false;     // a whole frame is ready
  std::span<const uint8_t> frame;  // valid until the next push
};

// Cuts the stream of one connection into whole frames (u16 length, then the
// bytes). The buffer is fixed: a frame is at most 65535 bytes. A frame of
// length 0 is an empty frame. push() stops after one complete frame, so the
// caller calls it again with the rest. The 64 KiB buffer is inline: keep a
// FrameReader on the heap, never on a task stack.
class FrameReader {
 public:
  FrameResult push(std::span<const uint8_t> in);
  // Forget a half-read frame (a new connection state).
  void reset();

 private:
  std::array<uint8_t, kMaxFrameBytes> buf_{};
  uint8_t hdr_[2] = {0, 0};
  size_t hdr_have_ = 0;
  size_t len_ = 0;
  size_t have_ = 0;
  bool done_ = false;  // the last push returned a frame
};

// Writes u16 length and payload into out. Returns the bytes written, or 0 when
// the payload is above 65535 bytes or cap is too small.
size_t encode_frame(std::span<const uint8_t> payload, uint8_t *out, size_t cap);

}  // namespace maker_uplink::core
