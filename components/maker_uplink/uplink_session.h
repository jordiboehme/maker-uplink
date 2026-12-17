// One connection: the intro, the Noise handshake and the transport frames.
// Only the bytes live here. What a message means is the core's job
// (SessionHost).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "uplink_messages.h"
#include "uplink_noise.h"
#include "uplink_types.h"
#include "uplink_wire.h"

namespace maker_uplink::core {

// The kind byte of a transport plaintext.
constexpr uint8_t kKindJson = 0x01;
constexpr uint8_t kKindData = 0x02;
// A data frame carries at most this many bytes (65519 minus the kind byte).
constexpr size_t kMaxDataBytes = kMaxNoisePlaintext - 1;

// At most this many bytes wait in a connection's output. A message that would
// go past it closes the connection: the app does not read, and the box must
// not run out of memory for it.
constexpr size_t kMaxQueuedOutputBytes = 256 * 1024;

// The box closes a connection after this long without a whole frame from the
// app (the intro counts as one).
constexpr uint64_t kIdleCloseMs = 30000;

// After the intro was accepted, the app has this long to send the whole first
// handshake message. Connections in the handshake count toward the 4, so
// anyone who saw a key id could otherwise hold every place for 30 s.
constexpr uint64_t kHandshakeStartMs = 5000;

// Decides when a state push goes to one connection. A change of bytes_sent
// alone goes out at most every 250 ms (4 times a second). Any other change goes
// out at once and carries the newest bytes_sent.
class StatePushGate {
 public:
  static constexpr uint64_t kBytesOnlyEveryMs = 250;

  // The state that went out without the gate (in hello).
  void sent(const StateView &view) { last_ = view; }
  // True when view must be pushed now. It then counts as sent.
  bool should_push(const StateView &view, uint64_t now_ms);

 private:
  std::optional<StateView> last_;
  std::optional<uint64_t> last_bytes_only_ms_;
};

class Session;

// What the session asks of the core.
class SessionHost {
 public:
  // The app intro is complete. Returns the intro status. With status 0 it
  // also fills psk; the session wipes it after use.
  virtual uint8_t admit(Session &session, const IntroResult &intro, std::array<uint8_t, 32> &psk,
                        uint64_t now_ms) = 0;
  // The handshake is done: the first message (hello) may go out.
  virtual void opened(Session &session, uint64_t now_ms) = 0;
  // One transport plaintext: the kind byte, then the payload. It may be empty.
  virtual void received(Session &session, std::span<const uint8_t> plaintext, uint64_t now_ms) = 0;

 protected:
  ~SessionHost() = default;
};

// HEAP ONLY: once the intro is accepted a session owns a FrameReader with a
// 64 KiB buffer, and its plaintext and ciphertext buffers grow to one frame
// each. Never put a Session on a task stack; the core keeps each one in a
// unique_ptr.
class Session {
 public:
  enum class Phase { Intro, Handshake, Open, Closed };

  Session(ConnId id, uint64_t now_ms) : id_(id), last_frame_ms_(now_ms) {}
  ~Session() { close(); }
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;

  ConnId id() const { return id_; }
  Phase phase() const { return phase_; }
  bool closed() const { return phase_ == Phase::Closed; }
  bool open() const { return phase_ == Phase::Open; }
  // The intro was accepted and the session is not closed.
  bool admitted() const { return phase_ == Phase::Handshake || phase_ == Phase::Open; }
  uint64_t last_frame_ms() const { return last_frame_ms_; }

  // Bytes from the app. Bytes after a close are ignored.
  void feed(std::span<const uint8_t> bytes, uint64_t now_ms, SessionHost &host);
  // One JSON message (kind 0x01), encrypted and framed. Only when open. A
  // failure closes the session.
  void send_json(std::string_view json);
  // A push without a req. While the box reads a chunk's data frames it sends
  // that app nothing, so the push waits until flush_held(), after the chunk's
  // answer. At most kMaxHeldPushes wait; more are dropped.
  void push(std::string_view json);
  void flush_held();
  // The last message of this connection: held pushes go out, then json, then
  // the close. The connection ends, so it does not wait for the end of a
  // chunk's data frames.
  void send_last(std::string_view json);
  // The handshake hash of this connection. All zero before the handshake,
  // after a failure and after the close.
  std::array<uint8_t, 32> handshake_hash() const;
  size_t take_output(uint8_t *out, size_t cap);
  // The close is decided. Output already queued can still be taken; nothing
  // else is read or sent. The Noise state is freed (and wiped) at once.
  void close();

  // The core's data about this connection.
  bool pairing = false;
  // The key id of a keyed connection (zero on a pairing connection).
  std::array<uint8_t, 16> key_id{};
  // The holder_id of the hold that worked on this connection, if any.
  std::optional<std::string> held_by;
  // A chunk whose data frames are still being read, and how many are left.
  std::optional<ParsedRequest> pending_chunk;
  uint64_t data_frames_left = 0;
  StatePushGate gate;

 private:
  static constexpr size_t kMaxIntroBytes = 5 + kMaxIntroVersions + 16;
  static constexpr size_t kMaxHeldPushes = 8;

  void accept_intro(const IntroResult &intro, uint64_t now_ms, SessionHost &host);
  void handshake(std::span<const uint8_t> message, uint64_t now_ms, SessionHost &host);
  // False (and the session is closed) when the bytes would pass
  // kMaxQueuedOutputBytes. A frame is queued whole or not at all.
  bool queue(std::span<const uint8_t> bytes);
  bool queue_frame(std::span<const uint8_t> frame);

  ConnId id_;
  Phase phase_ = Phase::Intro;
  uint64_t last_frame_ms_;
  std::array<uint8_t, kMaxIntroBytes> intro_{};
  size_t intro_len_ = 0;
  std::unique_ptr<NoiseResponder> noise_;
  std::unique_ptr<FrameReader> frames_;  // made when the intro is accepted
  std::vector<uint8_t> plain_;           // reused for each frame in
  std::vector<uint8_t> out_plain_;       // reused for each message out
  std::vector<uint8_t> cipher_;          // reused for each message out
  std::vector<uint8_t> out_;
  size_t out_pos_ = 0;
  std::vector<std::string> held_;  // pushes that wait for the end of a chunk
};

}  // namespace maker_uplink::core
