// JSON messages of the protocol, in and out (ArduinoJson).
//
// Memory per request: parse_request() reads one message at a time into a
// JsonDocument on the heap and frees it before it returns.
// - A filter keeps only the fields of the protocol. Unknown fields are skipped
//   and take no memory, however big they are.
// - The document may take at most kJsonMemoryBytes (16 KiB). A message that
//   needs more is Unreadable. ArduinoJson needs 8 bytes per value on the ESP32
//   (16 on a 64-bit host) plus the text of the strings, so every valid request
//   (the largest is `pair` with its ek of about 2.1 KB) fits many times over.
// - Nesting is limited to kJsonNestingLimit (10) levels, on the host and the
//   device alike (ArduinoJson's own default differs between builds).
// - ARDUINOJSON_USE_LONG_LONG is 1 on both, so a u64 above 2^32 is a number on
//   both and a chunk's data frames are counted the same way.
// The filter document is built once, on the first call, and kept (under 2 KiB).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "uplink_types.h"

namespace maker_uplink::core {

// A JSON message is at most 65519 bytes (the plaintext of a frame).
constexpr size_t kMaxJsonBytes = 65519;
constexpr uint8_t kJsonNestingLimit = 10;
constexpr size_t kJsonMemoryBytes = 16384;
// Strings in requests are short, so a `state` with all of them still fits in
// one frame. `ek` is longer: base64 of a 1568-byte key.
constexpr size_t kMaxTextBytes = 256;
constexpr size_t kMaxEkBytes = 4096;
constexpr size_t kMaxActions = 16;

enum class RequestType {
  Unknown,
  State,
  Pair,
  Unpair,
  Hold,
  Release,
  Upload,
  Chunk,
  Start,
  Pause,
  Resume,
  Stop,
  Waiting,
  Update,
  ResetDone,
  MachineStopped,
};

enum class ParseStatus {
  Ok,
  // Not an object, no u32 req, no type, a missing field, a field of the wrong
  // type, a string that is too long or has a NUL in it.
  BadRequest,
  UnknownType,  // a type this box does not know (the req is set)
  // Not JSON, too big, nested too deep or more than kJsonMemoryBytes to read.
  // The box cannot know what the app meant, so the connection ends.
  Unreadable,
};

// One request. Which fields are set depends on the type. Unknown fields are
// ignored. The strings are copied: nothing points into the input.
struct ParsedRequest {
  ParseStatus status = ParseStatus::BadRequest;
  RequestType type = RequestType::Unknown;
  std::optional<uint32_t> req;  // set when it could be read, also on an error

  std::string run_id;      // chunk, start, pause, resume, stop, reset_done, machine_stopped, upload
  std::string app_name;    // pair
  std::string kem;         // pair (empty when missing)
  std::string ek;          // pair (base64, empty when missing)
  std::string job_id;      // hold, release
  std::string job_name;    // hold
  std::string holder_id;   // hold, release
  std::string holder_name; // hold
  bool take_over = false;  // hold
  std::string name;        // upload
  std::string kind;        // upload
  uint64_t size = 0;       // upload, chunk
  std::string sha256;      // upload, chunk
  uint32_t chunks = 0;     // upload
  uint32_t index = 0;      // chunk
  // chunk: set when it is a number, also when another field (req included) is
  // missing or bad, so the caller knows how many data frames follow.
  std::optional<uint64_t> packed_size;
  std::optional<std::string> wait_id;  // waiting (null or missing: none)
  std::string job;                     // waiting
  std::string step;                    // waiting
  std::vector<std::string> actions;    // waiting
  std::string action;                  // update
};

ParsedRequest parse_request(std::span<const uint8_t> json);

// Answers.
struct OkExtras {
  const StateView *state = nullptr;
  bool has_available = false;  // update check: "available": the version or null
  std::string available;       // empty means null
  bool duplicate = false;
};
std::string encode_ok(uint32_t req, const OkExtras &extras = {});

struct BusyInfo {
  HolderView holder;
  std::optional<uint64_t> away_s;
};
std::string encode_error(uint32_t req, ErrorCode code, std::string_view message, const BusyInfo *busy = nullptr);

// Pushes.
struct HelloView {
  std::string box_id, box_name, firmware, board;
  uint32_t slots = 2;
  uint64_t slot_bytes = 0;
  uint64_t chunk_max_bytes = 0;
  std::string driver_name;
  bool machine_connected = false;
  std::optional<uint16_t> vendor;
  std::optional<uint16_t> product;
  std::optional<std::string> machine_name;
  StateView state;
};

std::string encode_hello(const HelloView &hello);
std::string encode_state(const StateView &state);
std::string encode_want(std::string_view run_id, uint32_t index);
std::string encode_event(std::string_view source, std::string_view action, std::string_view wait_id);
std::string encode_pair_wait();
std::string encode_paired(std::string_view key_id_hex, std::string_view box_random_b64, std::string_view ct_b64);
std::string encode_pair_failed(std::string_view reason);

}  // namespace maker_uplink::core
