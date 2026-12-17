#include <doctest/doctest.h>

#include <algorithm>
#include <vector>

#include "uplink_wire.h"
#include "vectors.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_CASE("intro vectors parse and encode as the vector says") {
  JsonDocument doc = load_vector("intro.json");
  REQUIRE(doc.as<JsonArray>().size() > 0);
  for (JsonObject c : doc.as<JsonArray>()) {
    const std::string name = c["name"].as<std::string>();
    CAPTURE(name);
    const std::vector<uint8_t> app = hex_decode(c["app_bytes_hex"].as<std::string>());
    const IntroResult r = parse_app_intro(app);
    REQUIRE(r.status == IntroResult::Status::Ok);
    CHECK(r.consumed == app.size());
    JsonArray versions = c["app_versions"].as<JsonArray>();
    REQUIRE(r.version_count == versions.size());
    for (size_t i = 0; i < versions.size(); i++) CHECK(r.versions[i] == versions[i].as<uint8_t>());
    const std::vector<uint8_t> key_id = hex_decode(c["key_id_hex"].as<std::string>());
    CHECK(std::equal(key_id.begin(), key_id.end(), r.key_id.begin()));

    const std::vector<uint8_t> box = encode_box_intro(c["box_status"].as<uint8_t>(), c["box_version"].as<uint8_t>());
    CHECK(hex_encode(box.data(), box.size()) == c["box_bytes_hex"].as<std::string>());
  }
}

