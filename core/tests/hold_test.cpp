// Holding: hold, release, take_over, away_s and waiting (protocol.md
// "Holding").
#include <doctest/doctest.h>

#include <algorithm>
#include <initializer_list>
#include <string>

#include "harness.h"
#include "runs.h"
#include "uplink_hold.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("hold");

namespace {

constexpr uint64_t kMinute = 60 * 1000;

void check_code(const JsonDocument &answer, const char *code) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "error");
  CHECK(answer["code"] == code);
}

void check_busy(const JsonDocument &answer, const std::string &holder_id, const std::string &job = "job-1") {
  check_code(answer, "busy");
  CHECK(answer["holder"]["job_id"] == job);
  CHECK(answer["holder"]["job_name"] == "Job " + job);
  CHECK(answer["holder"]["holder_name"] == "App " + holder_id);
  CHECK(answer["holder"]["holder_id"].isNull());  // the id is not shown to others
}

// Moves the clock on in 10 s steps; each app sends a keepalive state.
void keep_alive(TestBox &box, std::initializer_list<TestApp *> apps, uint64_t ms) {
  for (uint64_t done = 0; done < ms; done += 10000) {
    box.advance(std::min<uint64_t>(10000, ms - done));
    for (TestApp *app : apps) REQUIRE(app->request(R"({"type":"state"})")["type"] == "ok");
  }
}

const char *kWait = R"({"type":"waiting","wait_id":"w1","job":"Box lid","step":"Load the mat","actions":["continue"]})";

}  // namespace

TEST_CASE("hold_then_second_app_gets_busy_with_holder_and_away_null") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  CHECK(box.store.saves == 1);
  REQUIRE(box.store.data.hold.has_value());
  CHECK(box.store.data.hold->holder_id == "h1");
  CHECK(box.store.data.hold->job_id == "job-1");

  const JsonDocument busy = b.request(hold_json("h2", "job-2"));
  check_busy(busy, "h1");
  CHECK(busy["away_s"].isNull());
  CHECK(!busy["away_s"].isUnbound());
  CHECK(box.store.saves == 1);

  const JsonDocument state = b.request(R"({"type":"state"})");
  CHECK(state["state"]["holder"]["job_id"] == "job-1");
  CHECK(box.core().snapshot().state.holder->holder_name == "App h1");
}

TEST_CASE("same_holder_id_rehold_after_reconnect") {
  TestBox box;
  auto a = std::make_unique<TestApp>(box, test_key(1));
  CHECK(a->request(hold_json("h1"))["type"] == "ok");
  a->disconnect();
  box.advance(10 * kMinute);

  TestApp other(box, test_key(2));
  const JsonDocument busy = other.request(hold_json("h2", "job-2"));
  check_busy(busy, "h1");
  CHECK(busy["away_s"] == 600);

  TestApp again(box, test_key(1));
  CHECK(again.request(hold_json("h1"))["type"] == "ok");
  CHECK(box.store.saves == 1);  // the same hold: nothing to save
  CHECK(other.request(hold_json("h2", "job-2"))["away_s"].isNull());

  // The same holder may name a new job; that is saved.
  CHECK(again.request(hold_json("h1", "job-3"))["type"] == "ok");
  CHECK(box.store.saves == 2);
  CHECK(box.store.data.hold->job_id == "job-3");
}

