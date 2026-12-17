// Connections: the intro, the handshake, frames, the dispatch, keepalive and
// state pushes.
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "harness.h"
#include "runs.h"
#include "uplink_session.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("session");

namespace {

std::vector<uint8_t> bytes_of(const std::string &s) { return {s.begin(), s.end()}; }

std::vector<uint8_t> intro(std::vector<uint8_t> versions, uint8_t key_byte = 1) {
  std::vector<uint8_t> out(5 + versions.size() + 16, key_byte);
  const uint8_t head[5] = {'M', 'K', 'U', 'P', static_cast<uint8_t>(versions.size())};
  std::copy(head, head + 5, out.begin());
  std::copy(versions.begin(), versions.end(), out.begin() + 5);
  return out;
}

void check_code(const JsonDocument &answer, const char *code) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "error");
  CHECK(answer["code"] == code);
  CHECK(answer["message"].is<const char *>());
}

}  // namespace

TEST_CASE("keyed_connect_gets_hello_with_limits_kems_driver_machine_state") {
  TestBox box;
  TestApp app(box, test_key(1));
  CHECK(app.intro_status() == 0);
  CHECK(app.intro_version() == 1);
  CHECK(app.box_versions() == std::vector<uint8_t>{1});
  REQUIRE(app.open());
  const JsonDocument &h = app.hello();
  CHECK(h["type"] == "hello");
  CHECK(h["protocol"] == 1);
  CHECK(h["box"]["id"] == "a1b2c3d4e5f6");
  CHECK(h["box"]["name"] == "Workshop");
  CHECK(h["box"]["firmware"] == "1.2.3");
  CHECK(h["box"]["board"] == "esp32-s3");
  CHECK(h["limits"]["slots"] == 2);
  CHECK(h["limits"]["slot_bytes"] == 2097152);
  CHECK(h["limits"]["chunk_max_bytes"] == 8388608);
  CHECK(h["kems"].size() == 1);
  CHECK(h["kems"][0] == "ML-KEM-1024");
  CHECK(h["driver"]["name"] == "test");
  CHECK(h["driver"]["framing"] == "gpgl");
  CHECK(h["machine"]["connected"] == false);
  CHECK(h["machine"]["vendor"].isNull());
  CHECK(h["machine"]["product"].isNull());
  CHECK(h["machine"]["name"].isNull());
  CHECK(h["state"]["type"] == "state");
  CHECK(h["state"]["state"] == "no_machine");
  CHECK(h["state"]["holder"].isNull());
  CHECK(h["state"]["waiting"].isNull());

  box.core().on_machine_connected({0x0b4d, 0x112f, "Cameo 2"}, box.now());
  std::vector<JsonDocument> pushes = app.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["state"] == "idle");

  TestApp second(box, test_key(2));
  REQUIRE(second.open());
  const JsonDocument &h2 = second.hello();
  CHECK(h2["machine"]["connected"] == true);
  CHECK(h2["machine"]["vendor"] == 0x0b4d);
  CHECK(h2["machine"]["product"] == 0x112f);
  CHECK(h2["machine"]["name"] == "Cameo 2");
  CHECK(h2["state"]["state"] == "idle");
  CHECK(box.core().snapshot().connections == 2);

  box.core().on_machine_disconnected(box.now());
  pushes = app.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["state"] == "no_machine");
}

TEST_CASE("hello_gives_the_slot_bytes_the_box_enforces") {
  // The slot memory is smaller than the Config's slot_bytes: the box takes
  // chunks of at most the smaller size, so hello says that one.
  TestBox box({test_key(1)}, std::nullopt, 1000, 65536);
  TestApp app(box, test_key(1));
  REQUIRE(app.open());
  CHECK(app.hello()["limits"]["slot_bytes"] == 65536);
}

