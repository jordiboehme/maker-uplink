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

class Driver {
 public:
  virtual ~Driver() = default;
  virtual const char *name() const = 0;
  // The allow-list. True when the command may go to the machine.
  virtual bool allows(std::span<const uint8_t> command) const = 0;
  virtual bool last_chunk_ok(std::span<const uint8_t> last_command) const = 0;
  // Asks the machine's status once, before the start.
  virtual bool ready_for_start(std::string &reason) = 0;
  virtual void begin_run() = 0;
  // Takes what fits and never blocks. Returns the number of bytes taken.
  virtual size_t offer(std::span<const uint8_t> bytes, uint64_t now_ms) = 0;
  // Run bytes the machine accepted so far.
  virtual uint64_t accepted(uint64_t now_ms) = 0;
  virtual bool write_failed() const = 0;
  // After the last byte: did the machine stop?
  virtual bool machine_idle(uint64_t now_ms) = 0;
  virtual void end_run() = 0;
};

}  // namespace maker_uplink::core
