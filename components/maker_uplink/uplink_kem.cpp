#include "uplink_kem.h"

#include <mlkem_native.h>
#include <sodium.h>

#include <algorithm>

#include "uplink_hkdf.h"

namespace maker_uplink::core {

static_assert(MLKEM1024_PUBLICKEYBYTES == kKemEkBytes);
static_assert(MLKEM1024_CIPHERTEXTBYTES == kKemCtBytes);
static_assert(MLKEM_BYTES == 32);

bool kem_check_ek(std::span<const uint8_t> ek) {
  return ek.size() == kKemEkBytes && uplink_mlkem_check_pk(ek.data()) == 0;
}

bool kem_encaps(std::span<const uint8_t> ek, std::span<const uint8_t, 32> m, std::vector<uint8_t> &ct_out,
                std::array<uint8_t, 32> &ss_out) {
  ct_out.assign(kKemCtBytes, 0);
  // enc_derand runs the FIPS 203 modulus check on ek itself.
  if (ek.size() != kKemEkBytes || uplink_mlkem_enc_derand(ct_out.data(), ss_out.data(), ek.data(), m.data()) != 0) {
    ct_out.clear();
    sodium_memzero(ss_out.data(), ss_out.size());
    return false;
  }
  return true;
}

std::vector<uint8_t> pairing_info(std::span<const uint8_t> ek, std::span<const uint8_t> ct) {
  static constexpr char kLabel[] = "maker-uplink pair v1";
  static constexpr char kKem[] = "ML-KEM-1024";
  std::vector<uint8_t> info;
  info.reserve(sizeof(kLabel) + sizeof(kKem) + 64);
  // sizeof includes the terminating zero, which is the 0x00 separator.
  info.insert(info.end(), kLabel, kLabel + sizeof(kLabel));
  info.insert(info.end(), kKem, kKem + sizeof(kKem));
  uint8_t digest[32];
  crypto_hash_sha256(digest, ek.data(), ek.size());
  info.insert(info.end(), digest, digest + sizeof(digest));
  crypto_hash_sha256(digest, ct.data(), ct.size());
  info.insert(info.end(), digest, digest + sizeof(digest));
  return info;
}

std::array<uint8_t, 32> pairing_key(std::span<const uint8_t, 32> h, std::span<const uint8_t, 32> ss,
                                    std::span<const uint8_t, 32> box_random, std::span<const uint8_t> ek,
                                    std::span<const uint8_t> ct) {
  uint8_t ikm[64];
  std::copy(ss.begin(), ss.end(), ikm);
  std::copy(box_random.begin(), box_random.end(), ikm + 32);
  const std::vector<uint8_t> info = pairing_info(ek, ct);
  const std::array<uint8_t, 32> key = hkdf_sha256_32(h, ikm, info);
  sodium_memzero(ikm, sizeof(ikm));
  return key;
}

}  // namespace maker_uplink::core
