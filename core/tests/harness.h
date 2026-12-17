// Test only: a box on an injected clock, and in-memory apps that drive it the
// way a real app does (intro, Noise handshake, frames, requests).
#pragma once

#include <ArduinoJson.h>

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "noise_initiator.h"
#include "uplink_core.h"
#include "uplink_test_driver.h"

namespace uplink_test {

namespace core = maker_uplink::core;

// A Store in memory that counts its saves.
class MemStore : public core::Store {
 public:
  bool load(core::Persisted &out) override;
  bool save(const core::Persisted &p) override;

  core::Persisted data;
  int saves = 0;
};

// Bytes from a counter, so runs are repeatable.
class CountingRandom : public core::Random {
 public:
  void fill(uint8_t *out, size_t len) override;

 private:
  uint8_t next_ = 1;
};

class HeapSlots : public core::SlotMemory {
 public:
  explicit HeapSlots(size_t bytes) : a_(bytes), b_(bytes) {}
  uint8_t *slot(size_t index) override { return index == 0 ? a_.data() : b_.data(); }
  size_t slot_bytes() const override { return a_.size(); }

 private:
  std::vector<uint8_t> a_;
  std::vector<uint8_t> b_;
};

// A key the test box knows. n makes the key id and the key differ per key.
core::StoredKey test_key(uint8_t n);

core::Config test_config();

// The box under test. Keys and a hold go into the store before the core is
// built, as after a restart.
class TestBox {
 public:
  explicit TestBox(std::vector<core::StoredKey> keys = {test_key(1), test_key(2), test_key(3)},
                   std::optional<core::StoredHold> hold = std::nullopt, uint64_t start_ms = 1000,
                   size_t slot_bytes = 2097152);

  core::Core &core() { return *core_; }
  uint64_t now() const { return now_; }
  // Moves the clock on and ticks the core.
  void advance(uint64_t ms);
  // Moves the clock on without a tick: the next call into the core is the
  // first to see the new time.
  void skip(uint64_t ms) { now_ += ms; }
  // Ticks every `step` ms until done() is true or `max_ms` passed. True when
  // done() became true.
  template <typename F>
  bool advance_until(F done, uint64_t max_ms = 60000, uint64_t step = 1) {
    for (uint64_t t = 0; t < max_ms; t += step) {
      if (done()) return true;
      advance(step);
    }
    return done();
  }
  // Plugs the test plotter in, or pulls it out.
  void plug();
  void unplug();
  // A power loss: the core is built again from the store. Every TestApp of
  // the old core must be gone first (the new core gives out the same ids).
  void restart();
  core::BoxState state() { return core_->snapshot().state.state; }

  MemStore store;
  core::TestDriver driver{1000000};
  CountingRandom random;
  HeapSlots slots;

 private:
  uint64_t now_;
  std::unique_ptr<core::Core> core_;
};

// One app connection.
class TestApp {
 public:
  // Connects with this key id and PSK, sends the intro and, when the box
  // answers status 0, runs the handshake and reads hello.
  TestApp(TestBox &box, const std::array<uint8_t, 16> &key_id, const std::array<uint8_t, 32> &psk,
          std::vector<uint8_t> versions = {1});
  // A keyed app.
  TestApp(TestBox &box, const core::StoredKey &key);
  // A pairing app (key id zero, the pairing PSK).
  static std::unique_ptr<TestApp> pairing(TestBox &box);
  // Connects and sends nothing. It reads nothing either: the test takes the
  // box's output itself.
  static std::unique_ptr<TestApp> bare(TestBox &box);
  ~TestApp();
  TestApp(const TestApp &) = delete;
  TestApp &operator=(const TestApp &) = delete;

  core::ConnId id() const { return id_; }
  // The intro status the box answered, or -1 before an answer.
  int intro_status() const { return status_; }
  uint8_t intro_version() const { return version_; }
  const std::vector<uint8_t> &box_versions() const { return box_versions_; }
  // The handshake is done and hello was read.
  bool open() const { return phase_ == Phase::Open && !closed(); }
  JsonDocument hello() const;
  // The handshake hash of this connection (all zero before the handshake).
  std::array<uint8_t, 32> handshake_hash() const { return noise_.handshake_hash(); }

  // Sends a request and gives its answer. A "req" is added when the JSON
  // has none. The answer is null when none came (for example a close).
  JsonDocument request(const std::string &json);
  // Sends a chunk request and its data frames, then gives the answer.
  JsonDocument send_chunk(const std::string &json, const std::vector<std::vector<uint8_t>> &frames);

  // Lower levels.
  void send_json(const std::string &json);                        // kind 0x01, as it is
  void send_plain(uint8_t kind, std::span<const uint8_t> payload);  // kind byte, then payload
  void send_plaintext(std::span<const uint8_t> plaintext);         // encrypted as it is
  void send_frame(std::span<const uint8_t> frame);                  // u16 length, then frame (no Noise)
  void send_raw(std::span<const uint8_t> bytes);

  // Messages without a req, oldest first. Taking them clears them.
  std::vector<JsonDocument> pushes();
  // Answers that no request() took, oldest first. Taking them clears them.
  std::vector<JsonDocument> answers();
  // Every message type in the order the box sent them (after hello).
  const std::vector<std::string> &order() const { return order_; }
  // Something came from the box that is not a valid message.
  bool garbled() const { return garbled_; }

  bool closed() const;
  void disconnect();
  // Stop taking the box's output, like an app that never reads its socket.
  void stop_reading() { stop_reading_ = true; }
  // Take at most this many bytes of output per read (0: all of it).
  void set_read_step(size_t bytes) { read_step_ = bytes; }
  void advance(uint64_t ms) { box_.advance(ms); }

 private:
  enum class Phase { Intro, Handshake, Open, Refused };
  TestApp(TestBox &box, bool raw);
  void connect(const std::array<uint8_t, 16> &key_id, const std::array<uint8_t, 32> &psk,
               const std::vector<uint8_t> &versions);
  void pump();
  // The answer with this req, or a null document.
  JsonDocument take_answer(uint32_t req);

  TestBox &box_;
  core::ConnId id_ = 0;
  bool raw_ = false;
  bool stop_reading_ = false;
  size_t read_step_ = 0;
  bool disconnected_ = false;
  Phase phase_ = Phase::Intro;
  int status_ = -1;
  uint8_t version_ = 0;
  std::vector<uint8_t> box_versions_;
  std::vector<uint8_t> app_intro_;
  std::array<uint8_t, 32> psk_{};
  NoiseInitiator noise_;
  std::vector<uint8_t> inbox_;
  // Messages are kept as text: moving a JsonDocument trips a false warning of
  // GCC 13 (maybe-uninitialized) in Release builds.
  std::string hello_;
  std::deque<std::string> answers_;
  std::deque<std::string> pushes_;
  std::vector<std::string> order_;
  bool garbled_ = false;
  uint32_t next_req_ = 0;
};

// The hold request for a holder.
std::string hold_json(const std::string &holder_id, const std::string &job = "job-1", bool take_over = false);

}  // namespace uplink_test
