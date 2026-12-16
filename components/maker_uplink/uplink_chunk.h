// The chunk check and the chunk reader. Plain C++, no ESPHome.
//
// A chunk is raw deflate. The check unpacks it once into a fixed 32 KiB
// window, stops after `size` bytes and throws the output away. The reader
// unpacks it a second time while the core sends, one whole command at a time.
// Nothing here allocates from `size` or from the packed length.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "uplink_ports.h"

// libsodium's SHA-256 state (sodium.h), kept out of this header.
struct crypto_hash_sha256_state;

namespace maker_uplink::core {

// No GPGL command comes near this length. A longer one fails the check.
constexpr size_t kMaxCommandBytes = 65536;

// Command framing of GPGL: ESC (0x1b) plus one byte is a command. Any other
// command is the bytes up to and including ETX (0x03).
class CommandFramer {
 public:
  // Takes the next byte. True when the byte ends a command.
  bool feed(uint8_t byte);
  // True between the first byte of a command and its end.
  bool in_command() const { return state_ != State::Start; }

 private:
  enum class State { Start, AfterEsc, Body };
  State state_ = State::Start;
};

class CommandSink {
 public:
  virtual ~CommandSink() = default;
  // One whole command. False stops the split (the command is refused).
  virtual bool command(std::span<const uint8_t> command) = 0;
};

// Streaming splitter. A command that crosses a push is kept in a buffer of at
// most kMaxCommandBytes.
class CommandSplitter {
 public:
  // False when the sink refused a command or one grew past kMaxCommandBytes.
  // After a false the splitter takes nothing more.
  bool push(std::span<const uint8_t> bytes, CommandSink &sink);
  bool in_command() const { return framer_.in_command(); }
  bool failed() const { return failed_; }

 private:
  CommandFramer framer_;
  std::vector<uint8_t> carry_;  // grows to a command's length, never past kMaxCommandBytes
  bool failed_ = false;
};

enum class CheckFailure {
  BadSize,         // size is 0
  BadDeflate,      // the packed bytes are not raw deflate
  TooLong,         // unpacks to more than size
  TrailingBytes,   // packed bytes after the end of the deflate stream
  TooShort,        // unpacks to less than size
  BadSha,          // the SHA-256 of the raw bytes is not the one given
  BadCommand,      // a command is too long, or the chunk ends inside one
  NotAllowed,      // the driver refused a command
  BadLastCommand,  // the driver refused the last command of the last chunk
  Memory,          // the fixed working memory could not be taken
};

struct CheckResult {
  bool ok = false;
  CheckFailure reason = CheckFailure::BadDeflate;  // only when !ok

  static CheckResult good() { return {true, CheckFailure::BadDeflate}; }
  static CheckResult fail(CheckFailure why) { return {false, why}; }
};

// Pass 1. Everything in point 3 to 7 of "The chunk check" in docs/protocol.md.
// Points 1 and 2 (packed_size, slot size, frames) belong to the caller.
// When run_hash is given, the raw bytes are added to it as they are unpacked
// (the whole-run hash); the caller passes a copy and keeps it only when the
// chunk passed.
CheckResult check_chunk(std::span<const uint8_t> packed, uint64_t size,
                        std::span<const uint8_t, 32> sha256, const Driver &driver, bool last_chunk,
                        crypto_hash_sha256_state *run_hash = nullptr);

// Pass 2. Unpacks a chunk that passed the check, one whole command per call.
class ChunkReader {
 public:
  explicit ChunkReader(std::span<const uint8_t> packed);
  ~ChunkReader();
  ChunkReader(const ChunkReader &) = delete;
  ChunkReader &operator=(const ChunkReader &) = delete;

  // Replaces `out` with the next whole command. Returns its length, or 0 at
  // the end of the chunk (and after an error, see failed()). The reader has
  // no bound on the output: it is for a chunk that passed check_chunk().
  size_t next_command(std::vector<uint8_t> &out);
  bool failed() const { return failed_; }

 private:
  struct State;
  std::unique_ptr<State> state_;
  bool failed_ = false;
};

}  // namespace maker_uplink::core