TEST_CASE("until_rehold_start_resume_get_state_upload_busy_waiting_not_holder") {
  TestBox box;
  box.plug();
  const TestRun run = make_run("r1", 3, 20000);
  {
    TestApp a(box, test_key(1));
    CHECK(a.request(hold_json("h1"))["type"] == "ok");
    load(a, run);
  }
  TestApp back(box, test_key(1));
  check_code(back.request(run_req("start", "r1")), "state");
  CHECK(box.state() == BoxState::Loaded);
  check_busy(back.request(make_run("r2", 1).upload_json()), "h1");
  check_code(back.request(kWait), "not_holder");
  CHECK(back.request(R"({"type":"state"})")["type"] == "ok");
  // Pause and stop need no hold.
  CHECK(back.request(hold_json("h1"))["type"] == "ok");
  CHECK(back.request(run_req("start", "r1"))["type"] == "ok");
  CHECK(back.request(run_req("pause", "r1"))["type"] == "ok");

  // A new connection of the same holder: resume waits for the hold.
  back.disconnect();
  TestApp third(box, test_key(1));
  check_code(third.request(run_req("resume", "r1")), "state");
  CHECK(box.state() == BoxState::Paused);
  CHECK(third.request(hold_json("h1"))["type"] == "ok");
  CHECK(third.request(kWait)["type"] == "ok");
  CHECK(third.request(run_req("resume", "r1"))["type"] == "ok");
  CHECK(box.state() != BoxState::Paused);
  CHECK(third.request(run_req("stop", "r1"))["type"] == "ok");
}

TEST_CASE("upload_without_any_hold_gets_not_holder") {
  TestBox box;
  TestApp a(box, test_key(1));
  check_code(a.request(R"({"type":"upload","run_id":"r1","name":"n","kind":"stream","size":3,"sha256":"aa",)"
                       R"("chunks":1})"),
             "not_holder");
}

TEST_CASE("release_by_other_gets_not_holder") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  check_code(b.request(R"({"type":"release","job_id":"job-1","holder_id":"h2"})"), "not_holder");
  CHECK(box.store.saves == 1);

  CHECK(a.request(kWait)["type"] == "ok");
  CHECK(a.request(R"({"type":"release","job_id":"job-1","holder_id":"h1"})")["type"] == "ok");
  CHECK(box.store.saves == 2);
  CHECK(!box.store.data.hold.has_value());
  // A release clears the wait too.
  const JsonDocument state = b.request(R"({"type":"state"})");
  CHECK(state["state"]["holder"].isNull());
  CHECK(state["state"]["waiting"].isNull());

  // Releasing when nobody holds is ok and saves nothing.
  CHECK(b.request(R"({"type":"release","job_id":"x","holder_id":"h2"})")["type"] == "ok");
  CHECK(box.store.saves == 2);
  // After the release, the first connection no longer holds the box.
  check_code(a.request(kWait), "not_holder");
}

TEST_CASE("take_over_after_30_min_away_without_active_run") {
  TestBox box;
  {
    TestApp a(box, test_key(1));
    CHECK(a.request(hold_json("h1"))["type"] == "ok");
    CHECK(a.request(kWait)["type"] == "ok");
  }
  box.advance(30 * kMinute);
  TestApp b(box, test_key(2));
  const JsonDocument busy = b.request(hold_json("h2", "job-2"));
  check_busy(busy, "h1");
  CHECK(busy["away_s"] == 1800);

  CHECK(b.request(hold_json("h2", "job-2", true))["type"] == "ok");
  CHECK(box.store.saves == 2);
  CHECK(box.store.data.hold->holder_id == "h2");
  const JsonDocument state = b.request(R"({"type":"state"})");
  CHECK(state["state"]["holder"]["job_id"] == "job-2");
  CHECK(state["state"]["waiting"].isNull());
  CHECK(b.request(kWait)["type"] == "ok");
}

TEST_CASE("take_over_refused_while_the_holder_is_connected") {
  TestBox box;
  TestApp a(box, test_key(1));
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  keep_alive(box, {&a}, 31 * kMinute);
  TestApp b(box, test_key(2));
  const JsonDocument busy = b.request(hold_json("h2", "job-2", true));
  check_busy(busy, "h1");
  CHECK(busy["away_s"].isNull());
}

TEST_CASE("take_over_refused_at_29_min_59_s") {
  TestBox box;
  {
    TestApp a(box, test_key(1));
    CHECK(a.request(hold_json("h1"))["type"] == "ok");
  }
  box.advance(30 * kMinute - 1);
  TestApp b(box, test_key(2));
  const JsonDocument busy = b.request(hold_json("h2", "job-2", true));
  check_busy(busy, "h1");
  CHECK(busy["away_s"] == 1799);
  box.advance(1);
  CHECK(b.request(hold_json("h2", "job-2", true))["type"] == "ok");
}