TEST_CASE("unknown_key_gets_status_2_and_close") {
  TestBox box;
  TestApp app(box, test_key(9));
  CHECK(app.intro_status() == 2);
  CHECK(app.intro_version() == 0);  // 0 on every refusal (docs/vectors/intro.json)
  CHECK(app.box_versions() == std::vector<uint8_t>{1});
  CHECK(app.closed());
  CHECK(!app.garbled());
  CHECK(box.core().snapshot().connections == 0);
}

TEST_CASE("pairing_key_id_when_window_closed_gets_status_3") {
  TestBox box;
  CHECK(!box.core().snapshot().pairing_open);
  auto refused = TestApp::pairing(box);
  CHECK(refused->intro_status() == 3);
  CHECK(refused->closed());

  // The long press opens the window for 2 minutes.
  box.core().on_press(Press::Long, box.now());
  CHECK(box.core().snapshot().pairing_open);
  auto app = TestApp::pairing(box);
  CHECK(app->intro_status() == 0);
  CHECK(app->open());
  app->disconnect();

  box.advance(119999);
  CHECK(box.core().snapshot().pairing_open);
  box.advance(1);
  CHECK(!box.core().snapshot().pairing_open);
  auto late = TestApp::pairing(box);
  CHECK(late->intro_status() == 3);
}

TEST_CASE("fifth_connection_gets_status_4") {
  TestBox box({test_key(1), test_key(2), test_key(3), test_key(4), test_key(5)});
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  TestApp c(box, test_key(3));
  TestApp d(box, test_key(4));
  REQUIRE(d.open());
  CHECK(box.core().snapshot().connections == 4);
  TestApp e(box, test_key(5));
  CHECK(e.intro_status() == 4);
  CHECK(e.closed());
  // The refused one never counts.
  e.disconnect();
  CHECK(box.core().snapshot().connections == 4);
  // When one goes, a new one fits.
  b.disconnect();
  TestApp f(box, test_key(5));
  CHECK(f.intro_status() == 0);
  CHECK(f.open());
}

TEST_CASE("second_pairing_connection_gets_status_4") {
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  auto first = TestApp::pairing(box);
  REQUIRE(first->open());
  auto second = TestApp::pairing(box);
  CHECK(second->intro_status() == 4);
  first->disconnect();
  auto third = TestApp::pairing(box);
  CHECK(third->intro_status() == 0);
}

TEST_CASE("no_common_version_gets_status_1_with_list") {
  TestBox box;
  TestApp app(box, test_key(1).key_id, test_key(1).key, {2, 3});
  CHECK(app.intro_status() == 1);
  CHECK(app.intro_version() == 0);
  CHECK(app.box_versions() == std::vector<uint8_t>{1});
  CHECK(app.closed());

  // The highest common version is picked.
  TestApp both(box, test_key(1).key_id, test_key(1).key, {1, 2});
  CHECK(both.intro_status() == 0);
  CHECK(both.intro_version() == 1);
  CHECK(both.open());
}

TEST_CASE("invalid_intro_closes_without_answer") {
  TestBox box;
  std::vector<std::vector<uint8_t>> intros = {
      intro({1}),        // fixed below: wrong magic
      intro({}),         // n is 0
      intro({1, 2, 3, 4, 5, 6, 7, 8, 9}),  // n is 9
      intro({1, 1}),     // a version twice
      intro({2, 1}),     // not ascending
  };
  intros[0][0] = 'X';
  for (const std::vector<uint8_t> &bytes : intros) {
    auto app = TestApp::bare(box);
    app->send_raw(bytes);
    CHECK(app->closed());
    uint8_t buf[64];
    CHECK(box.core().take_output(app->id(), buf, sizeof(buf)) == 0);
  }
  CHECK(box.core().snapshot().connections == 0);
}

TEST_CASE("intro_may_come_byte_by_byte") {
  TestBox box;
  auto app = TestApp::bare(box);
  const std::vector<uint8_t> bytes = intro({1}, 1);
  for (uint8_t b : bytes) app->send_raw(std::span<const uint8_t>(&b, 1));
  CHECK(!app->closed());
  CHECK(box.core().snapshot().connections == 1);
  uint8_t buf[64];
  CHECK(box.core().take_output(app->id(), buf, sizeof(buf)) == 8);
  CHECK(buf[4] == 0);
}

