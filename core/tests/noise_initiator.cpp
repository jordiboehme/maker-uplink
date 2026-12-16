#include "noise_initiator.h"

#include <noise/protocol.h>

#include <algorithm>

namespace uplink_test {

NoiseInitiator::~NoiseInitiator() {
  if (hs_ != nullptr) noise_handshakestate_free(hs_);
  if (send_ != nullptr) noise_cipherstate_free(send_);
  if (recv_ != nullptr) noise_cipherstate_free(recv_);
}

void NoiseInitiator::set_fixed_ephemeral(std::span<const uint8_t, 32> priv) {
  std::copy(priv.begin(), priv.end(), fixed_.begin());
  has_fixed_ = true;
}

bool NoiseInitiator::start(std::span<const uint8_t, 32> psk, std::span<const uint8_t> prologue) {
  if (hs_ != nullptr) return false;
  if (noise_handshakestate_new_by_name(&hs_, "Noise_NNpsk0_25519_ChaChaPoly_SHA256", NOISE_ROLE_INITIATOR) !=
      NOISE_ERROR_NONE)
    return false;
  if (noise_handshakestate_set_pre_shared_key(hs_, psk.data(), psk.size()) != NOISE_ERROR_NONE) return false;
  if (noise_handshakestate_set_prologue(hs_, prologue.data(), prologue.size()) != NOISE_ERROR_NONE) return false;
  if (has_fixed_) {
    NoiseDHState *dh = noise_handshakestate_get_fixed_ephemeral_dh(hs_);
    if (dh == nullptr || noise_dhstate_set_keypair_private(dh, fixed_.data(), fixed_.size()) != NOISE_ERROR_NONE)
      return false;
  }
  return noise_handshakestate_start(hs_) == NOISE_ERROR_NONE;
}

bool NoiseInitiator::write_message(std::vector<uint8_t> &out, std::span<const uint8_t> payload) {
  if (hs_ == nullptr || noise_handshakestate_get_action(hs_) != NOISE_ACTION_WRITE_MESSAGE) return false;
  out.assign(NOISE_MAX_PAYLOAD_LEN, 0);
  NoiseBuffer buf;
  noise_buffer_set_output(buf, out.data(), out.size());
  std::vector<uint8_t> pay_bytes(payload.begin(), payload.end());
  NoiseBuffer pay;
  noise_buffer_set_input(pay, pay_bytes.data(), pay_bytes.size());
  if (noise_handshakestate_write_message(hs_, &buf, payload.empty() ? nullptr : &pay) != NOISE_ERROR_NONE)
    return false;
  out.resize(buf.size);
  return true;
}

bool NoiseInitiator::read_message(std::span<const uint8_t> message) {
  if (hs_ == nullptr || noise_handshakestate_get_action(hs_) != NOISE_ACTION_READ_MESSAGE) return false;
  std::vector<uint8_t> in(message.begin(), message.end());
  std::vector<uint8_t> payload(NOISE_MAX_PAYLOAD_LEN);
  NoiseBuffer msg;
  NoiseBuffer pay;
  noise_buffer_set_input(msg, in.data(), in.size());
  noise_buffer_set_output(pay, payload.data(), payload.size());
  if (noise_handshakestate_read_message(hs_, &msg, &pay) != NOISE_ERROR_NONE || pay.size != 0) return false;
  if (noise_handshakestate_get_action(hs_) != NOISE_ACTION_SPLIT) return false;
  if (noise_handshakestate_get_handshake_hash(hs_, hash_.data(), hash_.size()) != NOISE_ERROR_NONE) return false;
  if (noise_handshakestate_split(hs_, &send_, &recv_) != NOISE_ERROR_NONE) return false;
  noise_handshakestate_free(hs_);
  hs_ = nullptr;
  return true;
}

bool NoiseInitiator::encrypt(std::span<const uint8_t> plain, std::vector<uint8_t> &out) {
  if (send_ == nullptr || plain.size() > 65519) return false;
  out.assign(plain.begin(), plain.end());
  out.resize(plain.size() + 16);
  NoiseBuffer buf;
  noise_buffer_set_inout(buf, out.data(), plain.size(), out.size());
  if (noise_cipherstate_encrypt(send_, &buf) != NOISE_ERROR_NONE) return false;
  out.resize(buf.size);
  return true;
}

bool NoiseInitiator::decrypt(std::span<const uint8_t> cipher, std::vector<uint8_t> &out) {
  if (recv_ == nullptr || cipher.size() < 16 || cipher.size() > 65535) return false;
  out.assign(cipher.begin(), cipher.end());
  NoiseBuffer buf;
  noise_buffer_set_inout(buf, out.data(), out.size(), out.size());
  if (noise_cipherstate_decrypt(recv_, &buf) != NOISE_ERROR_NONE) return false;
  out.resize(buf.size);
  return true;
}

}  // namespace uplink_test
