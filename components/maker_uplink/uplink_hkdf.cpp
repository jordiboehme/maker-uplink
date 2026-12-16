#include "uplink_hkdf.h"

#include <sodium.h>

#include <algorithm>

namespace maker_uplink::core {

namespace {

constexpr size_t kBlock = 64;  // SHA-256 block size

// HMAC-SHA256 (RFC 2104) over the concatenation of two messages.
void hmac_sha256(std::span<const uint8_t> key, std::span<const uint8_t> msg1, std::span<const uint8_t> msg2,
                 uint8_t out[32]) {
  uint8_t k[kBlock] = {0};
  if (key.size() > kBlock) {
    crypto_hash_sha256(k, key.data(), key.size());
  } else if (!key.empty()) {
    std::copy(key.begin(), key.end(), k);
  }
  uint8_t pad[kBlock];
  crypto_hash_sha256_state st;

  for (size_t i = 0; i < kBlock; i++) pad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
  crypto_hash_sha256_init(&st);
  crypto_hash_sha256_update(&st, pad, kBlock);
  crypto_hash_sha256_update(&st, msg1.data(), msg1.size());
  crypto_hash_sha256_update(&st, msg2.data(), msg2.size());
  uint8_t inner[32];
  crypto_hash_sha256_final(&st, inner);

  for (size_t i = 0; i < kBlock; i++) pad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
  crypto_hash_sha256_init(&st);
  crypto_hash_sha256_update(&st, pad, kBlock);
  crypto_hash_sha256_update(&st, inner, sizeof(inner));
  crypto_hash_sha256_final(&st, out);

  sodium_memzero(k, sizeof(k));
  sodium_memzero(pad, sizeof(pad));
  sodium_memzero(inner, sizeof(inner));
  sodium_memzero(&st, sizeof(st));
}

}  // namespace

std::array<uint8_t, 32> hkdf_sha256_32(std::span<const uint8_t> salt, std::span<const uint8_t> ikm,
                                       std::span<const uint8_t> info) {
  // Extract: PRK = HMAC(salt, IKM). An empty salt is the same as 32 zero bytes.
  uint8_t prk[32];
  hmac_sha256(salt, ikm, {}, prk);
  // Expand: the first block T(1) = HMAC(PRK, info || 0x01) is the whole output.
  static constexpr uint8_t kCounter[1] = {0x01};
  std::array<uint8_t, 32> okm{};
  // info || 0x01 as two parts, so nothing is copied.
  hmac_sha256(prk, info, kCounter, okm.data());
  sodium_memzero(prk, sizeof(prk));
  return okm;
}

}  // namespace maker_uplink::core
