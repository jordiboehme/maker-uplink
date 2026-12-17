#include <doctest/doctest.h>

#include <sodium.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "noise_initiator.h"
#include "uplink_noise.h"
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

std::string hex(const std::vector<uint8_t> &v) { return hex_encode(v.data(), v.size()); }

JsonObject first_case() {
  static JsonDocument doc = load_vector("handshake.json");
  return doc["cases"][0].as<JsonObject>();
}

}  // namespace

TEST_CASE("handshake_vector_responder") {
  JsonDocument doc = load_vector("handshake.json");
  JsonArray cases = doc["cases"].as<JsonArray>();
  REQUIRE(cases.size() == 2);
  for (JsonObject c : cases) {
    const std::string name = c["name"].as<std::string>();
    CAPTURE(name);
    const std::vector<uint8_t> app_intro = hex_decode(c["app_intro_hex"].as<std::string>());
    const std::vector<uint8_t> box_intro = hex_decode(c["box_intro_hex"].as<std::string>());
    const std::vector<uint8_t> pro = prologue(app_intro, box_intro);
    CHECK(hex(pro) == c["prologue_hex"].as<std::string>());

    NoiseResponder r;
    r.set_fixed_ephemeral(key32(c["resp_ephemeral_hex"].as<std::string>()));
    REQUIRE(r.start(key32(c["psk_hex"].as<std::string>()), pro));
    REQUIRE(r.read_message(hex_decode(c["msg1_hex"].as<std::string>())));
    std::vector<uint8_t> msg2;
    REQUIRE(r.write_message(msg2));
    CHECK(hex(msg2) == c["msg2_hex"].as<std::string>());
    const std::array<uint8_t, 32> h = r.handshake_hash();
    CHECK(hex_encode(h.data(), h.size()) == c["handshake_hash_hex"].as<std::string>());
    REQUIRE(r.split());

    const JsonArray transport = c["transport"].as<JsonArray>();
    for (JsonObject t : transport) {
      const std::vector<uint8_t> plain = hex_decode(t["plaintext_hex"].as<std::string>());
      const std::vector<uint8_t> cipher = hex_decode(t["ciphertext_hex"].as<std::string>());
      std::vector<uint8_t> out;
      if (t["from"].as<std::string>() == "app") {
        REQUIRE(r.decrypt(cipher, out));
        CHECK(out == plain);
      } else {
        REQUIRE(r.encrypt(plain, out));
        CHECK(out == cipher);
      }
    }
  }
}

TEST_CASE("handshake_vector_initiator") {
  // The test initiator gives the vector's msg1 too, so the Task 4 harness can trust it.
  JsonObject c = first_case();
  NoiseInitiator app;
  app.set_fixed_ephemeral(key32(c["init_ephemeral_hex"].as<std::string>()));
  REQUIRE(app.start(key32(c["psk_hex"].as<std::string>()), hex_decode(c["prologue_hex"].as<std::string>())));
  std::vector<uint8_t> msg1;
  REQUIRE(app.write_message(msg1));
  CHECK(hex(msg1) == c["msg1_hex"].as<std::string>());
  REQUIRE(app.read_message(hex_decode(c["msg2_hex"].as<std::string>())));
  const std::array<uint8_t, 32> h = app.handshake_hash();
  CHECK(hex_encode(h.data(), h.size()) == c["handshake_hash_hex"].as<std::string>());
}

TEST_CASE("random_ephemerals_agree") {
  const std::vector<uint8_t> pro = prologue(std::vector<uint8_t>{1, 2, 3}, std::vector<uint8_t>{4, 5});
  NoiseInitiator app;
  NoiseResponder box;
  REQUIRE(app.start(kPairingPsk, pro));
  REQUIRE(box.start(kPairingPsk, pro));
  std::vector<uint8_t> msg;
  REQUIRE(app.write_message(msg));
  REQUIRE(box.read_message(msg));
  REQUIRE(box.write_message(msg));
  REQUIRE(app.read_message(msg));
  CHECK(app.handshake_hash() == box.handshake_hash());
  CHECK(box.handshake_hash() != std::array<uint8_t, 32>{});
  REQUIRE(box.split());

  const std::vector<uint8_t> big(kMaxNoisePlaintext, 0x5a);
  std::vector<uint8_t> cipher;
  std::vector<uint8_t> plain;
  REQUIRE(app.encrypt(big, cipher));
  CHECK(cipher.size() == 65535);
  REQUIRE(box.decrypt(cipher, plain));
  CHECK(plain == big);
  REQUIRE(box.encrypt(std::vector<uint8_t>{0x01, '{', '}'}, cipher));
  REQUIRE(app.decrypt(cipher, plain));
  CHECK(plain == std::vector<uint8_t>{0x01, '{', '}'});

  // Too big for one Noise message.
  CHECK_FALSE(box.encrypt(std::vector<uint8_t>(kMaxNoisePlaintext + 1), cipher));
  // A changed transport message fails, and the session is over after it.
  REQUIRE(app.encrypt(std::vector<uint8_t>{1, 2, 3}, cipher));
  cipher[0] ^= 1;
  CHECK_FALSE(box.decrypt(cipher, plain));
  REQUIRE(app.encrypt(std::vector<uint8_t>{1, 2, 3}, cipher));
  CHECK_FALSE(box.decrypt(cipher, plain));
}

