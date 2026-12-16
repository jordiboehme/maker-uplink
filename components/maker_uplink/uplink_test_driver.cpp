#include "uplink_test_driver.h"

#include <sodium.h>

#include <algorithm>

namespace maker_uplink::core {

struct TestDriver::Sha {
  crypto_hash_sha256_state state;
};

TestDriver::TestDriver(uint64_t bytes_per_second) : rate_(bytes_per_second == 0 ? 1 : bytes_per_second), sha_(new Sha) {
  crypto_hash_sha256_init(&sha_->state);
}

TestDriver::~TestDriver() = default;

void TestDriver::begin_run() {
  total_ = 0;
  drained_ = 0;
  credit_ = 0;
  last_byte_ms_ = 0;
  crypto_hash_sha256_init(&sha_->state);
}

void TestDriver::advance(uint64_t now_ms) {
  if (now_ms < last_ms_) now_ms = last_ms_;  // time does not go back
  const uint64_t waiting = total_ - drained_;
  if (waiting == 0) {
    credit_ = 0;  // an idle machine does not save up speed
  } else {
    // credit_ is in byte-milliseconds: `rate_` bytes a second is rate_ per 1000 ms.
    const uint64_t before = credit_;
    credit_ += rate_ * (now_ms - last_ms_);
    const uint64_t can = credit_ / 1000;
    if (can >= waiting) {
      // The buffer ran dry in this span. Find the millisecond it did.
      const uint64_t need = waiting * 1000 - before;
      last_byte_ms_ = last_ms_ + (need + rate_ - 1) / rate_;
      drained_ = total_;
      credit_ = 0;
    } else {
      drained_ += can;
      credit_ -= can * 1000;
    }
  }
  last_ms_ = now_ms;
}

size_t TestDriver::offer(std::span<const uint8_t> bytes, uint64_t now_ms) {
  advance(now_ms);
  if (failed_) return 0;
  const uint64_t waiting = total_ - drained_;
  const size_t room = waiting >= kBufferBytes ? 0 : static_cast<size_t>(kBufferBytes - waiting);
  const size_t take = std::min(room, bytes.size());
  if (take == 0) return 0;
  if (waiting == 0) credit_ = 0;
  crypto_hash_sha256_update(&sha_->state, bytes.data(), take);
  total_ += take;
  return take;
}

uint64_t TestDriver::accepted(uint64_t now_ms) {
  advance(now_ms);
  return drained_;
}

bool TestDriver::machine_idle(uint64_t now_ms) {
  advance(now_ms);
  if (drained_ != total_) return false;
  if (total_ == 0) return true;
  return now_ms >= last_byte_ms_ + 500;
}

void TestDriver::end_run() { failed_ = false; }

std::array<uint8_t, 32> TestDriver::sha256() const {
  crypto_hash_sha256_state copy = sha_->state;
  std::array<uint8_t, 32> out{};
  crypto_hash_sha256_final(&copy, out.data());
  return out;
}

}  // namespace maker_uplink::core
