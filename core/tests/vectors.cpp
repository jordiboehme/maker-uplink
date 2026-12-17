#include "vectors.h"

#include <doctest/doctest.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace uplink_test {

JsonDocument load_vector(const char *name) {
  const std::string path = std::string(UPLINK_REPO_ROOT) + "/docs/vectors/" + name;
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::abort();
  }
  std::stringstream ss;
  ss << in.rdbuf();
  return parse_json(ss.str());
}

JsonDocument parse_json(const std::string &text) {
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, text);
  REQUIRE_MESSAGE(!err, "not JSON: " << text);
  return doc;
}

static int nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

std::vector<uint8_t> hex_decode(const std::string &hex) {
  REQUIRE(hex.size() % 2 == 0);
  std::vector<uint8_t> out;
  for (size_t i = 0; i < hex.size(); i += 2) {
    const int hi = nibble(hex[i]);
    const int lo = nibble(hex[i + 1]);
    REQUIRE(hi >= 0);
    REQUIRE(lo >= 0);
    out.push_back(static_cast<uint8_t>(hi * 16 + lo));
  }
  return out;
}

std::string hex_encode(const uint8_t *data, size_t len) {
  static const char *kDigits = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < len; i++) {
    out += kDigits[data[i] >> 4];
    out += kDigits[data[i] & 15];
  }
  return out;
}

bool json_equal(JsonVariantConst a, JsonVariantConst b) {
  if (a.is<JsonObjectConst>() || b.is<JsonObjectConst>()) {
    if (!a.is<JsonObjectConst>() || !b.is<JsonObjectConst>()) return false;
    JsonObjectConst oa = a.as<JsonObjectConst>();
    JsonObjectConst ob = b.as<JsonObjectConst>();
    if (oa.size() != ob.size()) return false;
    for (JsonPairConst kv : oa) {
      bool found = false;
      for (JsonPairConst other : ob) {
        if (std::string(other.key().c_str()) != kv.key().c_str()) continue;
        found = json_equal(kv.value(), other.value());
        break;
      }
      if (!found) return false;
    }
    return true;
  }
  if (a.is<JsonArrayConst>() || b.is<JsonArrayConst>()) {
    if (!a.is<JsonArrayConst>() || !b.is<JsonArrayConst>()) return false;
    JsonArrayConst aa = a.as<JsonArrayConst>();
    JsonArrayConst ab = b.as<JsonArrayConst>();
    if (aa.size() != ab.size()) return false;
    for (size_t i = 0; i < aa.size(); i++) {
      if (!json_equal(aa[i], ab[i])) return false;
    }
    return true;
  }
  if (a.isNull() || b.isNull()) return a.isNull() && b.isNull();
  if (a.is<bool>() || b.is<bool>()) return a.is<bool>() && b.is<bool>() && a.as<bool>() == b.as<bool>();
  if (a.is<const char *>() || b.is<const char *>()) {
    return a.is<const char *>() && b.is<const char *>() && std::string(a.as<const char *>()) == b.as<const char *>();
  }
  if (a.is<uint64_t>() && b.is<uint64_t>()) return a.as<uint64_t>() == b.as<uint64_t>();
  return false;  // the protocol has no other kinds of value
}

}  // namespace uplink_test
