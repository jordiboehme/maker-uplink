#include "uplink_noise.h"

#include <noise/protocol.h>
#include <sodium.h>

#include <algorithm>
#include <iterator>

namespace maker_uplink::core {

namespace {
constexpr char kProtocolName[] = "Noise_NNpsk0_25519_ChaChaPoly_SHA256";
constexpr uint8_t kPrologueText[] = {'m', 'a', 'k', 'e', 'r', '-', 'u', 'p', 'l', 'i', 'n', 'k', '/', '1'};
constexpr size_t kTagBytes = 16;
// Each handshake message is an ephemeral key (32) and the tag of the empty
// payload (16).
constexpr size_t kHandshakeMessageBytes = 48;
}  // namespace

const std::array<uint8_t, 32> kPairingPsk = {0x1b, 0x35, 0xf1, 0x46, 0x13, 0x5d, 0x6d, 0xe6, 0xb7, 0xc7, 0xb6,
                                             0xd5, 0xa4, 0x6a, 0x6e, 0x90, 0xc5, 0x62, 0xd3, 0x1d, 0x31, 0x90,
                                             0x70, 0xeb, 0x11, 0x38, 0xa3, 0x52, 0x7c, 0xf3, 0x4e, 0x58};

std::vector<uint8_t> prologue(std::span<const uint8_t> app_intro, std::span<const uint8_t> box_intro) {
  std::vector<uint8_t> out;
  out.reserve(sizeof(kPrologueText) + app_intro.size() + box_intro.size());
  out.insert(out.end(), std::begin(kPrologueText), std::end(kPrologueText));
  out.insert(out.end(), app_intro.begin(), app_intro.end());
  out.insert(out.end(), box_intro.begin(), box_intro.end());
  return out;
}

NoiseResponder::~NoiseResponder() { fail(); }

void NoiseResponder::fail() {
  // noise-c wipes its states when it frees them.
  if (hs_ != nullptr) noise_handshakestate_free(hs_);
  if (send_ != nullptr) noise_cipherstate_free(send_);
  if (recv_ != nullptr) noise_cipherstate_free(recv_);
  hs_ = nullptr;
  send_ = nullptr;
  recv_ = nullptr;
  sodium_memzero(fixed_ephemeral_.data(), fixed_ephemeral_.size());
  has_fixed_ephemeral_ = false;
  // A dead session's h can never become a pairing key.
  sodium_memzero(hash_.data(), hash_.size());
  dead_ = true;
}

void NoiseResponder::set_fixed_ephemeral(std::span<const uint8_t, 32> priv) {
  std::copy(priv.begin(), priv.end(), fixed_ephemeral_.begin());
  has_fixed_ephemeral_ = true;
}

bool NoiseResponder::start(std::span<const uint8_t, 32> psk, std::span<const uint8_t> pro) {
  if (dead_ || hs_ != nullptr || send_ != nullptr) {
    fail();
    return false;
  }
  if (sodium_init() < 0 ||
      noise_handshakestate_new_by_name(&hs_, kProtocolName, NOISE_ROLE_RESPONDER) != NOISE_ERROR_NONE ||
      noise_handshakestate_set_pre_shared_key(hs_, psk.data(), psk.size()) != NOISE_ERROR_NONE ||
      noise_handshakestate_set_prologue(hs_, pro.data(), pro.size()) != NOISE_ERROR_NONE) {
    fail();
    return false;
  }
  if (has_fixed_ephemeral_) {
    NoiseDHState *dh = noise_handshakestate_get_fixed_ephemeral_dh(hs_);
    const bool ok = dh != nullptr && noise_dhstate_set_keypair_private(dh, fixed_ephemeral_.data(),
                                                                       fixed_ephemeral_.size()) == NOISE_ERROR_NONE;
    sodium_memzero(fixed_ephemeral_.data(), fixed_ephemeral_.size());
    has_fixed_ephemeral_ = false;
    if (!ok) {
      fail();
      return false;
    }
  }
  if (noise_handshakestate_start(hs_) != NOISE_ERROR_NONE) {
    fail();
    return false;
  }
  return true;
}

bool NoiseResponder::read_message(std::span<const uint8_t> message) {
  // Any other size cannot be the app's message (or has a payload).
  if (hs_ == nullptr || noise_handshakestate_get_action(hs_) != NOISE_ACTION_READ_MESSAGE ||
      message.size() != kHandshakeMessageBytes) {
    fail();
    return false;
  }
  // noise-c decrypts in place, so it reads from a copy.
  uint8_t in[kHandshakeMessageBytes];
  std::copy(message.begin(), message.end(), in);
  NoiseBuffer msg;
  noise_buffer_set_input(msg, in, sizeof(in));
  // The payload must be empty: no room for one means any payload fails.
  uint8_t payload[1];
  NoiseBuffer pay;
  noise_buffer_set_output(pay, payload, 0);
  if (noise_handshakestate_read_message(hs_, &msg, &pay) != NOISE_ERROR_NONE || pay.size != 0) {
    fail();
    return false;
  }
  return true;
}

bool NoiseResponder::write_message(std::vector<uint8_t> &out) {
  out.clear();
  if (hs_ == nullptr || noise_handshakestate_get_action(hs_) != NOISE_ACTION_WRITE_MESSAGE) {
    fail();
    return false;
  }
  out.resize(kHandshakeMessageBytes);
  NoiseBuffer msg;
  noise_buffer_set_output(msg, out.data(), out.size());
  if (noise_handshakestate_write_message(hs_, &msg, nullptr) != NOISE_ERROR_NONE ||
      noise_handshakestate_get_action(hs_) != NOISE_ACTION_SPLIT ||
      noise_handshakestate_get_handshake_hash(hs_, hash_.data(), hash_.size()) != NOISE_ERROR_NONE) {
    out.clear();
    fail();
    return false;
  }
  out.resize(msg.size);
  return true;
}

bool NoiseResponder::split() {
  if (hs_ == nullptr || noise_handshakestate_get_action(hs_) != NOISE_ACTION_SPLIT ||
      noise_handshakestate_split(hs_, &send_, &recv_) != NOISE_ERROR_NONE) {
    fail();
    return false;
  }
  noise_handshakestate_free(hs_);
  hs_ = nullptr;
  return true;
}

bool NoiseResponder::encrypt(std::span<const uint8_t> plain, std::vector<uint8_t> &out) {
  out.clear();
  if (send_ == nullptr || plain.size() > kMaxNoisePlaintext) {
    fail();
    return false;
  }
  out.resize(plain.size() + kTagBytes);
  std::copy(plain.begin(), plain.end(), out.begin());
  NoiseBuffer buf;
  noise_buffer_set_inout(buf, out.data(), plain.size(), out.size());
  if (noise_cipherstate_encrypt(send_, &buf) != NOISE_ERROR_NONE || buf.size != out.size()) {
    out.clear();
    fail();
    return false;
  }
  return true;
}

bool NoiseResponder::decrypt(std::span<const uint8_t> cipher, std::vector<uint8_t> &out) {
  out.clear();
  if (recv_ == nullptr || cipher.size() < kTagBytes || cipher.size() > NOISE_MAX_PAYLOAD_LEN) {
    fail();
    return false;
  }
  out.assign(cipher.begin(), cipher.end());
  NoiseBuffer buf;
  noise_buffer_set_inout(buf, out.data(), out.size(), out.size());
  if (noise_cipherstate_decrypt(recv_, &buf) != NOISE_ERROR_NONE) {
    out.clear();
    fail();
    return false;
  }
  out.resize(buf.size);
  return true;
}

}  // namespace maker_uplink::core
