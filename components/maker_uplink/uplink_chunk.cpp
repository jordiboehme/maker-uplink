#include "uplink_chunk.h"

#include <sodium.h>

#include <algorithm>
#include <new>

#include <miniz_tinfl.h>

namespace maker_uplink::core {

bool CommandFramer::feed(uint8_t byte) {
  constexpr uint8_t kEsc = 0x1b;
  constexpr uint8_t kEtx = 0x03;
  switch (state_) {
    case State::Start:
      if (byte == kEsc) {
        state_ = State::AfterEsc;
        return false;
      }
      if (byte == kEtx) return true;  // a command of just ETX
      state_ = State::Body;
      return false;
    case State::AfterEsc:  // ESC plus one byte, whatever the byte is
      state_ = State::Start;
      return true;
    case State::Body:
      if (byte == kEtx) {
        state_ = State::Start;
        return true;
      }
      return false;
  }
  return false;
}

bool CommandSplitter::push(std::span<const uint8_t> bytes, CommandSink &sink) {
  if (failed_) return false;
  auto append = [this](std::span<const uint8_t> piece) {
    if (carry_.size() + piece.size() > kMaxCommandBytes) return false;
    const size_t need = carry_.size() + piece.size();
    if (carry_.capacity() < need) carry_.reserve(std::min(kMaxCommandBytes, std::max(need, 2 * carry_.capacity())));
    carry_.insert(carry_.end(), piece.begin(), piece.end());
    return true;
  };
  size_t start = 0;
  for (size_t i = 0; i < bytes.size(); i++) {
    if (!framer_.feed(bytes[i])) continue;
    const std::span<const uint8_t> piece = bytes.subspan(start, i + 1 - start);
    start = i + 1;
    if (carry_.empty()) {
      // The whole command is in this push: no copy.
      if (piece.size() > kMaxCommandBytes || !sink.command(piece)) {
        failed_ = true;
        return false;
      }
    } else {
      if (!append(piece) || !sink.command(carry_)) {
        failed_ = true;
        return false;
      }
      carry_.clear();
    }
  }
  if (start < bytes.size() && !append(bytes.subspan(start))) {
    failed_ = true;
    return false;
  }
  return true;
}

namespace {

// Raw deflate into a 32 KiB circular window. All the packed bytes are in
// memory, so the inflater is never told that more input follows.
class Inflater {
 public:
  static constexpr size_t kWindow = TINFL_LZ_DICT_SIZE;
  static_assert((kWindow & (kWindow - 1)) == 0);

  explicit Inflater(std::span<const uint8_t> packed) : in_(packed.data()), in_left_(packed.size()) {
    tinfl_init(&decomp_);
  }

  enum class Step { Data, Done, Error };

  // Packed bytes the stream did not use. Meaningful once Done came.
  size_t unused() const { return in_left_; }

  // Unpacks into the window. tinfl wants the output space to end at the end of
  // the window, so one call gives up to the rest of the window, never more.
  // `out` is the new bytes; it stays valid until the next call. Done comes
  // with the last bytes, if any.
  Step step(std::span<const uint8_t> &out) {
    static const uint8_t kNone = 0;
    size_t in_n = in_left_;
    size_t out_n = kWindow - pos_;
    const tinfl_status status =
        tinfl_decompress(&decomp_, in_ != nullptr ? in_ : &kNone, &in_n, window_, window_ + pos_, &out_n, 0);
    in_ += in_n;
    in_left_ -= in_n;
    out = std::span<const uint8_t>(window_ + pos_, out_n);
    pos_ = (pos_ + out_n) & (kWindow - 1);
    if (status == TINFL_STATUS_DONE) return Step::Done;
    if (status != TINFL_STATUS_HAS_MORE_OUTPUT) return Step::Error;  // failed, or wants input that is not there
    if (in_n == 0 && out_n == 0) return Step::Error;                 // no progress
    return Step::Data;
  }

 private:
  tinfl_decompressor decomp_;
  uint8_t window_[kWindow];
  size_t pos_ = 0;
  const uint8_t *in_;
  size_t in_left_;
};

class CheckSink : public CommandSink {
 public:
  CheckSink(const Driver &driver, bool keep_last) : driver_(driver), keep_last_(keep_last) {}
  bool command(std::span<const uint8_t> command) override {
    if (!driver_.allows(command)) {
      refused_ = true;
      return false;
    }
    if (keep_last_) last_.assign(command.begin(), command.end());
    return true;
  }
  bool refused() const { return refused_; }
  const std::vector<uint8_t> &last() const { return last_; }

