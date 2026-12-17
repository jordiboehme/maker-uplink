// Hostile bytes on port 6060. Built with ASan and UBSan, a crash, a leak or an
// allocation from a number in a message (2^63 bytes cannot be allocated) ends
// the run.
#include <doctest/doctest.h>

#include <mlkem_native.h>
#include <sodium.h>

#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "harness.h"
#include "uplink_noise.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("hostile");

namespace {

const char *const kCodes[] = {"bad_request", "unknown_type", "state",       "busy",   "not_holder", "chunk_check",
                              "run_check",   "kind",         "unknown_run", "update", "kem"};

bool well_formed_answer(const JsonDocument &a) {
  if (!a["req"].is<uint32_t>()) return false;
  if (a["type"] == "ok") return true;
  if (a["type"] != "error" || !a["message"].is<const char *>() || !a["code"].is<const char *>()) return false;
  for (const char *code : kCodes) {
    if (a["code"] == code) return true;
  }
  return false;
}

class Gen {
 public:
  explicit Gen(uint64_t seed) : rng_(seed) {}

  uint64_t next() { return rng_(); }
  uint64_t below(uint64_t n) { return rng_() % n; }

  std::vector<uint8_t> bytes(size_t n) {
    std::vector<uint8_t> out(n);
    for (uint8_t &b : out) b = static_cast<uint8_t>(rng_());
    return out;
  }

  std::string text() {
    const size_t pick = below(20);
    size_t len = below(12);
    if (pick == 0) len = 200 + below(200);  // around the 256-byte text limit
    std::string out;
    for (size_t i = 0; i < len; i++) out += static_cast<char>('a' + below(26));
    if (pick == 1) out.insert(below(out.size() + 1), "\\u0000");  // an embedded NUL
    if (pick == 2) out += "\\u00e9\\ud83d\\ude00";               // escapes and a surrogate pair
    return '"' + out + '"';
  }

  std::string number() {
    switch (below(8)) {
      case 0: return std::to_string(rng_());                  // up to 2^64 - 1
      case 1: return "18446744073709551615";
      case 2: return "18446744073709551616";                  // 2^64
      case 3: return "-" + std::to_string(below(1000000));
      case 4: return std::to_string(below(1000)) + ".5";
      case 5: return "1e300";
      case 6: return "9223372036854775808";                   // 2^63
      default: return std::to_string(below(70000));
    }
  }

  std::string value(int depth) {
    switch (below(depth > 2 ? 5 : 7)) {
      case 0: return text();
      case 1: return number();
      case 2: return below(2) ? "true" : "false";
      case 3: return "null";
      case 4: return text();
      case 5: {
        std::string out = "[";
        for (size_t i = 0, n = below(4); i < n; i++) out += (i ? "," : "") + value(depth + 1);
        return out + "]";
      }
      default: {
        std::string out = "{";
        for (size_t i = 0, n = below(4); i < n; i++) out += (i ? "," : "") + text() + ":" + value(depth + 1);
        return out + "}";
      }
    }
  }

  // A JSON object with the protocol's field names and random values.
  std::string request() {
    static const char *const kTypes[] = {"state",  "pair",  "unpair",  "hold",       "release",
                                         "upload", "chunk", "start",   "pause",      "resume",
                                         "stop",   "waiting", "update", "reset_done", "machine_stopped",
                                         "nope",   ""};
    static const char *const kFields[] = {"run_id",   "app_name", "kem",   "ek",     "job_id",    "job_name",
                                          "holder_id", "holder_name", "take_over", "name", "kind", "size",
                                          "sha256",   "chunks",   "index", "wait_id", "job",      "step",
                                          "actions",  "action",   "extra"};
    std::string out = "{";
    bool first = true;
    auto add = [&](const std::string &key, const std::string &v) {
      out += (first ? "\"" : ",\"") + key + "\":" + v;
      first = false;
    };
    if (below(10) != 0) add("type", below(8) ? std::string("\"") + kTypes[below(std::size(kTypes))] + "\"" : value(0));
    if (below(10) != 0) add("req", below(5) ? std::to_string(below(5000)) : number());
    if (below(3) == 0) {
      // A chunk: packed_size small most of the time, so the stream stays in
      // step and more frames reach the dispatch.
      add("packed_size", below(4) ? std::to_string(below(3)) : number());
    }
    for (size_t i = 0, n = below(6); i < n; i++) add(kFields[below(std::size(kFields))], value(0));
    return out + "}";
  }

