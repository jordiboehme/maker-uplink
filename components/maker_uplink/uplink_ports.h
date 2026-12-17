// The seams the core uses to reach the world. The hub (or a test) injects them.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "uplink_types.h"

namespace maker_uplink::core {

class Random {
 public:
  virtual ~Random() = default;
  virtual void fill(uint8_t *out, size_t len) = 0;
};

// Two slots for chunks. The memory is taken once, when the core is built.
class SlotMemory {
 public:
  virtual ~SlotMemory() = default;
  virtual uint8_t *slot(size_t index) = 0;
  virtual size_t slot_bytes() const = 0;
};

struct StoredKey {
  std::array<uint8_t, 16> key_id{};
  std::array<uint8_t, 32> key{};
  std::string app_name;
};

struct StoredRun {
  std::string run_id;
  std::string run_name;
  uint64_t size = 0;    // bytes_total
  uint32_t chunks = 0;  // chunks_total
  BoxState state = BoxState::Idle;
  std::string reason;
  bool started = false;
  bool replug_seen = false;
};

struct StoredHold {
  std::string holder_id;
  std::string job_id;
  std::string job_name;
  std::string holder_name;
};

struct Persisted {
  static constexpr size_t kMaxKeys = 8;
  std::vector<StoredKey> keys;  // at most kMaxKeys
  std::optional<StoredRun> run;
  std::optional<StoredHold> hold;
};

// The core calls save() only when the stored state changes.
class Store {
 public:
  virtual ~Store() = default;
  virtual bool load(Persisted &out) = 0;
  virtual bool save(const Persisted &p) = 0;
};

// The plotter behind USB. The hub implements it for each machine family;
// uplink_test_driver.h is the model. The core calls every method from its one
// thread. The USB side runs on its own task and meets the driver only through
// the driver's own buffer, so no method may block.
//
// A run, as the core sees it: begin_run(), then offer() of whole commands in
// order (a command may be taken in parts), accepted() to see how far the
// machine got, and end_run() when the run is over. The core never offers a
// byte twice and never offers after end_run().
class Driver {
 public:
  virtual ~Driver() = default;
  // The driver name in hello ("test", "silhouette-gpgl"). A static string.
  virtual const char *name() const = 0;
  // The allow-list. True when this one whole command may go to the machine.
  // Called by the chunk check for every command of every chunk, before any
  // byte of the chunk is offered.
  virtual bool allows(std::span<const uint8_t> command) const = 0;
  // The rule for the last command of a run (for silhouette-gpgl: H and ETX).
  // Called by the chunk check on the last chunk only.
  virtual bool last_chunk_ok(std::span<const uint8_t> last_command) const = 0;
  // Asks the machine's status once, before the start. False (with a reason
  // for the log) keeps the run loaded; `start` gets `state`.
  virtual bool ready_for_start(std::string &reason) = 0;
  // A run starts: the counts of offer() and accepted() begin at 0 again.
  virtual void begin_run() = 0;
  // Takes what fits in the driver's buffer and never blocks. Returns how many
  // bytes of `bytes` it took (0 when the buffer is full, or after a write
  // failure). Bytes it took are the driver's: the core does not offer them
  // again.
  virtual size_t offer(std::span<const uint8_t> bytes, uint64_t now_ms) = 0;
  // Run bytes the machine accepted so far: bytes written to USB that the
  // machine took. Never more than the bytes offer() took, and it never goes
  // down within a run. The core frees a slot when this passes the end of its
  // last command, and ends a run that failed its chunk check only when this
  // equals what offer() took. It is bytes_sent in `state`.
  virtual uint64_t accepted(uint64_t now_ms) = 0;
  // True after a write to the machine failed. It stays true (latched) until
  // end_run(). The core then fails the run with write_error.
  virtual bool write_failed() const = 0;
  // Asked in `sent`, after the machine accepted the last byte: true when the
  // machine stopped moving (it is ready again). The run is then done.
  virtual bool machine_idle(uint64_t now_ms) = 0;
  // The run is over (done, failed or stopped). Bytes the driver took but did
  // not write yet are dropped, not written: after a stop or a failure nothing
  // more reaches the machine. It also clears write_failed().
  virtual void end_run() = 0;
};

}  // namespace maker_uplink::core
