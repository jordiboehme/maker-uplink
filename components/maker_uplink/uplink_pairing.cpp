#include "uplink_pairing.h"

#include <sodium.h>

#include <algorithm>

#include "uplink_kem.h"
#include "uplink_messages.h"

namespace maker_uplink::core {

namespace {

// A Random that gives zero or a taken key_id this often is broken.
constexpr int kKeyIdTries = 16;

std::string to_base64(std::span<const uint8_t> bin) {
  std::string out(sodium_base64_encoded_len(bin.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
  sodium_bin2base64(out.data(), out.size(), bin.data(), bin.size(), sodium_base64_VARIANT_ORIGINAL);
  out.pop_back();  // the terminating zero
  return out;
}

std::string to_hex(std::span<const uint8_t> bin) {
  std::string out(bin.size() * 2 + 1, '\0');
  sodium_bin2hex(out.data(), out.size(), bin.data(), bin.size());
  out.pop_back();
  return out;
}

bool usable_key_id(const std::array<uint8_t, 16> &id, const std::vector<StoredKey> &keys) {
  if (std::all_of(id.begin(), id.end(), [](uint8_t b) { return b == 0; })) return false;
  return std::none_of(keys.begin(), keys.end(), [&](const StoredKey &k) { return k.key_id == id; });
}

}  // namespace

bool read_ek(std::string_view b64, std::vector<uint8_t> &ek) {
  ek.assign(kKemEkBytes, 0);
  size_t len = 0;
  const char *end = nullptr;
  if (sodium_base642bin(ek.data(), ek.size(), b64.data(), b64.size(), nullptr, &len, &end,
                        sodium_base64_VARIANT_ORIGINAL) != 0 ||
      end != b64.data() + b64.size() || len != kKemEkBytes || !kem_check_ek(ek)) {
    ek.clear();
    return false;
  }
  return true;
}

std::optional<Pairing::Pending> Pairing::expire(uint64_t now_ms) {
  if (!until_ms_ || now_ms < *until_ms_) return std::nullopt;
  until_ms_.reset();
  std::optional<Pending> out = std::move(pending);
  pending.reset();
  return out;
}

bool make_key(std::span<const uint8_t, 32> h, const Pairing::Pending &pending, Random &random,
              const std::vector<StoredKey> &keys, StoredKey &key, std::string &paired_json) {
  if (std::all_of(h.begin(), h.end(), [](uint8_t b) { return b == 0; })) return false;

  // The order of the draws is fixed, so a test with a fixed Random knows
  // every value: box_random, key_id, m.
  std::array<uint8_t, 32> box_random{};
  random.fill(box_random.data(), box_random.size());
  StoredKey made;
  int tries = 0;
  do {
    random.fill(made.key_id.data(), made.key_id.size());
  } while (!usable_key_id(made.key_id, keys) && ++tries < kKeyIdTries);
  std::array<uint8_t, 32> m{};
  random.fill(m.data(), m.size());

  std::vector<uint8_t> ct;
  std::array<uint8_t, 32> ss{};
  bool ok = usable_key_id(made.key_id, keys) && kem_encaps(pending.ek, m, ct, ss);
  if (ok) {
    made.key = pairing_key(h, ss, box_random, pending.ek, ct);
    made.app_name = pending.app_name;
    paired_json = encode_paired(to_hex(made.key_id), to_base64(box_random), to_base64(ct));
    key = made;
  }
  sodium_memzero(m.data(), m.size());
  sodium_memzero(ss.data(), ss.size());
  sodium_memzero(box_random.data(), box_random.size());
  sodium_memzero(made.key.data(), made.key.size());
  return ok;
}

}  // namespace maker_uplink::core