 private:
  std::mt19937_64 rng_;
};

}  // namespace

TEST_CASE("seeded_random_frames_never_crash") {
  Gen gen(0x6060'2026'1216ull);
  // `unpair` removes keys. When none is left, a new box with 3 keys comes.
  auto box = std::make_unique<TestBox>();
  box->core().on_machine_connected({1, 2, "Plotter"}, box->now());
  auto app = std::make_unique<TestApp>(*box, test_key(1));
  size_t reached = 0;     // frames sent on an open connection
  size_t answers = 0;
  size_t reconnects = 0;
  bool all_well_formed = true;
  bool garbled = false;

  for (int i = 0; i < 20000; i++) {
    if (!app->open()) {
      app.reset();
      if (box->store.data.keys.empty()) {
        box = std::make_unique<TestBox>();
        box->core().on_machine_connected({1, 2, "Plotter"}, box->now());
      }
      const std::vector<StoredKey> &keys = box->store.data.keys;
      app = std::make_unique<TestApp>(*box, keys[gen.below(keys.size())]);
      REQUIRE(app->open());
      reconnects++;
    }
    reached++;
    const uint64_t pick = gen.below(100);
    if (pick < 45) {
      app->send_json(gen.request());
    } else if (pick < 55) {
      const std::vector<uint8_t> junk = gen.bytes(gen.below(64));
      app->send_plain(0x01, junk);
    } else if (pick < 70) {
      const size_t len = gen.below(10) == 0 ? 65518 : gen.below(300);
      app->send_plain(0x02, gen.bytes(len));
    } else if (pick < 80) {
      app->send_plain(static_cast<uint8_t>(gen.next()), gen.bytes(gen.below(40)));
    } else if (pick < 85) {
      app->send_plaintext({});
    } else if (pick < 95) {
      app->send_frame(gen.bytes(gen.below(100)));  // not encrypted
    } else if (pick < 97) {
      // A broken length: the frame reader may wait for up to 64 KiB, and the
      // frames after it are read as part of that frame.
      app->send_raw(gen.bytes(1 + gen.below(80)));
    } else {
      app->send_raw({});
    }
    for (const JsonDocument &a : app->answers()) {
      answers++;
      if (!well_formed_answer(a)) {
        all_well_formed = false;
        MESSAGE(a.as<std::string>());
      }
    }
    app->pushes();
    garbled = garbled || app->garbled();
    if (box->core().snapshot().connections > 4) FAIL("more than 4 connections");
  }
  CHECK(all_well_formed);
  CHECK(!garbled);
  MESSAGE("frames: " << reached << ", answers: " << answers << ", reconnects: " << reconnects);
  CHECK(answers > 4000);
  CHECK(reconnects > 100);
  app->disconnect();
  CHECK(box->core().snapshot().connections == 0);
}

TEST_CASE("packed_size_2_pow_63_reads_no_memory") {
  for (const char *packed : {"9223372036854775808", "18446744073709551615"}) {
    CAPTURE(packed);
    TestBox box;
    TestApp app(box, test_key(1));
    app.send_json(std::string(R"({"type":"chunk","req":1,"run_id":"r","index":0,"size":9,"sha256":"aa","packed_size":)") +
                  packed + "}");
    // The box now waits for 2^63 / 65518 data frames. It allocated nothing for
    // them: under ASan an allocation of that size fails the run.
    for (int i = 0; i < 3; i++) app.send_plain(0x02, std::vector<uint8_t>(65518, 9));
    CHECK(app.answers().empty());
    CHECK(!app.closed());
    app.send_json(R"({"type":"state","req":2})");
    CHECK(app.answers().empty());
    CHECK(app.closed());
  }
}

TEST_CASE("json_frame_over_65519_closes") {
  // A transport frame is at most 65535 bytes with the 16-byte tag, so the
  // largest plaintext is 65519 bytes: the kind byte and 65518 bytes of JSON.
  // A longer plaintext does not fit in a frame at all. This checks both sides
  // of that edge.
  TestBox box;
  TestApp app(box, test_key(1));
  const std::string head = R"({"type":"state","req":7,"pad":")";
  const std::string tail = R"("})";
  const std::string json = head + std::string(65518 - head.size() - tail.size(), 'p') + tail;
  REQUIRE(json.size() == 65518);
  app.send_json(json);
  std::vector<JsonDocument> answers = app.answers();
  REQUIRE(answers.size() == 1);
  CHECK(answers[0]["type"] == "ok");
  CHECK(answers[0]["req"] == 7);

  // The largest frame (65535 bytes), not made with the session key: closed.
  app.send_frame(std::vector<uint8_t>(65535, 0x41));
  CHECK(app.answers().empty());
  CHECK(app.closed());
}