TEST_CASE("state_answers_ok_with_state_on_keyed_and_pairing") {
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  TestApp keyed(box, test_key(1));
  auto pairing = TestApp::pairing(box);
  for (TestApp *app : {&keyed, pairing.get()}) {
    const JsonDocument answer = app->request(R"({"type":"state"})");
    CAPTURE(answer.as<std::string>());
    CHECK(answer["type"] == "ok");
    CHECK(answer["req"] == 1);
    CHECK(answer["state"]["type"] == "state");
    CHECK(answer["state"]["state"] == "no_machine");
    CHECK(answer["state"]["bytes_sent"] == 0);
    CHECK(answer["state"]["chunk_next"].isNull());
  }
}

TEST_CASE("pairing_connection_refuses_other_requests_with_bad_request") {
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  const char *requests[] = {
      R"({"type":"unpair"})",
      R"({"type":"hold","job_id":"j","job_name":"J","holder_id":"h","holder_name":"H"})",
      R"({"type":"release","job_id":"j","holder_id":"h"})",
      R"({"type":"upload","run_id":"r","name":"n","kind":"stream","size":1,"sha256":"aa","chunks":1})",
      R"({"type":"start","run_id":"r"})",
      R"({"type":"pause","run_id":"r"})",
      R"({"type":"resume","run_id":"r"})",
      R"({"type":"stop","run_id":"r"})",
      R"({"type":"reset_done","run_id":"r"})",
      R"({"type":"machine_stopped","run_id":"r"})",
      R"({"type":"waiting","wait_id":null,"job":"j","step":"s","actions":[]})",
      R"({"type":"update","action":"check"})",
  };
  for (const char *r : requests) {
    CAPTURE(r);
    check_code(app->request(r), "bad_request");
  }
  // A chunk: the box reads its data frame first, then answers.
  check_code(app->send_chunk(R"({"type":"chunk","run_id":"r","index":0,"size":3,"packed_size":5,"sha256":"aa"})",
                             {{1, 2, 3, 4, 5}}),
             "bad_request");
  CHECK(!app->closed());
  // A type the box does not know is unknown_type on every connection.
  check_code(app->request(R"({"type":"frobnicate"})"), "unknown_type");
  CHECK(app->request(R"({"type":"state"})")["type"] == "ok");
}

TEST_CASE("unknown_type_gets_unknown_type") {
  TestBox box;
  TestApp app(box, test_key(1));
  const JsonDocument answer = app.request(R"({"type":"frobnicate","req":41})");
  check_code(answer, "unknown_type");
  CHECK(answer["req"] == 41);
  CHECK(!app.closed());
}

TEST_CASE("missing_or_bad_req_gets_bad_request_with_req_0") {
  TestBox box;
  TestApp app(box, test_key(1));
  for (const char *text : {R"({"type":"state"})", R"({"type":"state","req":-1})", R"({"type":"state","req":"1"})",
                           R"({"type":"state","req":4294967296})", "[]", "42", R"({"req":3})"}) {
    CAPTURE(text);
    app.send_json(text);
    std::vector<JsonDocument> answers = app.answers();
    REQUIRE(answers.size() == 1);
    check_code(answers[0], "bad_request");
    if (std::string(text) == R"({"req":3})") {
      CHECK(answers[0]["req"] == 3);
    } else {
      CHECK(answers[0]["req"] == 0);
    }
  }
  CHECK(!app.closed());
}

TEST_CASE("not_json_closes") {
  for (std::string text : {"", "{", "not json", R"({"type":"state","req":1,"run_id":[1,})"}) {
    CAPTURE(text);
    TestBox box;
    TestApp app(box, test_key(1));
    app.send_json(text);
    CHECK(app.answers().empty());
    CHECK(app.closed());
  }
}

