// The `test` driver: a machine of a set speed that remembers what it took.
// It has no allow-list and no rule for the last command.
#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "uplink_ports.h"

namespace maker_uplink::core {

class TestDriver : public Driver {
 public:
  // The machine holds this many bytes that it has not used yet.
  static constexpr size_t kBufferBytes = 4096;

  explicit TestDriver(uint64_t bytes_per_second);
  ~TestDriver() override;

  const char *name() const override { return "test"; }
  bool allows(std::span<const uint8_t>) const override { return true; }
  bool last_chunk_ok(std::span<const uint8_t>) const override { return true; }
  bool ready_for_start(std::string &) override { return true; }
  // Starts a run: the counters and the hash begin again.
  void begin_run() override;
  // Takes what fits in the machine's buffer. The buffer empties at the speed.
  size_t offer(std::span<const uint8_t> bytes, uint64_t now_ms) override;
  uint64_t accepted(uint64_t now_ms) override;
  bool write_failed() const override { return failed_; }
  // True 500 ms after the last byte went, or when nothing is on its way.
  bool machine_idle(uint64_t now_ms) override;
  // Ends the run and clears a failed write. The model keeps total() and
  // sha256() of what it took; a real driver drops bytes not yet written.
  void end_run() override;

  // The next write (and every one after it) fails, until end_run().
  void fail_next_write() { failed_ = true; }
  // A new speed, from now on.
  void set_rate(uint64_t bytes_per_second) { rate_ = bytes_per_second == 0 ? 1 : bytes_per_second; }
  // Calls of offer() since the start, also those that took nothing.
  uint64_t offers() const { return offers_; }
  // Bytes this run took, and their SHA-256.
  uint64_t total() const { return total_; }
  std::array<uint8_t, 32> sha256() const;

 private:
  // Brings the machine's buffer up to now_ms.
  void advance(uint64_t now_ms);

  uint64_t rate_;
  uint64_t total_ = 0;
  uint64_t drained_ = 0;
  uint64_t last_ms_ = 0;
  uint64_t credit_ = 0;       // byte-milliseconds not yet turned into a byte
  uint64_t last_byte_ms_ = 0;
  bool failed_ = false;
  uint64_t offers_ = 0;
  struct Sha;  // the SHA-256 state, kept out of this header
  std::unique_ptr<Sha> sha_;
};

}  // namespace maker_uplink::core
