// The Uplink protocol core of the box. Sans-IO: it takes bytes per connection,
// button presses, machine events and the time, and gives back bytes per
// connection and bytes for the driver. Randomness, storage, slot memory and the
// driver are injected (uplink_ports.h).
//
// ONE THREAD: every call into Core comes from one thread. The hub runs it in
// one "uplink" task. The USB side reaches the core only through Driver (offer
// never blocks). The main loop reads copies made by snapshot().
//
// TIME: the time is always the now_ms argument. The core never sleeps and
// never reads a clock.
//
// In this task Core is only declared. Task 4 defines it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "uplink_ports.h"
#include "uplink_types.h"

namespace maker_uplink::core {

struct Config {
  std::string box_id;
  std::string name;
  std::string firmware;
  std::string board;
  size_t slot_bytes = 2097152;
  size_t chunk_max_bytes = 8388608;
};

struct Snapshot {
  StateView state;
  bool pairing_open = false;
  size_t key_count = 0;
  size_t connections = 0;
  bool update_requested = false;
};

class Core {
 public:
  Core(const Config &config, Driver &driver, Store &store, Random &random, SlotMemory &slots, uint64_t now_ms);

  // Connections.
  ConnId on_connect(uint64_t now_ms);
  void on_bytes(ConnId conn, std::span<const uint8_t> bytes, uint64_t now_ms);
  void on_disconnect(ConnId conn, uint64_t now_ms);
  size_t take_output(ConnId conn, uint8_t *out, size_t cap);
  bool wants_close(ConnId conn) const;

  // Events.
  void on_press(Press press, uint64_t now_ms);
  void on_machine_connected(const MachineInfo &machine, uint64_t now_ms);
  void on_machine_disconnected(uint64_t now_ms);
  // Timers, and it feeds the driver.
  void tick(uint64_t now_ms);

  Snapshot snapshot() const;
};

}  // namespace maker_uplink::core
