// Shared types of the Uplink core. Plain C++, no ESPHome.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace maker_uplink::core {

using ConnId = uint32_t;

enum class BoxState {
  NoMachine,
  Idle,
  Loaded,
  Running,
  Stalled,
  Paused,
  Sent,
  Done,
  Failed,
  Stopped,
};

// The names the state has on the wire.
const char *state_name(BoxState state);

// Long is a 5 s press and Wipe is a 15 s press. The hub measures them.
enum class Press { Short, Long, Wipe };

struct MachineInfo {
  uint16_t vendor = 0;
  uint16_t product = 0;
  std::string name;
};

enum class ErrorCode {
  BadRequest,
  UnknownType,
  State,
  Busy,
  NotHolder,
  ChunkCheck,
  RunCheck,
  Kind,
  UnknownRun,
  Update,
  Kem,
};

// The names the codes have on the wire.
const char *error_code_name(ErrorCode code);

struct HolderView {
  std::string job_id;
  std::string job_name;
  std::string holder_name;
  bool operator==(const HolderView &) const = default;
};

struct WaitView {
  std::optional<std::string> wait_id;  // null clears the wait
  std::string job;
  std::string step;
  std::vector<std::string> actions;
  bool operator==(const WaitView &) const = default;
};

// The state object of the protocol.
struct StateView {
  BoxState state = BoxState::NoMachine;
  std::optional<std::string> run_id;
  std::optional<std::string> run_name;
  uint64_t bytes_total = 0;
  uint64_t bytes_sent = 0;
  uint32_t chunks_total = 0;
  std::optional<uint32_t> chunk_next;
  std::optional<std::string> reason;
  std::optional<HolderView> holder;
  std::optional<WaitView> waiting;
  bool operator==(const StateView &) const = default;
};

}  // namespace maker_uplink::core
