// Pairing (docs/protocol.md "Pairing"): the window, the pair that waits for
// the short press, and the making of a new key. Plain rules, no I/O: the core
// sends the answers and pushes.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "uplink_ports.h"
#include "uplink_types.h"

namespace maker_uplink::core {

// The only KEM of protocol version 1.
constexpr std::string_view kKemName = "ML-KEM-1024";

// Decodes ek (padded standard base64, nothing before or after it) and runs
// the FIPS 203 encapsulation key check. False when either fails.
bool read_ek(std::string_view b64, std::vector<uint8_t> &ek);

class Pairing {
 public:
  // The long press opens the window for this long.
  static constexpr uint64_t kWindowMs = 2 * 60 * 1000;

  // A valid pair that waits for the short press.
  struct Pending {
    ConnId conn = 0;
    std::string app_name;
    std::vector<uint8_t> ek;
  };

  void open_window(uint64_t now_ms) { until_ms_ = now_ms + kWindowMs; }
  void close_window() { until_ms_.reset(); }
  bool window_open(uint64_t now_ms) const { return until_ms_ && now_ms < *until_ms_; }
  // The window is still set: it was opened and the core did not see it run
  // out yet.
  bool window_set() const { return until_ms_.has_value(); }
  // When the window ran out at now_ms: closes it and hands over the pending
  // pair, if any, so the core can send it pair_failed with timeout.
  std::optional<Pending> expire(uint64_t now_ms);

  std::optional<Pending> pending;

 private:
  std::optional<uint64_t> until_ms_;
};

// A new key for the pending pair. Draws box_random (32 bytes), then key_id
// (16 bytes, drawn again while it is zero or taken), then the ML-KEM m (32
// bytes), all from random. Encapsulates to the pending ek and derives the key
// with h, the handshake hash of the pairing connection. Fills key and the
// text of the `paired` push. False when h is all zero, no free key_id came
// after a few tries, or the encapsulation failed. Every secret it used is
// wiped before it returns.
bool make_key(std::span<const uint8_t, 32> h, const Pairing::Pending &pending, Random &random,
              const std::vector<StoredKey> &keys, StoredKey &key, std::string &paired_json);

}  // namespace maker_uplink::core