TEST_CASE("take_over_refused_while_loaded") {
  // The hold rule itself: an active run refuses the take-over.
  Hold hold(std::nullopt, 0);
  bool changed = false;
  const Hold::Request h1{"h1", "job-1", "Job 1", "App 1", false};
  REQUIRE(hold.hold(h1, false, 0, changed) == Hold::Outcome::Held);
  CHECK(changed);
  hold.set_present(false, 1000);
  const uint64_t later = 1000 + Hold::kTakeOverAfterMs;
  CHECK(hold.away_s(later) == 1800);

  const Hold::Request h2{"h2", "job-2", "Job 2", "App 2", true};
  CHECK(hold.hold(h2, true, later, changed) == Hold::Outcome::Busy);
  CHECK(!changed);
  CHECK(hold.is_holder("h1"));
  CHECK(hold.hold(h2, false, later, changed) == Hold::Outcome::TookOver);
  CHECK(changed);
  CHECK(hold.is_holder("h2"));
  CHECK(!hold.away_s(later).has_value());
}

TEST_CASE("take_over_refused_while_a_run_is_active_in_the_core") {
  // A loaded run goes back to idle after 60 s, long before the 30 minutes, so
  // the core-level check uses a paused run.
  TestBox box;
  box.plug();
  const TestRun run = make_run("r1", 3, 20000);
  auto a = std::make_unique<TestApp>(box, test_key(1));
  CHECK(a->request(hold_json("h1"))["type"] == "ok");
  load(*a, run);
  a->disconnect();
  TestApp b(box, test_key(2));
  check_busy(b.request(hold_json("h2", "job-2", true)), "h1");

  TestApp back(box, test_key(1));
  CHECK(back.request(hold_json("h1"))["type"] == "ok");
  CHECK(back.request(run_req("start", "r1"))["type"] == "ok");
  CHECK(back.request(run_req("pause", "r1"))["type"] == "ok");
  back.disconnect();
  b.disconnect();
  box.advance(30 * kMinute);
  REQUIRE(box.state() == BoxState::Paused);

  TestApp c(box, test_key(2));
  const JsonDocument busy = c.request(hold_json("h2", "job-2", true));
  check_busy(busy, "h1");
  CHECK(busy["away_s"] == 1800);
  // Anyone may stop. Then no run is active and the take-over works.
  CHECK(c.request(run_req("stop", "r1"))["type"] == "ok");
  CHECK(c.request(hold_json("h2", "job-2", true))["type"] == "ok");
}

TEST_CASE("old_holder_gets_busy_after_take_over") {
  TestBox box;
  auto a = std::make_unique<TestApp>(box, test_key(1));
  CHECK(a->request(hold_json("h1"))["type"] == "ok");
  a->disconnect();
  box.advance(30 * kMinute);
  TestApp b(box, test_key(2));
  CHECK(b.request(hold_json("h2", "job-2", true))["type"] == "ok");

  TestApp back(box, test_key(1));
  const JsonDocument busy = back.request(hold_json("h1"));
  check_busy(busy, "h2", "job-2");
  CHECK(busy["away_s"].isNull());
  check_busy(back.request(R"({"type":"upload","run_id":"r1","name":"n","kind":"stream","size":3,"sha256":"aa",)"
                          R"("chunks":1})"),
             "h2", "job-2");
}

TEST_CASE("stored_hold_is_away_from_the_start") {
  StoredHold stored{"h1", "job-1", "Job job-1", "App h1"};
  TestBox box({test_key(1), test_key(2)}, stored, 5000);
  TestApp b(box, test_key(2));
  JsonDocument busy = b.request(hold_json("h2", "job-2", true));
  check_busy(busy, "h1");
  CHECK(busy["away_s"] == 0);
  keep_alive(box, {&b}, 30 * kMinute);
  CHECK(b.request(hold_json("h2", "job-2", true))["type"] == "ok");
}

