// Hostile bytes on port 6060. Built with ASan and UBSan, a crash, a leak or an
// allocation from a number in a message (2^63 bytes cannot be allocated) ends
// the run.
#include <doctest/doctest.h>

#include <cstring>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "harness.h"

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
  TestBox box;
  box.core().on_machine_connected({1, 2, "Plotter"}, box.now());
  auto app = std::make_unique<TestApp>(box, test_key(1));
  size_t reached = 0;     // frames sent on an open connection
  size_t answers = 0;
  size_t reconnects = 0;
  bool all_well_formed = true;
  bool garbled = false;

  for (int i = 0; i < 20000; i++) {
    if (!app->open()) {
      app = std::make_unique<TestApp>(box, test_key(1 + gen.below(3)));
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
    if (box.core().snapshot().connections > 4) FAIL("more than 4 connections");
  }
  CHECK(all_well_formed);
  CHECK(!garbled);
  MESSAGE("frames: " << reached << ", answers: " << answers << ", reconnects: " << reconnects);
  CHECK(answers > 4000);
  CHECK(reconnects > 100);
  app->disconnect();
  CHECK(box.core().snapshot().connections == 0);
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

TEST_SUITE_END();
