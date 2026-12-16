// HKDF-SHA256 (RFC 5869) with a 32-byte output. HMAC is built on libsodium's
// crypto_hash_sha256, which ESPHome's libsodium port compiles (its
// crypto_auth_hmacsha256 is not part of the port).
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace maker_uplink::core {

std::array<uint8_t, 32> hkdf_sha256_32(std::span<const uint8_t> salt, std::span<const uint8_t> ikm,
                                       std::span<const uint8_t> info);

}  // namespace maker_uplink::core