TEST_CASE("intro_invalid_cases_are_refused") {
  const std::vector<std::vector<uint8_t>> bad = {
      // magic not MKUP
      {'M', 'K', 'U', 'Q', 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      // n = 0
      {'M', 'K', 'U', 'P', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      // n = 9
      {'M', 'K', 'U', 'P', 9, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      // versions [1,1]
      {'M', 'K', 'U', 'P', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      // versions [2,1]
      {'M', 'K', 'U', 'P', 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
  };
  for (const auto &bytes : bad) {
    CHECK(parse_app_intro(bytes).status == IntroResult::Status::Invalid);
  }
  // Wrong magic is seen before the rest arrives.
  const uint8_t head[] = {'X'};
  CHECK(parse_app_intro(head).status == IntroResult::Status::Invalid);
}

TEST_CASE("intro_split_over_three_pushes_waits") {
  const std::vector<uint8_t> full = hex_decode("4d4b55500101101112131415161718191a1b1c1d1e1f");
  std::vector<uint8_t> seen;
  size_t cut1 = 3, cut2 = 10;
  seen.assign(full.begin(), full.begin() + cut1);
  CHECK(parse_app_intro(seen).status == IntroResult::Status::NeedMore);
  seen.assign(full.begin(), full.begin() + cut2);
  CHECK(parse_app_intro(seen).status == IntroResult::Status::NeedMore);
  seen.assign(full.begin(), full.end() - 1);
  CHECK(parse_app_intro(seen).status == IntroResult::Status::NeedMore);
  seen = full;
  CHECK(parse_app_intro(seen).status == IntroResult::Status::Ok);
  CHECK(parse_app_intro({}).status == IntroResult::Status::NeedMore);
}

TEST_CASE("intro_reports_how_many_bytes_it_used") {
  std::vector<uint8_t> bytes = hex_decode("4d4b55500101101112131415161718191a1b1c1d1e1f");
  const size_t intro = bytes.size();
  bytes.push_back(0x00);
  bytes.push_back(0x05);
  const IntroResult r = parse_app_intro(bytes);
  REQUIRE(r.status == IntroResult::Status::Ok);
  CHECK(r.consumed == intro);
}

TEST_CASE("frame vectors round-trip") {
  JsonDocument doc = load_vector("frames.json");
  JsonArray frames = doc["frames"].as<JsonArray>();
  REQUIRE(frames.size() > 0);
  for (JsonObject f : frames) {
    CAPTURE(f["name"].as<std::string>());
    const std::vector<uint8_t> payload = hex_decode(f["payload_hex"].as<std::string>());
    const std::vector<uint8_t> plain = hex_decode(f["plaintext_hex"].as<std::string>());
    REQUIRE(!plain.empty());
    CHECK(plain[0] == f["kind"].as<uint8_t>());
    CHECK(std::equal(plain.begin() + 1, plain.end(), payload.begin(), payload.end()));

    std::vector<uint8_t> wire(plain.size() + 2);
    REQUIRE(encode_frame(plain, wire.data(), wire.size()) == wire.size());
    CHECK(wire[0] == (plain.size() >> 8));
    CHECK(wire[1] == (plain.size() & 0xff));

    FrameReader reader;
    const FrameResult r = reader.push(wire);
    REQUIRE(r.complete);
    CHECK(r.consumed == wire.size());
    CHECK(std::equal(r.frame.begin(), r.frame.end(), plain.begin(), plain.end()));
  }
}

TEST_CASE("frame_reader_handles_one_byte_at_a_time") {
  const std::vector<uint8_t> a = {1, 2, 3};
  const std::vector<uint8_t> b = {9};
  std::vector<uint8_t> wire(5 + 3);
  size_t n = encode_frame(a, wire.data(), wire.size());
  n += encode_frame(b, wire.data() + n, wire.size() - n);
  REQUIRE(n == wire.size());

  FrameReader reader;
  std::vector<std::vector<uint8_t>> got;
  for (size_t i = 0; i < wire.size(); i++) {
    const FrameResult r = reader.push(std::span<const uint8_t>(&wire[i], 1));
    CHECK(r.consumed == 1);
    if (r.complete) got.emplace_back(r.frame.begin(), r.frame.end());
  }
  REQUIRE(got.size() == 2);
  CHECK(got[0] == a);
  CHECK(got[1] == b);
}

TEST_CASE("frame_reader_returns_one_frame_per_push_and_consumes_only_that") {
  const std::vector<uint8_t> a = {1, 2};
  const std::vector<uint8_t> b = {3};
  std::vector<uint8_t> wire(4 + 3);
  size_t n = encode_frame(a, wire.data(), wire.size());
  n += encode_frame(b, wire.data() + n, wire.size() - n);
  FrameReader reader;
  std::span<const uint8_t> rest(wire);
  const FrameResult r1 = reader.push(rest);
  REQUIRE(r1.complete);
  CHECK(r1.consumed == 4);
  rest = rest.subspan(r1.consumed);
  const FrameResult r2 = reader.push(rest);
  REQUIRE(r2.complete);
  CHECK(r2.consumed == 3);
  CHECK(r2.frame.size() == 1);
}

TEST_CASE("frame_length_zero_gives_an_empty_frame") {
  const uint8_t wire[] = {0, 0};
  FrameReader reader;
  const FrameResult r = reader.push(wire);
  CHECK(r.complete);
  CHECK(r.consumed == 2);
  CHECK(r.frame.empty());
}

TEST_CASE("frame_of_65535_bytes_fits_and_encode_refuses_more") {
  std::vector<uint8_t> payload(65535);
  for (size_t i = 0; i < payload.size(); i++) payload[i] = static_cast<uint8_t>(i * 7);
  std::vector<uint8_t> wire(65537);
  REQUIRE(encode_frame(payload, wire.data(), wire.size()) == 65537);
  FrameReader reader;
  const FrameResult r = reader.push(wire);
  REQUIRE(r.complete);
  CHECK(std::equal(r.frame.begin(), r.frame.end(), payload.begin(), payload.end()));

  std::vector<uint8_t> too_big(65536);
  std::vector<uint8_t> out(65538);
  CHECK(encode_frame(too_big, out.data(), out.size()) == 0);
  uint8_t small[3];
  CHECK(encode_frame(std::vector<uint8_t>{1, 2}, small, sizeof small) == 0);
}
