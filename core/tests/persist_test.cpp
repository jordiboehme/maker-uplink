// Power loss and flash (protocol.md "States": the box keeps the active run id
// and the last result in flash).
#include <doctest/doctest.h>

#include <memory>
#include <string>

#include "harness.h"
#include "runs.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("persist");

namespace {

void check_code(const JsonDocument &answer, const char *code) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "error");
  CHECK(answer["code"] == code);
}

void check_ok(const JsonDocument &answer) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "ok");
}

StateView view(TestBox &box) { return box.core().snapshot().state; }

// A box with the plotter in and a run of `chunks` chunks that app `app` holds
// and loaded.
std::unique_ptr<TestApp> loaded(TestBox &box, const TestRun &run) {
  box.plug();
  auto app = std::make_unique<TestApp>(box, test_key(1));
  REQUIRE(app->request(hold_json("h1"))["type"] == "ok");
  load(*app, run);
  REQUIRE(box.state() == BoxState::Loaded);
  return app;
}

}  // namespace

TEST_CASE("power_loss_while_running_comes_back_failed_interrupted") {
  for (BoxState at : {BoxState::Running, BoxState::Stalled, BoxState::Paused, BoxState::Sent}) {
    CAPTURE(state_name(at));
    TestBox box;
    const TestRun run = make_run("r1", 3, 20000);
    auto app = loaded(box, run);
    check_ok(app->request(run_req("start", "r1")));
    if (at == BoxState::Paused) check_ok(app->request(run_req("pause", "r1")));
    if (at == BoxState::Sent) {
      REQUIRE(box.advance_until([&] {
        for (uint32_t i : wants(app->pushes())) REQUIRE(send_chunk(*app, run, i)["type"] == "ok");
        return box.state() == BoxState::Sent;
      }));
    } else {
      REQUIRE(box.advance_until([&] { return box.state() == at; }));
    }
    app.reset();
    box.restart();
    StateView v = view(box);
    CHECK(v.state == BoxState::Failed);
    CHECK(v.reason == "interrupted");
    CHECK(v.run_id == "r1");
    // It never goes on by itself.
    const uint64_t offers = box.driver.offers();
    box.plug();
    box.advance(1000);
    CHECK(box.state() == BoxState::Failed);
    CHECK(box.driver.offers() == offers);
    // The person resets the plotter: unplug, plug, reset_done.
    TestApp again(box, test_key(2));
    check_code(again.request(run_req("reset_done", "r1")), "state");
    box.unplug();
    box.plug();
    check_ok(again.request(run_req("reset_done", "r1")));
    CHECK(box.state() == BoxState::Idle);
  }
}

TEST_CASE("power_loss_while_loaded_comes_back_idle_interrupted") {
  for (bool fully_loaded : {true, false}) {
    CAPTURE(fully_loaded);
    TestBox box;
    const TestRun run = make_run("r1", 3);
    box.plug();
    auto app = std::make_unique<TestApp>(box, test_key(1));
    REQUIRE(app->request(hold_json("h1"))["type"] == "ok");
    if (fully_loaded) {
      load(*app, run);
    } else {
      check_ok(app->request(run.upload_json()));
      check_ok(send_chunk(*app, run, 0));
    }
    app.reset();
    box.restart();
    box.plug();
    StateView v = view(box);
    CHECK(v.state == BoxState::Idle);
    CHECK(v.reason == "interrupted");
    CHECK(v.run_id == "r1");
    CHECK(v.chunks_total == 3);
    CHECK(v.bytes_total == run.whole.size());
    CHECK(!v.chunk_next);
    TestApp back(box, test_key(1));
    check_ok(back.request(hold_json("h1")));
    check_code(back.request(run_req("start", "r1")), "state");
    check_code(send_chunk(back, run, 2), "state");
    // A new upload works, also with the same id: the run was never started.
    check_ok(back.request(run.upload_json()));
    CHECK(box.driver.offers() == 0);
  }
}

TEST_CASE("failed_and_stopped_survive_restart") {
  SUBCASE("stopped") {
    TestBox box;
    const TestRun run = make_run("r1", 3, 20000);
    auto app = loaded(box, run);
    check_ok(app->request(run_req("start", "r1")));
    box.advance(3);
    check_ok(app->request(run_req("stop", "r1")));
    app.reset();
    box.restart();
    CHECK(box.state() == BoxState::Stopped);
    CHECK(!view(box).reason);
    box.plug();
    CHECK(box.state() == BoxState::Stopped);
  }
  SUBCASE("failed") {
    TestBox box;
    const TestRun run = make_run("r1", 3, 20000);
    auto app = loaded(box, run);
    check_ok(app->request(run_req("start", "r1")));
    box.advance(3);
    box.unplug();
    REQUIRE(box.state() == BoxState::Failed);
    app.reset();
    box.restart();
    CHECK(box.state() == BoxState::Failed);
    CHECK(view(box).reason == "unplugged");
    CHECK(view(box).run_id == "r1");
    // The unplug before the restart is not enough: the box has to see one.
    box.plug();
    TestApp again(box, test_key(1));
    check_code(again.request(run_req("reset_done", "r1")), "state");
    // A started run id stays used after the restart.
    check_ok(again.request(hold_json("h1")));
    check_code(again.request(run.upload_json()), "state");
  }
}

