// Test only: runs cut into chunks, and the requests that send them.
#pragma once

#include <ArduinoJson.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "harness.h"

namespace uplink_test {

using Bytes = std::vector<uint8_t>;

struct TestRun {
  std::string id;
  std::string name;
  std::vector<Bytes> raw;     // each chunk, raw
  std::vector<Bytes> packed;  // each chunk, raw deflate
  Bytes whole;                // the whole run, raw

  size_t chunks() const { return raw.size(); }
  std::array<uint8_t, 32> sha() const;
  // Raw bytes of chunks [0, n).
  Bytes first(size_t n) const;

  // `upload` with the run's size and hash. `sha_hex` replaces the hash.
  std::string upload_json(const std::string &sha_hex = "") const;
  // `chunk` for chunk i. `index` and `sha_hex` replace the real ones.
  std::string chunk_json(size_t i, int64_t index = -1, const std::string &sha_hex = "") const;
  // The data frames of chunk i: full ones, then the rest.
  std::vector<Bytes> frames(size_t i) const;
};

// A run of whole GPGL commands (no FB, no TB72), cut into `chunks` chunks of
// about `chunk_bytes` raw bytes each. The last chunk ends with H and ETX.
// Noisy chunks barely pack, so a chunk of 150 KB needs several data frames.
TestRun make_run(const std::string &id, size_t chunks, size_t chunk_bytes = 300, bool noisy = false);
// A run of these chunks as they are.
TestRun run_of(const std::string &id, std::vector<Bytes> raw);

Bytes pack(const Bytes &raw);
std::string hex(const std::array<uint8_t, 32> &bytes);
std::array<uint8_t, 32> sha_of(const Bytes &raw);

// Sends chunk i and gives the answer.
JsonDocument send_chunk(TestApp &app, const TestRun &run, size_t i);
// Uploads and sends chunks 0 and 1 (or the one chunk). REQUIREs every ok.
void load(TestApp &app, const TestRun &run);
// {"type":<type>,"run_id":<run_id>}
std::string run_req(const std::string &type, const std::string &run_id);
// The wants among the pushes, as indexes.
std::vector<uint32_t> wants(const std::vector<JsonDocument> &pushes);

}  // namespace uplink_test
