// Test only: the app side of the handshake (the initiator), with noise-c.
// The Task 4 harness drives the core with it.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

struct NoiseHandshakeState_s;
struct NoiseCipherState_s;

namespace uplink_test {

class NoiseInitiator {
 public:
  NoiseInitiator() = default;
  ~NoiseInitiator();
  NoiseInitiator(const NoiseInitiator &) = delete;
  NoiseInitiator &operator=(const NoiseInitiator &) = delete;

  // Call before start() to use a fixed ephemeral private key.
  void set_fixed_ephemeral(std::span<const uint8_t, 32> priv);
  bool start(std::span<const uint8_t, 32> psk, std::span<const uint8_t> prologue);
  // The first message. The protocol's payload is empty; tests may add one.
  bool write_message(std::vector<uint8_t> &out, std::span<const uint8_t> payload = {});
  bool read_message(std::span<const uint8_t> message);  // the box's answer, then split
  std::array<uint8_t, 32> handshake_hash() const { return hash_; }
  bool encrypt(std::span<const uint8_t> plain, std::vector<uint8_t> &out);
  bool decrypt(std::span<const uint8_t> cipher, std::vector<uint8_t> &out);

 private:
  NoiseHandshakeState_s *hs_ = nullptr;
  NoiseCipherState_s *send_ = nullptr;
  NoiseCipherState_s *recv_ = nullptr;
  std::array<uint8_t, 32> hash_{};
  std::array<uint8_t, 32> fixed_{};
  bool has_fixed_ = false;
};

}  // namespace uplink_test