TEST_CASE("bad_frames_close") {
  SUBCASE("empty plaintext") {
    TestBox box;
    TestApp app(box, test_key(1));
    app.send_plaintext({});
    CHECK(app.closed());
  }
  SUBCASE("unknown kind") {
    TestBox box;
    TestApp app(box, test_key(1));
    const std::string json = R"({"type":"state","req":1})";
    app.send_plain(0x03, bytes_of(json));
    CHECK(app.answers().empty());
    CHECK(app.closed());
  }
  SUBCASE("a frame that is not encrypted with the session key") {
    TestBox box;
    TestApp app(box, test_key(1));
    app.send_frame(std::vector<uint8_t>(40, 0x55));
    CHECK(app.closed());
  }
  SUBCASE("an empty frame") {
    TestBox box;
    TestApp app(box, test_key(1));
    app.send_frame({});
    CHECK(app.closed());
  }
  SUBCASE("a wrong PSK fails the handshake") {
    TestBox box;
    std::array<uint8_t, 32> wrong = test_key(1).key;
    wrong[0] ^= 1;
    TestApp app(box, test_key(1).key_id, wrong);
    CHECK(app.intro_status() == 0);
    CHECK(!app.open());
    CHECK(app.closed());
  }
}

TEST_CASE("no_frame_for_30s_closes") {
  TestBox box;
  TestApp app(box, test_key(1));
  REQUIRE(app.open());
  app.advance(29999);
  CHECK(!app.closed());
  app.advance(1);
  CHECK(app.closed());
  CHECK(box.core().snapshot().connections == 0);

  // Each frame from the app starts the 30 s again.
  TestApp other(box, test_key(2));
  other.advance(20000);
  CHECK(other.request(R"({"type":"state"})")["type"] == "ok");
  other.advance(29999);
  CHECK(!other.closed());
  other.advance(1);
  CHECK(other.closed());

  // A connection that never sends its intro is closed too.
  auto silent = TestApp::bare(box);
  silent->advance(29999);
  CHECK(!silent->closed());
  silent->advance(1);
  CHECK(silent->closed());
}

TEST_CASE("partial_frame_does_not_keep_the_connection") {
  TestBox box;
  TestApp app(box, test_key(1));
  app.advance(20000);
  const uint8_t half[] = {0x00, 0x40, 0x01, 0x02};
  app.send_raw(half);
  app.advance(10000);
  CHECK(app.closed());
}

TEST_CASE("drop_mid_handshake_frees_the_slot") {
  TestBox box({test_key(1), test_key(2), test_key(3), test_key(4), test_key(5)});
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  TestApp c(box, test_key(3));
  // The 4th sends its intro and half of the handshake message, then drops.
  auto mid = TestApp::bare(box);
  mid->send_raw(intro({1}, 4));
  uint8_t buf[64];
  CHECK(box.core().take_output(mid->id(), buf, sizeof(buf)) == 8);  // status 0
  const uint8_t half[] = {0x00, 0x30, 0x01, 0x02, 0x03};
  mid->send_raw(half);
  CHECK(box.core().snapshot().connections == 4);
  {
    TestApp refused(box, test_key(5));
    CHECK(refused.intro_status() == 4);
  }
  mid->disconnect();
  CHECK(box.core().snapshot().connections == 3);
  TestApp fifth(box, test_key(5));
  CHECK(fifth.intro_status() == 0);
  CHECK(fifth.open());
}

