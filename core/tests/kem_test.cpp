#include <doctest/doctest.h>

#include <mlkem_native.h>

#include <algorithm>
#include <string>
#include <vector>

#include "uplink_hkdf.h"
#include "uplink_kem.h"
#include "vectors.h"

using namespace maker_uplink::core;
using namespace uplink_test;

namespace {

std::array<uint8_t, 32> key32(const std::string &hex) {
  const std::vector<uint8_t> v = hex_decode(hex);
  REQUIRE(v.size() == 32);
  std::array<uint8_t, 32> out{};
  std::copy(v.begin(), v.end(), out.begin());
  return out;
}

std::string hex(std::span<const uint8_t> v) { return hex_encode(v.data(), v.size()); }

}  // namespace

TEST_CASE("pairing_vector_matches") {
  // mlkem-native against the vector that libcrux made.
  JsonDocument v = load_vector("pairing.json");
  CHECK(v["kem"].as<std::string>() == "ML-KEM-1024");

  const std::vector<uint8_t> seed = hex_decode(v["keygen_seed_hex"].as<std::string>());
  REQUIRE(seed.size() == 64);
  std::vector<uint8_t> ek(MLKEM1024_PUBLICKEYBYTES);
  std::vector<uint8_t> dk(MLKEM1024_SECRETKEYBYTES);
  REQUIRE(uplink_mlkem_keypair_derand(ek.data(), dk.data(), seed.data()) == 0);
  CHECK(hex(ek) == v["ek_hex"].as<std::string>());
  CHECK(kem_check_ek(ek));

  std::vector<uint8_t> ct;
  std::array<uint8_t, 32> ss{};
  REQUIRE(kem_encaps(ek, key32(v["encaps_seed_hex"].as<std::string>()), ct, ss));
  CHECK(hex(ct) == v["ct_hex"].as<std::string>());
  CHECK(hex(ss) == v["ss_hex"].as<std::string>());

  // The app's side: decapsulation gives the same secret.
  std::array<uint8_t, 32> ss_app{};
  REQUIRE(uplink_mlkem_dec(ss_app.data(), ct.data(), dk.data()) == 0);
  CHECK(ss_app == ss);

  CHECK(hex(pairing_info(ek, ct)) == v["info_hex"].as<std::string>());
  const std::array<uint8_t, 32> key = pairing_key(key32(v["handshake_hash_hex"].as<std::string>()), ss,
                                                  key32(v["box_random_hex"].as<std::string>()), ek, ct);
  CHECK(hex(key) == v["key_hex"].as<std::string>());
}

TEST_CASE("ek_with_bad_coefficient_is_refused") {
  JsonDocument v = load_vector("pairing.json");
  std::vector<uint8_t> ek = hex_decode(v["ek_hex"].as<std::string>());
  REQUIRE(kem_check_ek(ek));
  // The first 12-bit coefficient is ek[0] | (ek[1] & 0x0f) << 8. Make it 3329 (q).
  ek[0] = 0x01;
  ek[1] = static_cast<uint8_t>((ek[1] & 0xf0) | 0x0d);
  CHECK_FALSE(kem_check_ek(ek));
  std::vector<uint8_t> ct(5, 0xaa);
  std::array<uint8_t, 32> ss{};
  ss.fill(0xaa);
  CHECK_FALSE(kem_encaps(ek, key32(v["encaps_seed_hex"].as<std::string>()), ct, ss));
  CHECK(ct.empty());
  CHECK(ss == std::array<uint8_t, 32>{});
}

TEST_CASE("ek_with_wrong_length_is_refused") {
  JsonDocument v = load_vector("pairing.json");
  std::vector<uint8_t> ek = hex_decode(v["ek_hex"].as<std::string>());
  std::vector<uint8_t> shorter(ek.begin(), ek.end() - 1);
  std::vector<uint8_t> longer = ek;
  longer.push_back(0);
  CHECK_FALSE(kem_check_ek(shorter));
  CHECK_FALSE(kem_check_ek(longer));
  CHECK_FALSE(kem_check_ek(std::vector<uint8_t>{}));
  std::vector<uint8_t> ct;
  std::array<uint8_t, 32> ss{};
  CHECK_FALSE(kem_encaps(shorter, key32(v["encaps_seed_hex"].as<std::string>()), ct, ss));
  CHECK_FALSE(kem_encaps(longer, key32(v["encaps_seed_hex"].as<std::string>()), ct, ss));
}

TEST_CASE("hkdf_rfc5869_case_1") {
  // RFC 5869, A.1: L = 42, the first 32 bytes of the OKM.
  const std::vector<uint8_t> ikm(22, 0x0b);
  const std::vector<uint8_t> salt = hex_decode("000102030405060708090a0b0c");
  const std::vector<uint8_t> info = hex_decode("f0f1f2f3f4f5f6f7f8f9");
  const std::array<uint8_t, 32> okm = hkdf_sha256_32(salt, ikm, info);
  CHECK(hex(okm) == "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf");
}

TEST_CASE("hkdf_long_salt") {
  // A salt longer than the SHA-256 block (64 bytes) is hashed first (RFC 2104).
  // RFC 5869, A.2: L = 82, the first 32 bytes of the OKM.
  std::vector<uint8_t> ikm(80);
  std::vector<uint8_t> salt(80);
  std::vector<uint8_t> info(80);
  for (size_t i = 0; i < 80; i++) {
    ikm[i] = static_cast<uint8_t>(i);
    salt[i] = static_cast<uint8_t>(0x60 + i);
    info[i] = static_cast<uint8_t>(0xb0 + i);
  }
  const std::array<uint8_t, 32> okm = hkdf_sha256_32(salt, ikm, info);
  CHECK(hex(okm) == "b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c");
}
