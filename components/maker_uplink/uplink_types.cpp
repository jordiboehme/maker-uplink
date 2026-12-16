#include "uplink_types.h"

namespace maker_uplink::core {

const char *state_name(BoxState state) {
  switch (state) {
    case BoxState::NoMachine: return "no_machine";
    case BoxState::Idle: return "idle";
    case BoxState::Loaded: return "loaded";
    case BoxState::Running: return "running";
    case BoxState::Stalled: return "stalled";
    case BoxState::Paused: return "paused";
    case BoxState::Sent: return "sent";
    case BoxState::Done: return "done";
    case BoxState::Failed: return "failed";
    case BoxState::Stopped: return "stopped";
  }
  return "idle";
}

const char *error_code_name(ErrorCode code) {
  switch (code) {
    case ErrorCode::BadRequest: return "bad_request";
    case ErrorCode::UnknownType: return "unknown_type";
    case ErrorCode::State: return "state";
    case ErrorCode::Busy: return "busy";
    case ErrorCode::NotHolder: return "not_holder";
    case ErrorCode::ChunkCheck: return "chunk_check";
    case ErrorCode::RunCheck: return "run_check";
    case ErrorCode::Kind: return "kind";
    case ErrorCode::UnknownRun: return "unknown_run";
    case ErrorCode::Update: return "update";
    case ErrorCode::Kem: return "kem";
  }
  return "bad_request";
}

}  // namespace maker_uplink::core