TEST_CASE("reset_mark_survives_restart") {
  TestBox box;
  const TestRun run = make_run("r1", 3, 20000);
  auto app = loaded(box, run);
  check_ok(app->request(run_req("start", "r1")));
  box.advance(3);
  check_ok(app->request(run_req("stop", "r1")));
  box.unplug();
  box.plug();
  app.reset();
  box.restart();
  box.plug();
  CHECK(box.state() == BoxState::Stopped);
  TestApp again(box, test_key(2));
  check_ok(again.request(run_req("reset_done", "r1")));
  CHECK(box.state() == BoxState::Idle);
}

TEST_CASE("keys_and_hold_survive_restart") {
  TestBox box({test_key(1)});
  box.plug();
  {
    TestApp a(box, test_key(1));
    REQUIRE(a.request(hold_json("h1"))["type"] == "ok");
  }
  box.restart();
  box.plug();
  CHECK(box.core().snapshot().key_count == 1);
  TestApp a(box, test_key(1));
  REQUIRE(a.open());
  const JsonDocument busy = a.request(hold_json("h2", "job-2"));
  check_code(busy, "busy");
  CHECK(busy["holder"]["job_id"] == "job-1");
  check_ok(a.request(hold_json("h1")));
  check_ok(a.request(make_run("r1", 1).upload_json()));
}

TEST_CASE("streamed_run_of_40_chunks_saves_at_most_6_times") {
  TestBox box;
  box.plug();
  TestApp app(box, test_key(1));
  REQUIRE(app.request(hold_json("h1"))["type"] == "ok");
  const TestRun run = make_run("r1", 40, 3000);
  const int before = box.store.saves;
  load(app, run);
  check_ok(app.request(run_req("start", "r1")));
  REQUIRE(box.advance_until([&] {
    for (uint32_t i : wants(app.pushes())) REQUIRE(send_chunk(app, run, i)["type"] == "ok");
    return box.state() == BoxState::Done;
  }));
  CHECK(box.driver.sha256() == run.sha());
  const int saves = box.store.saves - before;
  CHECK(saves >= 3);  // upload, start, done
  CHECK(saves <= 6);
  REQUIRE(box.store.data.run.has_value());
  CHECK(box.store.data.run->run_id == "r1");
  CHECK(box.store.data.run->state == BoxState::Done);
}

TEST_CASE("upload_without_a_plotter_names_the_plotter") {
  // done survives a restart; the plotter is not plugged in yet.
  TestBox box;
  const TestRun run = make_run("r1", 1);
  auto app = loaded(box, run);
  check_ok(app->request(run_req("start", "r1")));
  REQUIRE(box.advance_until([&] { return box.state() == BoxState::Done; }));
  app.reset();
  box.restart();
  REQUIRE(box.state() == BoxState::Done);
  TestApp back(box, test_key(1));
  check_ok(back.request(hold_json("h1")));
  const JsonDocument answer = back.request(make_run("r2", 1).upload_json());
  check_code(answer, "state");
  CAPTURE(answer.as<std::string>());
  CHECK(answer["message"].as<std::string>().find("plotter") != std::string::npos);
  // In no_machine too.
  box.plug();
  box.unplug();
  REQUIRE(box.state() == BoxState::NoMachine);
  const JsonDocument again = back.request(make_run("r3", 1).upload_json());
  check_code(again, "state");
  CHECK(again["message"].as<std::string>().find("plotter") != std::string::npos);
}

TEST_CASE("a_repeat_reset_done_after_a_restart_gets_state") {
  // A repeat of a reset that worked answers ok until the next upload or
  // restart.
  TestBox box;
  const TestRun run = make_run("r1", 3, 20000);
  auto app = loaded(box, run);
  check_ok(app->request(run_req("start", "r1")));
  box.advance(3);
  check_ok(app->request(run_req("stop", "r1")));
  box.unplug();
  box.plug();
  check_ok(app->request(run_req("reset_done", "r1")));
  check_ok(app->request(run_req("reset_done", "r1")));
  app.reset();
  box.restart();
  box.plug();
  TestApp back(box, test_key(1));
  check_code(back.request(run_req("reset_done", "r1")), "state");
}

TEST_CASE("started_run_ids_are_remembered_since_the_start_and_the_one_in_flash") {
  TestBox box;
  box.plug();
  auto app = std::make_unique<TestApp>(box, test_key(1));
  REQUIRE(app->request(hold_json("h1"))["type"] == "ok");
  for (const char *id : {"r1", "r2"}) {
    const TestRun run = make_run(id, 1);
    load(*app, run);
    check_ok(app->request(run_req("start", id)));
    REQUIRE(box.advance_until([&] { return box.state() == BoxState::Done; }));
  }
  check_code(app->request(make_run("r1", 1).upload_json()), "state");
  app.reset();
  box.restart();
  box.plug();
  TestApp back(box, test_key(1));
  check_ok(back.request(hold_json("h1")));
  // r2 is the run in flash. r1 was only in memory.
  check_code(back.request(make_run("r2", 1).upload_json()), "state");
  check_ok(back.request(make_run("r1", 1).upload_json()));
}

