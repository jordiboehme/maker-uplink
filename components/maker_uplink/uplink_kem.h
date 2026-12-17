// ML-KEM-1024 encapsulation (mlkem-native) and the pairing key (protocol.md,
// Pairing key). The box only encapsulates.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace maker_uplink::core {

constexpr size_t kKemEkBytes = 1568;
constexpr size_t kKemCtBytes = 1568;

// True when ek has the right length and passes the FIPS 203 modulus check.
bool kem_check_ek(std::span<const uint8_t> ek);

// Encapsulates to ek with the 32 random bytes m. Gives ct (1568 bytes) and
// the shared secret ss. False when ek is refused; ct and ss are then cleared.
bool kem_encaps(std::span<const uint8_t> ek, std::span<const uint8_t, 32> m, std::vector<uint8_t> &ct_out,
                std::array<uint8_t, 32> &ss_out);

// "maker-uplink pair v1" 0x00 "ML-KEM-1024" 0x00 SHA-256(ek) SHA-256(ct).
std::vector<uint8_t> pairing_info(std::span<const uint8_t> ek, std::span<const uint8_t> ct);

// HKDF-SHA256(salt = h, ikm = ss || box_random, info = pairing_info(ek, ct)).
std::array<uint8_t, 32> pairing_key(std::span<const uint8_t, 32> h, std::span<const uint8_t, 32> ss,
                                    std::span<const uint8_t, 32> box_random, std::span<const uint8_t> ek,
                                    std::span<const uint8_t> ct);

}  // namespace maker_uplink::core