TEST_CASE("failure_wipes_the_handshake_hash") {
  // A dead session's h can never become a pairing key.
  JsonObject c = first_case();
  NoiseResponder r;
  r.set_fixed_ephemeral(key32(c["resp_ephemeral_hex"].as<std::string>()));
  REQUIRE(r.start(key32(c["psk_hex"].as<std::string>()), hex_decode(c["prologue_hex"].as<std::string>())));
  REQUIRE(r.read_message(hex_decode(c["msg1_hex"].as<std::string>())));
  std::vector<uint8_t> msg2;
  REQUIRE(r.write_message(msg2));
  REQUIRE(r.split());
  REQUIRE(r.handshake_hash() != std::array<uint8_t, 32>{});
  std::vector<uint8_t> out;
  CHECK_FALSE(r.decrypt(std::vector<uint8_t>(32, 0x55), out));
  CHECK(r.handshake_hash() == std::array<uint8_t, 32>{});
}

TEST_CASE("wrong_psk_fails_read") {
  JsonObject c = first_case();
  const std::vector<uint8_t> pro = hex_decode(c["prologue_hex"].as<std::string>());
  std::array<uint8_t, 32> other = key32(c["psk_hex"].as<std::string>());
  other[0] ^= 1;
  NoiseResponder r;
  REQUIRE(r.start(other, pro));
  CHECK_FALSE(r.read_message(hex_decode(c["msg1_hex"].as<std::string>())));
  std::vector<uint8_t> out;
  CHECK_FALSE(r.write_message(out));
  CHECK_FALSE(r.split());
}

TEST_CASE("wrong_prologue_fails_read") {
  JsonObject c = first_case();
  std::vector<uint8_t> pro = hex_decode(c["prologue_hex"].as<std::string>());
  pro.back() ^= 1;
  NoiseResponder r;
  REQUIRE(r.start(key32(c["psk_hex"].as<std::string>()), pro));
  CHECK_FALSE(r.read_message(hex_decode(c["msg1_hex"].as<std::string>())));
}

TEST_CASE("tampered_msg1_fails") {
  JsonObject c = first_case();
  const std::vector<uint8_t> msg1 = hex_decode(c["msg1_hex"].as<std::string>());
  for (size_t at : {size_t{0}, size_t{31}, size_t{32}, msg1.size() - 1}) {
    CAPTURE(at);
    std::vector<uint8_t> bad = msg1;
    bad[at] ^= 0x80;
    NoiseResponder r;
    REQUIRE(r.start(key32(c["psk_hex"].as<std::string>()), hex_decode(c["prologue_hex"].as<std::string>())));
    CHECK_FALSE(r.read_message(bad));
  }
  // Cut short.
  NoiseResponder r;
  REQUIRE(r.start(key32(c["psk_hex"].as<std::string>()), hex_decode(c["prologue_hex"].as<std::string>())));
  CHECK_FALSE(r.read_message(std::span<const uint8_t>(msg1).first(msg1.size() - 1)));
  // One byte too many.
  std::vector<uint8_t> longer = msg1;
  longer.push_back(0);
  NoiseResponder r2;
  REQUIRE(r2.start(key32(c["psk_hex"].as<std::string>()), hex_decode(c["prologue_hex"].as<std::string>())));
  CHECK_FALSE(r2.read_message(longer));
}

TEST_CASE("handshake_payload_is_refused") {
  // Handshake payloads are empty (protocol.md, Noise).
  const std::vector<uint8_t> pro = prologue(std::vector<uint8_t>{1}, std::vector<uint8_t>{2});
  NoiseInitiator app;
  NoiseResponder box;
  REQUIRE(app.start(kPairingPsk, pro));
  REQUIRE(box.start(kPairingPsk, pro));
  std::vector<uint8_t> msg;
  REQUIRE(app.write_message(msg, std::vector<uint8_t>{0x7b, 0x7d}));
  CHECK_FALSE(box.read_message(msg));
}

TEST_CASE("steps_out_of_order_fail") {
  JsonObject c = first_case();
  const std::array<uint8_t, 32> psk = key32(c["psk_hex"].as<std::string>());
  const std::vector<uint8_t> pro = hex_decode(c["prologue_hex"].as<std::string>());
  const std::vector<uint8_t> msg1 = hex_decode(c["msg1_hex"].as<std::string>());
  std::vector<uint8_t> out;
  {
    NoiseResponder r;  // not started
    CHECK_FALSE(r.read_message(msg1));
  }
  {
    NoiseResponder r;
    CHECK_FALSE(r.encrypt(std::vector<uint8_t>{1}, out));
  }
  {
    NoiseResponder r;
    REQUIRE(r.start(psk, pro));
    CHECK_FALSE(r.write_message(out));  // the app speaks first
    CHECK(out.empty());
    CHECK_FALSE(r.read_message(msg1));  // a failure ends the session
  }
  {
    NoiseResponder r;
    REQUIRE(r.start(psk, pro));
    CHECK_FALSE(r.start(psk, pro));  // one session per responder
  }
  {
    NoiseResponder r;
    REQUIRE(r.start(psk, pro));
    REQUIRE(r.read_message(msg1));
    CHECK_FALSE(r.split());  // the box has not answered yet
  }
}

TEST_CASE("pairing_psk_matches_sha256_of_text") {
  REQUIRE(sodium_init() >= 0);
  const char *text = "maker-uplink pairing v1";
  std::array<uint8_t, 32> digest{};
  crypto_hash_sha256(digest.data(), reinterpret_cast<const uint8_t *>(text), std::strlen(text));
  CHECK(digest == kPairingPsk);
  JsonDocument frames = load_vector("frames.json");
  CHECK(hex_encode(kPairingPsk.data(), kPairingPsk.size()) == frames["pairing_psk_hex"].as<std::string>());
}