TEST_CASE("handshake_must_start_within_5_s") {
  // Four connections send a known key id in the intro, then nothing (or only
  // a part of the first handshake message). They hold all 4 places for 5 s,
  // not for 30 s.
  TestBox box({test_key(1), test_key(2), test_key(3), test_key(4), test_key(5)});
  std::vector<std::unique_ptr<TestApp>> stalled;
  for (uint8_t n = 1; n <= 4; n++) {
    stalled.push_back(TestApp::bare(box));
    stalled.back()->send_raw(intro({1}, n));
    uint8_t buf[64];
    REQUIRE(box.core().take_output(stalled.back()->id(), buf, sizeof(buf)) == 8);  // status 0
  }
  const uint8_t half[] = {0x00, 0x30, 0x01, 0x02, 0x03};
  stalled[3]->send_raw(half);  // a part of a frame does not count
  CHECK(box.core().snapshot().connections == 4);
  {
    TestApp refused(box, test_key(5));
    CHECK(refused.intro_status() == 4);
  }
  box.advance(4999);
  CHECK(box.core().snapshot().connections == 4);
  for (const auto &s : stalled) CHECK(!s->closed());
  box.advance(1);
  for (const auto &s : stalled) CHECK(s->closed());
  CHECK(box.core().snapshot().connections == 0);
  // The places are free again.
  stalled.clear();
  TestApp fifth(box, test_key(5));
  CHECK(fifth.intro_status() == 0);
  CHECK(fifth.open());
  // An open connection keeps the 30 s rule.
  box.advance(10000);
  CHECK(!fifth.closed());
}

TEST_CASE("state_pushes_go_to_every_connection_incl_pairing") {
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  auto p = TestApp::pairing(box);
  REQUIRE(p->open());

  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  // The answer goes before the push it caused.
  REQUIRE(a.order().size() == 2);
  CHECK(a.order()[0] == "ok");
  CHECK(a.order()[1] == "state");
  for (TestApp *app : {&a, &b, p.get()}) {
    std::vector<JsonDocument> pushes = app->pushes();
    REQUIRE(pushes.size() == 1);
    CHECK(pushes[0]["type"] == "state");
    CHECK(pushes[0]["holder"]["job_id"] == "job-1");
    CHECK(pushes[0]["holder"]["holder_name"] == "App h1");
  }
  // No change, no push.
  CHECK(a.request(R"({"type":"state"})")["type"] == "ok");
  box.advance(1000);
  CHECK(b.pushes().empty());
  CHECK(p->pushes().empty());
}

TEST_CASE("bytes_sent_only_pushes_at_most_4_per_second") {
  StatePushGate gate;
  StateView view;
  view.state = BoxState::Running;
  gate.sent(view);

  // bytes_sent grows every 10 ms for 2 s.
  std::vector<uint64_t> pushed_at;
  for (uint64_t t = 0; t < 2000; t += 10) {
    view.bytes_sent += 100;
    if (gate.should_push(view, t)) pushed_at.push_back(t);
  }
  REQUIRE(!pushed_at.empty());
  CHECK(pushed_at[0] == 0);
  for (size_t i = 1; i < pushed_at.size(); i++) CHECK(pushed_at[i] - pushed_at[i - 1] >= 250);
  for (uint64_t start = 0; start < 2000; start += 10) {
    size_t in_second = 0;
    for (uint64_t t : pushed_at) in_second += (t >= start && t < start + 1000) ? 1 : 0;
    CHECK(in_second <= 4);
  }

  // Any other change goes out at once and carries the newest bytes_sent.
  const uint64_t p = pushed_at.back();
  view.bytes_sent += 1;
  CHECK(!gate.should_push(view, p + 10));
  view.state = BoxState::Paused;
  CHECK(gate.should_push(view, p + 20));

  // When bytes_sent stops, its last value still goes out 250 ms after the
  // last bytes-only push.
  view.bytes_sent += 1;
  CHECK(!gate.should_push(view, p + 30));
  CHECK(!gate.should_push(view, p + 249));
  CHECK(gate.should_push(view, p + 250));
  CHECK(!gate.should_push(view, p + 5000));  // nothing new
}

