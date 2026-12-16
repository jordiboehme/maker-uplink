// Noise_NNpsk0_25519_ChaChaPoly_SHA256 for the box, which is the responder.
// Built on noise-c directly. Handshake payloads are empty (protocol.md, Noise).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct NoiseHandshakeState_s;
struct NoiseCipherState_s;

namespace maker_uplink::core {

// SHA-256 of the ASCII text "maker-uplink pairing v1". It is public.
extern const std::array<uint8_t, 32> kPairingPsk;

// The largest transport plaintext (65535 minus the 16-byte tag).
constexpr size_t kMaxNoisePlaintext = 65519;

// ASCII "maker-uplink/1", then the app intro bytes, then the box intro bytes.
std::vector<uint8_t> prologue(std::span<const uint8_t> app_intro, std::span<const uint8_t> box_intro);

// One connection's Noise state. Steps: start, read_message (the app's first
// message), write_message (the box's answer), handshake_hash, split, then
// encrypt and decrypt. Any failure ends the session: every later call fails.
// A responder is used for one connection only.
class NoiseResponder {
 public:
  NoiseResponder() = default;
  ~NoiseResponder();
  NoiseResponder(const NoiseResponder &) = delete;
  NoiseResponder &operator=(const NoiseResponder &) = delete;

  bool start(std::span<const uint8_t, 32> psk, std::span<const uint8_t> prologue);
  // The app's handshake message. False on a wrong PSK, a changed message or
  // a payload that is not empty.
  bool read_message(std::span<const uint8_t> message);
  // The box's handshake message (the out vector is replaced).
  bool write_message(std::vector<uint8_t> &out);
  // The handshake hash, taken when the handshake is complete (before the
  // split). All zero before that, and after any failure.
  std::array<uint8_t, 32> handshake_hash() const { return hash_; }
  bool split();
  // Transport messages. The out vector is replaced. Keep one out vector per
  // connection, so its memory is reused from frame to frame.
  bool encrypt(std::span<const uint8_t> plain, std::vector<uint8_t> &out);
  bool decrypt(std::span<const uint8_t> cipher, std::vector<uint8_t> &out);

  // For tests only: the ephemeral private key to use. Call it before start().
  void set_fixed_ephemeral(std::span<const uint8_t, 32> priv);

 private:
  void fail();

  NoiseHandshakeState_s *hs_ = nullptr;
  NoiseCipherState_s *send_ = nullptr;
  NoiseCipherState_s *recv_ = nullptr;
  std::array<uint8_t, 32> hash_{};
  std::array<uint8_t, 32> fixed_ephemeral_{};
  bool has_fixed_ephemeral_ = false;
  bool dead_ = false;  // a step failed; the session is over
};

}  // namespace maker_uplink::core