TEST_CASE("power_off_in_every_state") {
  // protocol.md "States": a started run comes back failed/interrupted, a run
  // not started yet comes back idle/interrupted (dropped), failed, stopped and
  // done survive, and other states come back as no_machine, then idle when
  // the plotter connects. Nothing is ever started again.
  struct Case {
    const char *name;
    BoxState before_plug;
    BoxState after_plug;
    const char *reason;  // nullptr: no reason
    bool has_run;
  };
  const Case cases[] = {
      {"idle", BoxState::NoMachine, BoxState::Idle, nullptr, false},
      {"loading", BoxState::NoMachine, BoxState::Idle, "interrupted", true},
      {"loaded", BoxState::NoMachine, BoxState::Idle, "interrupted", true},
      {"running", BoxState::Failed, BoxState::Failed, "interrupted", true},
      {"stalled", BoxState::Failed, BoxState::Failed, "interrupted", true},
      {"paused", BoxState::Failed, BoxState::Failed, "interrupted", true},
      {"sent", BoxState::Failed, BoxState::Failed, "interrupted", true},
      {"done", BoxState::Done, BoxState::Done, nullptr, true},
      {"failed", BoxState::Failed, BoxState::Failed, "write_error", true},
      {"stopped", BoxState::Stopped, BoxState::Stopped, nullptr, true},
      {"no_machine", BoxState::NoMachine, BoxState::Idle, nullptr, true},
  };
  for (const Case &c : cases) {
    const std::string at = c.name;
    CAPTURE(at);
    TestBox box;
    box.plug();
    auto app = std::make_unique<TestApp>(box, test_key(1));
    REQUIRE(app->request(hold_json("h1"))["type"] == "ok");
    const TestRun run = make_run("r1", 3, 20000);
    const auto stream_until = [&](BoxState s) {
      REQUIRE(box.advance_until([&] {
        for (uint32_t i : wants(app->pushes())) REQUIRE(send_chunk(*app, run, i)["type"] == "ok");
        return box.state() == s;
      }));
    };
    if (at == "loading") {
      check_ok(app->request(run.upload_json()));
      check_ok(send_chunk(*app, run, 0));
      REQUIRE(box.state() == BoxState::Idle);
      REQUIRE(view(box).chunk_next == 1u);
    } else if (at != "idle") {
      load(*app, run);
      REQUIRE(box.state() == BoxState::Loaded);
    }
    if (at == "running" || at == "stalled" || at == "paused" || at == "sent" || at == "done" || at == "failed" ||
        at == "stopped" || at == "no_machine") {
      check_ok(app->request(run_req("start", "r1")));
      REQUIRE(box.state() == BoxState::Running);
    }
    if (at == "stalled") REQUIRE(box.advance_until([&] { return box.state() == BoxState::Stalled; }));
    if (at == "paused") check_ok(app->request(run_req("pause", "r1")));
    if (at == "sent") stream_until(BoxState::Sent);
    if (at == "done" || at == "no_machine") stream_until(BoxState::Done);
    if (at == "failed") {
      box.driver.fail_next_write();
      REQUIRE(box.advance_until([&] { return box.state() == BoxState::Failed; }));
    }
    if (at == "stopped") check_ok(app->request(run_req("stop", "r1")));
    if (at == "no_machine") box.unplug();
    {
      // The state that was on the box when the power went out.
      const std::string want_state = at == "loading" ? "idle" : at;
      REQUIRE(state_name(box.state()) == want_state);
    }

    app.reset();
    box.restart();
    StateView v = view(box);
    CHECK(v.state == c.before_plug);
    CHECK(v.reason == (c.reason ? std::optional<std::string>(c.reason) : std::nullopt));
    CHECK(v.run_id == (c.has_run ? std::optional<std::string>("r1") : std::nullopt));
    CHECK(!v.chunk_next);
    const uint64_t offers = box.driver.offers();
    box.plug();
    box.advance(2000);
    v = view(box);
    CHECK(v.state == c.after_plug);
    CHECK(v.reason == (c.reason ? std::optional<std::string>(c.reason) : std::nullopt));
    CHECK(!v.chunk_next);
    // Nothing goes to the plotter, and the run does not start again.
    CHECK(box.driver.offers() == offers);
    if (c.has_run) {
      TestApp back(box, test_key(1));
      check_ok(back.request(hold_json("h1")));
      // A run that was never started cannot start now (it was dropped). A
      // started one answers a repeat start with ok and no second effect.
      const JsonDocument start = back.request(run_req("start", "r1"));
      if (at == "loading" || at == "loaded") {
        check_code(start, "state");
      } else {
        check_ok(start);
      }
      box.advance(1000);
      CHECK(box.driver.offers() == offers);
      CHECK(box.state() == c.after_plug);
    }
  }
}

TEST_SUITE_END();
