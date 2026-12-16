// Loads the protocol vectors from docs/vectors/ (shared with the Rust client).
#pragma once

#include <ArduinoJson.h>

#include <cstdint>
#include <string>
#include <vector>

namespace uplink_test {

// Reads docs/vectors/<name>. Aborts the test run when the file is missing.
JsonDocument load_vector(const char *name);

std::vector<uint8_t> hex_decode(const std::string &hex);
std::string hex_encode(const uint8_t *data, size_t len);

// Equality of two JSON values, object keys in any order.
bool json_equal(JsonVariantConst a, JsonVariantConst b);

// Parse text into a document (the test fails when it is not JSON).
JsonDocument parse_json(const std::string &text);

}  // namespace uplink_test