TEST_CASE("waiting_sets_replaces_and_clears") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  b.pushes();

  CHECK(a.request(kWait)["type"] == "ok");
  std::vector<JsonDocument> pushes = b.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["waiting"]["wait_id"] == "w1");
  CHECK(pushes[0]["waiting"]["job"] == "Box lid");
  CHECK(pushes[0]["waiting"]["step"] == "Load the mat");
  CHECK(pushes[0]["waiting"]["actions"][0] == "continue");

  CHECK(a.request(R"({"type":"waiting","wait_id":"w2","job":"Box lid","step":"Weed","actions":["continue","skip"]})")
            ["type"] == "ok");
  pushes = b.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["waiting"]["wait_id"] == "w2");
  CHECK(pushes[0]["waiting"]["actions"].size() == 2);

  // A null wait_id with actions is still a wait.
  CHECK(a.request(R"({"type":"waiting","wait_id":null,"job":"j","step":"s","actions":["ok"]})")["type"] == "ok");
  pushes = b.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["waiting"]["wait_id"].isNull());
  CHECK(pushes[0]["waiting"]["step"] == "s");

  CHECK(a.request(R"({"type":"waiting","wait_id":null,"job":"","step":"","actions":[]})")["type"] == "ok");
  pushes = b.pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["waiting"].isNull());
  CHECK(!box.core().snapshot().state.waiting.has_value());
  CHECK(box.store.saves == 1);  // the wait is not saved
}

TEST_CASE("waiting_by_non_holder_gets_not_holder") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  check_code(b.request(kWait), "not_holder");  // nobody holds
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  check_code(b.request(kWait), "not_holder");
  // The same key is not enough: the connection must hold.
  TestApp a2(box, test_key(1));
  check_code(a2.request(kWait), "not_holder");
}

TEST_CASE("hold_fields_too_long_get_bad_request") {
  TestBox box;
  TestApp a(box, test_key(1));
  const std::string long_name(257, 'x');
  check_code(a.request(R"({"type":"hold","job_id":"j","job_name":")" + long_name +
                       R"(","holder_id":"h","holder_name":"H"})"),
             "bad_request");
  CHECK(box.store.saves == 0);
}

TEST_CASE("empty_holder_id_gets_bad_request") {
  TestBox box;
  TestApp a(box, test_key(1));
  check_code(a.request(hold_json("")), "bad_request");
  CHECK(box.store.saves == 0);
  CHECK(a.request(R"({"type":"state"})")["state"]["holder"].isNull());
  CHECK(a.request(hold_json("h1"))["type"] == "ok");
  check_code(a.request(R"({"type":"release","job_id":"job-1","holder_id":""})"), "bad_request");
  CHECK(box.store.data.hold.has_value());
}

TEST_CASE("largest_hold_and_wait_still_fit_in_one_frame") {
  // Control characters take 6 bytes each in JSON (\u0001), the worst case.
  std::string text;
  for (int i = 0; i < 256; i++) text += "\\u0001";
  const std::string q = "\"" + text + "\"";
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  CHECK(a.request(R"({"type":"hold","job_id":)" + q + R"(,"job_name":)" + q + R"(,"holder_id":)" + q +
                  R"(,"holder_name":)" + q + "}")["type"] == "ok");
  std::string actions;
  for (int i = 0; i < 16; i++) actions += (i ? "," : "") + q;
  CHECK(a.request(R"({"type":"waiting","wait_id":)" + q + R"(,"job":)" + q + R"(,"step":)" + q + R"(,"actions":[)" +
                  actions + "]}")["type"] == "ok");
  const JsonDocument state = b.request(R"({"type":"state"})");
  CHECK(state["state"]["waiting"]["actions"].size() == 16);
  CHECK(state["state"]["holder"]["job_name"].as<std::string>().size() == 256);
  CHECK(!a.closed());
  CHECK(!b.closed());
}

TEST_SUITE_END();