TEST_CASE("bytes_sent_pushes_at_most_4_per_second_in_a_run") {
  TestBox box;
  box.driver.set_rate(4000);  // 4 bytes per ms: the run takes about 5 s
  box.plug();
  TestApp app(box, test_key(1));
  TestApp watcher(box, test_key(2));
  REQUIRE(app.request(hold_json("h1"))["type"] == "ok");
  const TestRun run = make_run("r1", 1, 20000);
  load(app, run);
  REQUIRE(app.request(run_req("start", "r1"))["type"] == "ok");
  watcher.pushes();

  struct Seen {
    uint64_t at;
    std::string state;
    uint64_t bytes_sent;
  };
  std::vector<Seen> seen;
  for (uint64_t t = 0; t < 8000 && box.state() != BoxState::Done; t += 10) {
    box.advance(10);
    if (t % 5000 == 0) REQUIRE(watcher.request(R"({"type":"state"})")["type"] == "ok");
    for (const JsonDocument &p : watcher.pushes()) {
      if (p["type"] == "state") seen.push_back({box.now(), p["state"].as<std::string>(), p["bytes_sent"].as<uint64_t>()});
    }
  }
  REQUIRE(box.state() == BoxState::Done);
  size_t progress = 0;
  std::vector<uint64_t> progress_at;
  for (size_t i = 1; i < seen.size(); i++) {
    if (seen[i].state != seen[i - 1].state) continue;
    CHECK(seen[i].bytes_sent > seen[i - 1].bytes_sent);
    progress++;
    progress_at.push_back(seen[i].at);
  }
  CHECK(progress >= 12);  // about 4 a second for 4 to 5 s
  for (size_t i = 1; i < progress_at.size(); i++) CHECK(progress_at[i] - progress_at[i - 1] >= 250);
  // The push that changes the state carries the newest bytes_sent.
  REQUIRE(!seen.empty());
  CHECK(seen.back().state == "done");
  CHECK(seen.back().bytes_sent == run.whole.size());
}

TEST_CASE("data_frame_without_chunk_closes") {
  TestBox box;
  TestApp app(box, test_key(1));
  const uint8_t data[] = {1, 2, 3};
  app.send_plain(0x02, data);
  CHECK(app.answers().empty());
  CHECK(app.closed());
}

TEST_CASE("chunk_reads_all_its_data_frames_before_answering") {
  TestBox box;
  TestApp app(box, test_key(1));
  // packed_size 65519 is two frames: 65518 bytes and 1 byte.
  app.send_json(R"({"type":"chunk","req":5,"run_id":"r","index":0,"size":9,"packed_size":65519,"sha256":"abababababababababababababababababababababababababababababababab"})");
  CHECK(app.answers().empty());
  app.send_plain(0x02, std::vector<uint8_t>(65518, 7));
  CHECK(app.answers().empty());
  app.send_plain(0x02, std::vector<uint8_t>(1, 7));
  std::vector<JsonDocument> answers = app.answers();
  REQUIRE(answers.size() == 1);
  CHECK(answers[0]["req"] == 5);
  check_code(answers[0], "unknown_run");  // no run yet

  // A frame of the wrong size is still counted as one frame.
  check_code(app.send_chunk(R"({"type":"chunk","run_id":"r","index":0,"size":9,"packed_size":65519,"sha256":"abababababababababababababababababababababababababababababababab"})",
                            {{1}, {2}}),
             "unknown_run");

  // The frames are read even when the other fields are bad.
  check_code(app.send_chunk(R"({"type":"chunk","packed_size":3})", {{1, 2, 3}}), "bad_request");
  app.send_json(R"({"type":"chunk","packed_size":3})");
  app.send_plain(0x02, std::vector<uint8_t>{1, 2, 3});
  answers = app.answers();
  REQUIRE(answers.size() == 1);
  check_code(answers[0], "bad_request");
  CHECK(answers[0]["req"] == 0);

  // packed_size 0 has no data frames.
  check_code(app.request(R"({"type":"chunk","run_id":"r","index":0,"size":9,"packed_size":0,"sha256":"abababababababababababababababababababababababababababababababab"})"),
             "unknown_run");
  CHECK(!app.closed());
}