 private:
  const Driver &driver_;
  bool keep_last_;
  bool refused_ = false;
  std::vector<uint8_t> last_;
};

struct CheckState {
  CheckState(std::span<const uint8_t> packed, const Driver &driver, bool last_chunk)
      : inflater(packed), sink(driver, last_chunk) {
    crypto_hash_sha256_init(&sha);
  }
  Inflater inflater;
  CommandSplitter splitter;
  CheckSink sink;
  crypto_hash_sha256_state sha;
};

}  // namespace

CheckResult check_chunk(std::span<const uint8_t> packed, uint64_t size, std::span<const uint8_t, 32> sha256,
                        const Driver &driver, bool last_chunk, crypto_hash_sha256_state *run_hash) {
  if (size == 0) return CheckResult::fail(CheckFailure::BadSize);
  // The one working area: a fixed size, whatever `size` and `packed` are.
  CheckState *raw = new (std::nothrow) CheckState(packed, driver, last_chunk);
  if (raw == nullptr) return CheckResult::fail(CheckFailure::Memory);
  std::unique_ptr<CheckState> st(raw);

  uint64_t produced = 0;
  for (;;) {
    // At most one window of work per step. More than `size` stops at once.
    std::span<const uint8_t> out;
    const Inflater::Step step = st->inflater.step(out);
    if (step == Inflater::Step::Error) return CheckResult::fail(CheckFailure::BadDeflate);
    if (out.size() > size - produced) return CheckResult::fail(CheckFailure::TooLong);
    produced += out.size();
    crypto_hash_sha256_update(&st->sha, out.data(), out.size());
    if (run_hash != nullptr) crypto_hash_sha256_update(run_hash, out.data(), out.size());
    if (!st->splitter.push(out, st->sink)) {
      return CheckResult::fail(st->sink.refused() ? CheckFailure::NotAllowed : CheckFailure::BadCommand);
    }
    if (step == Inflater::Step::Done) break;
  }
  if (produced < size) return CheckResult::fail(CheckFailure::TooShort);
  if (st->inflater.unused() != 0) return CheckResult::fail(CheckFailure::TrailingBytes);
  if (st->splitter.in_command()) return CheckResult::fail(CheckFailure::BadCommand);
  uint8_t digest[32];
  crypto_hash_sha256_final(&st->sha, digest);
  if (sodium_memcmp(digest, sha256.data(), 32) != 0) return CheckResult::fail(CheckFailure::BadSha);
  if (last_chunk && !driver.last_chunk_ok(st->sink.last())) return CheckResult::fail(CheckFailure::BadLastCommand);
  return CheckResult::good();
}

struct ChunkReader::State {
  explicit State(std::span<const uint8_t> packed) : inflater(packed) {}
  Inflater inflater;
  std::span<const uint8_t> segment;  // unpacked bytes not given out yet
  bool finished = false;
};

ChunkReader::ChunkReader(std::span<const uint8_t> packed) : state_(new (std::nothrow) State(packed)) {
  failed_ = state_ == nullptr;
}

ChunkReader::~ChunkReader() = default;

size_t ChunkReader::next_command(std::vector<uint8_t> &out) {
  out.clear();
  if (failed_) return 0;
  CommandFramer framer;
  for (;;) {
    if (state_->segment.empty()) {
      if (state_->finished) {
        failed_ = framer.in_command();  // the chunk ended inside a command
        return 0;
      }
      const Inflater::Step step = state_->inflater.step(state_->segment);
      if (step == Inflater::Step::Error) {
        failed_ = true;
        out.clear();
        return 0;
      }
      state_->finished = step == Inflater::Step::Done;
      continue;
    }
    const uint8_t byte = state_->segment.front();
    state_->segment = state_->segment.subspan(1);
    if (out.size() >= kMaxCommandBytes) {
      failed_ = true;
      out.clear();
      return 0;
    }
    out.push_back(byte);
    if (framer.feed(byte)) return out.size();
  }
}

}  // namespace maker_uplink::core