TEST_CASE("deep_or_huge_json_closes_and_stays_bounded") {
  TestBox box;
  {
    TestApp app(box, test_key(1));
    // Nested deeper than 10.
    app.send_json(R"({"type":"state","req":1,"run_id":[[[[[[[[[[[1]]]]]]]]]]]})");
    CHECK(app.closed());
  }
  {
    // A known field with a huge array: more than the reading memory.
    TestApp app(box, test_key(1));
    std::string json = R"({"type":"waiting","req":1,"job":"j","step":"s","actions":[)";
    while (json.size() < 65000) json += "0,";
    json += "0]}";
    app.send_json(json);
    CHECK(app.closed());
  }
  {
    // Unknown fields cost nothing, however big.
    TestApp app(box, test_key(1));
    std::string json = R"({"type":"state","req":1,"junk":[)";
    while (json.size() < 65000) json += "0,";
    json += "0]}";
    app.send_json(json);
    std::vector<JsonDocument> answers = app.answers();
    REQUIRE(answers.size() == 1);
    CHECK(answers[0]["type"] == "ok");
  }
}

TEST_CASE("embedded_nul_in_ids_is_bad_request") {
  TestBox box;
  TestApp app(box, test_key(1));
  const JsonDocument a = app.request(R"({"type":"hold","job_id":"j\u0000x","job_name":"J","holder_id":"h",)"
                                     R"("holder_name":"H"})");
  CHECK(a["code"] == "bad_request");
  const JsonDocument b = app.request(R"({"type":"hold","job_id":"j","job_name":"J","holder_id":"h\u0000",)"
                                     R"("holder_name":"H"})");
  CHECK(b["code"] == "bad_request");
  CHECK(box.store.saves == 0);
}

// What anyone can reach without a key -------------------------------------------