TEST_CASE("chunk_without_packed_size_number_reads_no_frames") {
  TestBox box;
  TestApp app(box, test_key(1));
  check_code(app.request(R"({"type":"chunk","run_id":"r","index":0,"size":9,"packed_size":"3","sha256":"aa"})"),
             "bad_request");
  const uint8_t data[] = {1, 2, 3};
  app.send_plain(0x02, data);
  CHECK(app.closed());
}

TEST_CASE("json_where_a_data_frame_must_come_closes") {
  TestBox box;
  TestApp app(box, test_key(1));
  TestApp other(box, test_key(2));
  app.send_json(R"({"type":"chunk","req":1,"run_id":"r","index":0,"size":9,"packed_size":70000,"sha256":"aa"})");
  app.send_plain(0x02, std::vector<uint8_t>(65518, 1));
  // While it reads the data frames, the box sends this app nothing.
  CHECK(other.request(hold_json("h2"))["type"] == "ok");
  CHECK(app.pushes().empty());
  app.send_json(R"({"type":"state","req":2})");
  CHECK(app.answers().empty());
  CHECK(app.closed());
}

TEST_CASE("pushes_held_back_during_a_chunk_go_out_after_its_answer") {
  TestBox box;
  TestApp app(box, test_key(1));
  TestApp other(box, test_key(2));
  app.send_json(R"({"type":"chunk","req":1,"run_id":"r","index":0,"size":9,"packed_size":70000,"sha256":"aa"})");
  app.send_plain(0x02, std::vector<uint8_t>(65518, 1));
  CHECK(other.request(hold_json("h2"))["type"] == "ok");
  app.send_plain(0x02, std::vector<uint8_t>(70000 - 65518, 1));
  CHECK(app.answers().size() == 1);
  std::vector<JsonDocument> pushes = app.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["holder"]["job_id"] == "job-1");
}

TEST_CASE("app_that_never_reads_is_closed_past_256_kib") {
  TestBox box;
  TestApp app(box, test_key(1));
  TestApp other(box, test_key(2));
  app.stop_reading();
  // State pushes caused by another app pile up too.
  CHECK(other.request(hold_json("h2"))["type"] == "ok");
  int sent = 0;
  while (!app.closed() && sent < 5000) {
    app.send_json(R"({"type":"state","req":1})");
    sent++;
  }
  CHECK(app.closed());
  CHECK(sent > 500);
  // What waits for the app never passed 256 KiB.
  size_t queued = 0;
  uint8_t buf[4096];
  for (size_t n; (n = box.core().take_output(app.id(), buf, sizeof(buf))) > 0;) queued += n;
  CHECK(queued <= kMaxQueuedOutputBytes);
  CHECK(queued > kMaxQueuedOutputBytes - 2000);
  CHECK(!other.closed());
}

TEST_CASE("partial_drain_keeps_the_output_order") {
  TestBox box;
  TestApp app(box, test_key(1));
  app.set_read_step(100);
  for (int i = 1; i <= 60; i++) app.send_json(R"({"type":"state","req":)" + std::to_string(i) + "}");
  std::vector<uint32_t> reqs;
  for (int i = 0; i < 100000 && reqs.size() < 60; i++) {
    for (const JsonDocument &a : app.answers()) reqs.push_back(a["req"].as<uint32_t>());
  }
  REQUIRE(reqs.size() == 60);
  for (uint32_t i = 0; i < 60; i++) CHECK(reqs[i] == i + 1);
  CHECK(!app.garbled());
  CHECK(!app.closed());
}

TEST_CASE("snapshot_counts_keys_and_connections") {
  TestBox box;
  const Snapshot s = box.core().snapshot();
  CHECK(s.key_count == 3);
  CHECK(s.connections == 0);
  CHECK(!s.pairing_open);
  CHECK(!s.update_requested);
  CHECK(s.state.state == BoxState::NoMachine);
}

TEST_SUITE_END();