namespace {

std::vector<uint8_t> drain(TestBox &box, ConnId id) {
  std::vector<uint8_t> out;
  uint8_t buf[4096];
  for (size_t n; (n = box.core().take_output(id, buf, sizeof(buf))) > 0;) out.insert(out.end(), buf, buf + n);
  return out;
}

std::string base64(std::span<const uint8_t> bin) {
  std::string out(sodium_base64_encoded_len(bin.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
  sodium_bin2base64(out.data(), out.size(), bin.data(), bin.size(), sodium_base64_VARIANT_ORIGINAL);
  out.pop_back();
  return out;
}

// The intro of a pairing app: version 1, key id zero.
std::vector<uint8_t> pairing_intro() {
  std::vector<uint8_t> intro = {'M', 'K', 'U', 'P', 1, 1};
  intro.resize(intro.size() + 16, 0);
  return intro;
}

}  // namespace

TEST_CASE("seeded_random_intro_bytes_never_crash") {
  Gen gen(0x1a7e'0000'2026ull);
  TestBox box;
  size_t answered = 0;
  size_t accepted = 0;
  for (int i = 0; i < 5000; i++) {
    if (gen.below(40) == 0) box.core().on_press(Press::Long, box.now());
    if (gen.below(200) == 0) box.advance(gen.below(200000));  // the window may run out
    auto app = TestApp::bare(box);
    std::vector<uint8_t> intro;
    switch (gen.below(4)) {
      case 0: intro = gen.bytes(gen.below(40)); break;
      case 1: {
        intro = {'M', 'K', 'U', 'P'};
        const std::vector<uint8_t> rest = gen.bytes(gen.below(30));
        intro.insert(intro.end(), rest.begin(), rest.end());
        break;
      }
      default: {
        // A header that looks right: n and versions near the limits, a key id
        // that is zero, known or random.
        const uint8_t n = static_cast<uint8_t>(gen.below(10));
        intro = {'M', 'K', 'U', 'P', n};
        for (uint8_t v = 0; v < n; v++) intro.push_back(static_cast<uint8_t>(gen.below(3) == 0 ? gen.next() : v + 1));
        std::array<uint8_t, 16> id{};
        const uint64_t which = gen.below(3);
        if (which == 1) id = test_key(static_cast<uint8_t>(1 + gen.below(4))).key_id;
        if (which == 2) {
          const std::vector<uint8_t> r = gen.bytes(16);
          std::copy(r.begin(), r.end(), id.begin());
        }
        intro.insert(intro.end(), id.begin(), id.end());
        const std::vector<uint8_t> extra = gen.bytes(gen.below(3) == 0 ? gen.below(60) : 0);
        intro.insert(intro.end(), extra.begin(), extra.end());
        break;
      }
    }
    // In one piece or in two.
    const size_t cut = intro.empty() ? 0 : gen.below(intro.size() + 1);
    box.core().on_bytes(app->id(), std::span<const uint8_t>(intro).first(cut), box.now());
    box.core().on_bytes(app->id(), std::span<const uint8_t>(intro).subspan(cut), box.now());

    const std::vector<uint8_t> out = drain(box, app->id());
    if (!out.empty()) {
      // A box intro and nothing else: MKUP, status, version, n = 1, version 1.
      answered++;
      REQUIRE(out.size() == 8);
      CHECK(std::equal(out.begin(), out.begin() + 4, "MKUP"));
      CHECK(out[4] <= 4);
      CHECK(out[5] == (out[4] == 0 ? 1 : 0));
      CHECK(out[6] == 1);
      CHECK(out[7] == 1);
      if (out[4] == 0) accepted++;
      if (out[4] != 0) CHECK(box.core().wants_close(app->id()));
    }
    if (box.core().snapshot().connections > 4) FAIL("more than 4 connections");
    app->disconnect();
  }
  MESSAGE("intros answered: " << answered << ", accepted: " << accepted);
  CHECK(answered > 500);
  CHECK(accepted > 100);
  CHECK(box.core().snapshot().connections == 0);
}

TEST_CASE("seeded_random_first_handshake_message_on_pairing_connection") {
  Gen gen(0x4a5d'5ae0'2026ull);
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  const std::vector<uint8_t> intro = pairing_intro();
  size_t closed = 0;
  for (int i = 0; i < 3000; i++) {
    auto app = TestApp::bare(box);
    box.core().on_bytes(app->id(), intro, box.now());
    std::vector<uint8_t> message;
    bool whole_frame = true;
    switch (gen.below(4)) {
      case 0: message = gen.bytes(48); break;  // the size of a real one
      case 1: message = gen.bytes(gen.below(200)); break;
      case 2: {
        // A real ephemeral key with a random tag.
        message = gen.bytes(48);
        std::vector<uint8_t> priv = gen.bytes(32);
        crypto_scalarmult_base(message.data(), priv.data());
        break;
      }
      default: whole_frame = false; break;
    }
    if (whole_frame) {
      const uint8_t head[2] = {static_cast<uint8_t>(message.size() >> 8), static_cast<uint8_t>(message.size())};
      box.core().on_bytes(app->id(), head, box.now());
      box.core().on_bytes(app->id(), message, box.now());
    } else {
      box.core().on_bytes(app->id(), gen.bytes(1 + gen.below(100)), box.now());
    }
    // The box intro (status 0), and no answer to a broken handshake.
    const std::vector<uint8_t> out = drain(box, app->id());
    REQUIRE(out.size() == 8);
    CHECK(out[4] == 0);
    if (whole_frame) CHECK(box.core().wants_close(app->id()));
    if (box.core().wants_close(app->id())) closed++;
    app->disconnect();
  }
  MESSAGE("handshakes closed: " << closed);
  CHECK(closed > 2000);
  // Still one pairing connection at a time, and a real one works.
  auto real = TestApp::pairing(box);
  CHECK(real->open());
}

TEST_CASE("seeded_random_pair_requests_during_open_window") {
  Gen gen(0x9a12'0000'2026ull);
  TestBox box({});
  // Real keys, made once: a valid pair needs one.
  std::vector<std::string> good;
  for (uint8_t n = 1; n <= 3; n++) {
    std::vector<uint8_t> ek(MLKEM1024_PUBLICKEYBYTES), dk(MLKEM1024_SECRETKEYBYTES);
    const std::vector<uint8_t> seed(64, n);
    REQUIRE(uplink_mlkem_keypair_derand(ek.data(), dk.data(), seed.data()) == 0);
    good.push_back(base64(ek));
    if (n == 1) {
      ek[0] = 0x01;  // the first coefficient is q: fails the FIPS 203 check
      ek[1] = static_cast<uint8_t>((ek[1] & 0xf0) | 0x0d);
      good.push_back(base64(ek));  // the last entry is the bad one
    }
  }
  const std::string bad_coefficient = good[1];
  good.erase(good.begin() + 1);

  auto random_chars = [&](size_t n) {
    static const char kChars[] = "ABCxyz019+/=-_ .,:;!?*#~";
    std::string out;
    for (size_t i = 0; i < n; i++) out += kChars[gen.below(sizeof(kChars) - 1)];
    return out;
  };

  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  std::map<std::string, size_t> seen;
  bool all_well_formed = true;
  bool garbled = false;
  for (int i = 0; i < 3000; i++) {
    if (!app->open()) {
      garbled = garbled || app->garbled();
      app.reset();
      if (!box.core().snapshot().pairing_open) box.core().on_press(Press::Long, box.now());
      app = TestApp::pairing(box);
      REQUIRE(app->open());
      seen["reconnect"]++;
    }
    const uint64_t pick = gen.below(100);
    if (pick < 70) {
      std::string json = R"({"type":"pair","req":)" + std::to_string(1 + gen.below(5000));
      switch (gen.below(7)) {
        case 0: case 1: case 2: json += R"(,"kem":"ML-KEM-1024")"; break;
        case 3: json += R"(,"kem":"ML-KEM-768")"; break;
        case 4: json += ",\"kem\":" + gen.text(); break;
        case 5: json += ",\"kem\":" + gen.number(); break;
        default: break;  // missing
      }
      switch (gen.below(9)) {
        case 0: case 1: case 2: json += ",\"ek\":\"" + good[gen.below(good.size())] + "\""; break;
        case 3: json += ",\"ek\":\"" + bad_coefficient + "\""; break;
        case 4: json += ",\"ek\":\"" + base64(gen.bytes(gen.below(6144))) + "\""; break;
        case 5: json += ",\"ek\":\"" + random_chars(gen.below(8192)) + "\""; break;
        case 6: json += ",\"ek\":\"" + good[0] + random_chars(1 + gen.below(8)) + "\""; break;
        case 7: json += ",\"ek\":" + gen.number(); break;
        default: break;  // missing
      }
      switch (gen.below(5)) {
        case 0: case 1: json += ",\"app_name\":" + gen.text(); break;
        case 2: json += ",\"app_name\":\"" + std::string(200 + gen.below(120), 'n') + "\""; break;
        case 3: json += ",\"app_name\":" + gen.value(0); break;
        default: break;  // missing
      }
      app->send_json(json + "}");
    } else if (pick < 80) {
      box.core().on_press(Press::Short, box.now());
    } else if (pick < 84) {
      box.core().on_press(Press::Long, box.now());
    } else if (pick < 85) {
      box.core().on_press(Press::Wipe, box.now());
    } else if (pick < 90) {
      box.advance(gen.below(3) == 0 ? gen.below(130000) : gen.below(5000));
    } else {
      app->send_json(R"({"type":"state","req":1})");
    }
    for (const JsonDocument &a : app->answers()) {
      if (!well_formed_answer(a)) {
        all_well_formed = false;
        MESSAGE(a.as<std::string>());
      }
      seen[a["type"] == "ok" ? "ok" : a["code"].as<std::string>()]++;
    }
    for (const JsonDocument &push : app->pushes()) {
      const std::string type = push["type"].as<std::string>();
      seen[type]++;
      if (type == "paired") {
        CHECK(push["key_id"].as<std::string>().size() == 32);
        CHECK(push["ct"].as<std::string>().size() == 2092);  // base64 of 1568 bytes
      } else if (type == "pair_failed") {
        const std::string reason = push["reason"].as<std::string>();
        CHECK((reason == "timeout" || reason == "full" || reason == "closed"));
        seen["pair_failed " + reason]++;
      } else {
        CHECK((type == "state" || type == "pair_wait"));
      }
    }
    garbled = garbled || app->garbled();
    if (box.store.data.keys.size() > Persisted::kMaxKeys) FAIL("more than 8 keys");
  }
  for (const auto &[what, count] : seen) MESSAGE(what << ": " << count);
  CHECK(all_well_formed);
  CHECK(!garbled);
  CHECK(seen["paired"] > 20);
  CHECK(seen["kem"] > 300);
  CHECK(seen["pair_failed full"] > 0);
  CHECK(box.store.data.keys.size() == box.core().snapshot().key_count);
}

TEST_SUITE_END();
