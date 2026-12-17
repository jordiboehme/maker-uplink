// Runs: upload, chunks, start, pause, resume, stop, the machine and the
// driver (protocol.md "Requests", "States", "Chunks", "Loading and
// streaming").
#include <doctest/doctest.h>

#include <memory>
#include <string>
#include <vector>

#include "harness.h"
#include "runs.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("run");

namespace {

void check_code(const JsonDocument &answer, const char *code) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "error");
  CHECK(answer["code"] == code);
  CHECK(answer["message"].is<const char *>());
}

void check_ok(const JsonDocument &answer) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "ok");
}

// A box with the plotter plugged in, and an app that holds it.
struct Fixture {
  explicit Fixture(uint64_t rate = 1000000) {
    box.driver.set_rate(rate);
    box.plug();
    app = std::make_unique<TestApp>(box, test_key(1));
    REQUIRE(app->request(hold_json("h1"))["type"] == "ok");
  }
  StateView view() { return box.core().snapshot().state; }
  BoxState state() { return box.state(); }
  // Ticks every ms and answers each want with its chunk, until pred() holds.
  template <typename F>
  bool stream_until(const TestRun &run, F pred, uint64_t max_ms = 60000) {
    return box.advance_until(
        [&] {
          for (uint32_t i : wants(app->pushes())) REQUIRE(send_chunk(*app, run, i)["type"] == "ok");
          return pred();
        },
        max_ms);
  }

  TestBox box;
  std::unique_ptr<TestApp> app;
};

}  // namespace

TEST_CASE("one_chunk_run_loads_starts_sends_done") {
  Fixture f;
  const TestRun run = make_run("r1", 1, 5000);
  check_ok(f.app->request(run.upload_json()));
  StateView v = f.view();
  CHECK(v.state == BoxState::Idle);
  CHECK(v.run_id == "r1");
  CHECK(v.run_name == "Run r1");
  CHECK(v.bytes_total == run.whole.size());
  CHECK(v.chunks_total == 1);
  CHECK(v.chunk_next == 0u);
  CHECK(!v.reason);

  const JsonDocument chunk = send_chunk(*f.app, run, 0);
  check_ok(chunk);
  CHECK(chunk["duplicate"] != true);
  v = f.view();
  CHECK(v.state == BoxState::Loaded);
  CHECK(!v.chunk_next);
  CHECK(f.box.driver.offers() == 0);  // nothing goes to the plotter before the start

  check_ok(f.app->request(run_req("start", "r1")));
  CHECK(f.state() == BoxState::Running);
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  CHECK(f.box.driver.total() == run.whole.size());
  CHECK(f.box.driver.sha256() == run.sha());
  v = f.view();
  CHECK(v.bytes_sent == run.whole.size());
  CHECK(v.run_id == "r1");
  CHECK(!v.reason);
}

TEST_CASE("three_chunk_streamed_run_wants_one_at_a_time_and_ends") {
  Fixture f;
  TestApp other(f.box, test_key(2));  // no hold: wants go to it too
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  CHECK(f.state() == BoxState::Loaded);
  CHECK(f.view().chunk_next == 2u);
  CHECK(wants(f.app->pushes()).empty());  // both slots are full

  check_ok(f.app->request(run_req("start", "r1")));
  std::vector<uint32_t> seen;
  REQUIRE(f.box.advance_until([&] {
    for (uint32_t i : wants(f.app->pushes())) seen.push_back(i);
    return !seen.empty();
  }));
  CHECK(seen == std::vector<uint32_t>{2});
  CHECK(wants(other.pushes()) == std::vector<uint32_t>{2});
  CHECK(f.view().chunk_next == 2u);
  // It never asks twice for the same index.
  f.box.advance(5);
  CHECK(wants(f.app->pushes()).empty());

  check_ok(send_chunk(*f.app, run, 2));
  REQUIRE(f.box.advance_until([&] {
    for (uint32_t i : wants(f.app->pushes())) seen.push_back(i);
    return f.state() == BoxState::Done;
  }));
  CHECK(seen == std::vector<uint32_t>{2});
  CHECK(f.box.driver.total() == run.whole.size());
  CHECK(f.box.driver.sha256() == run.sha());
}

TEST_CASE("stalls_at_chunk_boundary_and_resumes_when_chunk_arrives") {
  Fixture f;
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Stalled; }));
  CHECK(f.box.driver.total() == run.first(2).size());
  CHECK(f.view().chunk_next == 2u);
  // The want for chunk 2 came when the plotter had accepted chunk 0.
  CHECK(wants(f.app->pushes()) == std::vector<uint32_t>{2});
  // There is no timeout: it just waits.
  f.box.advance(10000);
  CHECK(f.state() == BoxState::Stalled);

  check_ok(send_chunk(*f.app, run, 2));
  CHECK(f.state() == BoxState::Running);
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  CHECK(f.box.driver.sha256() == run.sha());
}

TEST_CASE("duplicate_chunk_is_ok_duplicate_true_and_not_sent_twice") {
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  JsonDocument dup = send_chunk(other, run, 0);  // sending chunks needs no hold
  check_ok(dup);
  CHECK(dup["duplicate"] == true);

  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.stream_until(run, [&] { return f.state() == BoxState::Done; }));
  for (size_t i = 0; i < 3; i++) {
    dup = send_chunk(*f.app, run, i);
    check_ok(dup);
    CHECK(dup["duplicate"] == true);
  }
  f.box.advance(1000);
  CHECK(f.box.driver.total() == run.whole.size());
  CHECK(f.box.driver.sha256() == run.sha());
}

TEST_CASE("wrong_index_gets_state") {
  Fixture f;
  const TestRun run = make_run("r1", 3);
  check_ok(f.app->request(run.upload_json()));
  check_code(send_chunk(*f.app, run, 1), "state");
  CHECK(f.view().chunk_next == 0u);
  check_ok(send_chunk(*f.app, run, 0));
  check_code(send_chunk(*f.app, run, 2), "state");
  CHECK(f.view().chunk_next == 1u);
}

TEST_CASE("both_slots_full_gets_state") {
  Fixture f;
  const TestRun run = make_run("r1", 3);
  load(*f.app, run);
  check_code(send_chunk(*f.app, run, 2), "state");
  CHECK(f.state() == BoxState::Loaded);
}

TEST_CASE("index_past_end_gets_bad_request") {
  Fixture f;
  const TestRun run = make_run("r1", 3);
  check_ok(f.app->request(run.upload_json()));
  check_code(f.app->send_chunk(run.chunk_json(0, 3), run.frames(0)), "bad_request");
  check_code(f.app->send_chunk(run.chunk_json(0, 4000000000), run.frames(0)), "bad_request");
  CHECK(f.view().chunk_next == 0u);
}

TEST_CASE("unknown_run_gets_unknown_run") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  const TestRun other = make_run("r9", 1);
  // No run at all.
  check_code(send_chunk(*f.app, other, 0), "unknown_run");
  for (const char *type : {"start", "pause", "resume", "stop", "reset_done", "machine_stopped"}) {
    check_code(f.app->request(run_req(type, "r9")), "state");
  }
  check_ok(f.app->request(run.upload_json()));
  check_code(send_chunk(*f.app, other, 0), "unknown_run");
  for (const char *type : {"start", "pause", "resume", "stop", "reset_done", "machine_stopped"}) {
    check_code(f.app->request(run_req(type, "r9")), "unknown_run");
  }
}

TEST_CASE("chunk_check_before_start_drops_run_to_idle_with_reason") {
  Fixture f;
  const TestRun run = make_run("r1", 3);
  check_ok(f.app->request(run.upload_json()));
  check_code(f.app->send_chunk(run.chunk_json(0, -1, hex(sha_of(run.raw[1]))), run.frames(0)), "chunk_check");
  StateView v = f.view();
  CHECK(v.state == BoxState::Idle);
  CHECK(v.reason == "chunk_check");
  CHECK(!v.chunk_next);
  check_code(send_chunk(*f.app, run, 0), "state");
  check_code(f.app->request(run_req("start", "r1")), "state");
  CHECK(f.box.driver.offers() == 0);

  // A frame of the wrong size fails the check too.
  const TestRun big = make_run("r2", 1, 150000, true);
  check_ok(f.app->request(big.upload_json()));
  std::vector<Bytes> frames = big.frames(0);
  REQUIRE(frames.size() >= 2);
  frames[1].insert(frames[1].begin(), frames[0].back());
  frames[0].pop_back();
  check_code(f.app->send_chunk(big.chunk_json(0), frames), "chunk_check");
  CHECK(f.view().reason == "chunk_check");
}

TEST_CASE("chunk_check_after_start_fails_at_boundary_after_current_chunk") {
  Fixture f;
  const TestRun run = make_run("r1", 4, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return wants(f.app->pushes()) == std::vector<uint32_t>{2}; }));
  check_ok(send_chunk(*f.app, run, 2));
  // Want 3 comes when chunk 1 is done: chunk 2 is the one being sent.
  REQUIRE(f.box.advance_until([&] { return wants(f.app->pushes()) == std::vector<uint32_t>{3}; }));
  CHECK(f.box.driver.total() < run.first(3).size());
  check_code(f.app->send_chunk(run.chunk_json(3, -1, hex(sha_of(run.raw[0]))), run.frames(3)), "chunk_check");
  CHECK(f.state() == BoxState::Running);
  CHECK(!f.view().chunk_next);

  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Failed; }));
  CHECK(f.view().reason == "chunk_check");
  CHECK(f.box.driver.total() == run.first(3).size());
  CHECK(f.box.driver.sha256() == sha_of(run.first(3)));  // chunks 0 to 2, no H
  CHECK(!f.view().chunk_next);
  CHECK(wants(f.app->pushes()).empty());
  check_code(send_chunk(*f.app, run, 3), "state");
  const uint64_t offers = f.box.driver.offers();
  f.box.advance(1000);
  CHECK(f.box.driver.offers() == offers);
}

TEST_CASE("chunk_check_failure_waits_until_the_plotter_accepted_the_chunk") {
  // A slow plotter: chunk 1 sits in its buffer for more than a second. The
  // run fails only when the plotter accepted every byte it was given, so
  // end_run drops nothing of the chunk being sent.
  Fixture f(2000);
  const TestRun run = make_run("r1", 4, 3000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  // Want 2 comes when chunk 0 is accepted. Chunk 1 is offered by then.
  REQUIRE(f.box.advance_until([&] { return wants(f.app->pushes()) == std::vector<uint32_t>{2}; }));
  REQUIRE(f.box.driver.total() == run.first(2).size());
  REQUIRE(f.view().bytes_sent < run.first(2).size());
  check_code(f.app->send_chunk(run.chunk_json(2, -1, hex(sha_of(run.raw[0]))), run.frames(2)), "chunk_check");
  // Everything of chunk 1 was offered, so the run waits as stalled. It does
  // not fail yet: the plotter still has bytes of chunk 1 in its buffer.
  CHECK(f.state() == BoxState::Stalled);
  CHECK(!f.view().chunk_next);

  bool failed_early = false;
  REQUIRE(f.box.advance_until([&] {
    if (f.state() != BoxState::Failed) return false;
    failed_early = f.view().bytes_sent != run.first(2).size();
    return true;
  }));
  CHECK(!failed_early);
  CHECK(f.view().reason == "chunk_check");
  CHECK(f.view().bytes_sent == run.first(2).size());
  CHECK(f.box.driver.accepted(f.box.now()) == f.box.driver.total());
  CHECK(f.box.driver.total() == run.first(2).size());
  CHECK(f.box.driver.sha256() == sha_of(run.first(2)));  // chunks 0 and 1, nothing of chunk 2
  const uint64_t offers = f.box.driver.offers();
  f.box.advance(1000);
  CHECK(f.box.driver.offers() == offers);
}

TEST_CASE("chunk_check_while_stalled_fails_once_the_plotter_accepted_all") {
  Fixture f;
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Stalled; }));
  // Let the plotter take the rest of its buffer.
  REQUIRE(f.box.advance_until([&] { return f.view().bytes_sent == run.first(2).size(); }));
  CHECK(f.state() == BoxState::Stalled);
  check_code(f.app->send_chunk(run.chunk_json(2, -1, hex(sha_of(run.raw[0]))), run.frames(2)), "chunk_check");
  // Nothing is left to write: it fails at once.
  CHECK(f.state() == BoxState::Failed);
  CHECK(f.view().reason == "chunk_check");
  CHECK(f.box.driver.total() == run.first(2).size());
}

TEST_CASE("paused_then_bad_chunk_stays_paused_until_resume_then_fails") {
  Fixture f;
  const TestRun run = make_run("r1", 4, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  // Want 2 comes when chunk 0 is done: chunk 1 is the one being sent.
  REQUIRE(f.box.advance_until([&] { return wants(f.app->pushes()) == std::vector<uint32_t>{2}; }));
  check_ok(f.app->request(run_req("pause", "r1")));
  CHECK(f.state() == BoxState::Paused);
  check_code(f.app->send_chunk(run.chunk_json(2, -1, hex(sha_of(run.raw[0]))), run.frames(2)), "chunk_check");
  CHECK(f.state() == BoxState::Paused);
  CHECK(!f.view().chunk_next);
  f.box.advance(2000);
  CHECK(f.state() == BoxState::Paused);
  CHECK(f.box.driver.total() < run.first(2).size());

  check_ok(f.app->request(run_req("resume", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Failed; }));
  CHECK(f.view().reason == "chunk_check");
  CHECK(f.box.driver.total() == run.first(2).size());
  CHECK(f.box.driver.sha256() == sha_of(run.first(2)));
}

TEST_CASE("run_check_on_last_chunk_fails_at_once") {
  const std::string wrong = hex(sha_of(Bytes{1, 2, 3}));
  SUBCASE("before the start") {
    Fixture f;
    const TestRun run = make_run("r1", 1);
    check_ok(f.app->request(run.upload_json(wrong)));
    check_code(send_chunk(*f.app, run, 0), "run_check");
    CHECK(f.state() == BoxState::Idle);
    CHECK(f.view().reason == "run_check");
    CHECK(!f.view().chunk_next);
    check_code(f.app->request(run_req("start", "r1")), "state");
  }
  SUBCASE("after the start") {
    Fixture f;
    const TestRun run = make_run("r1", 3, 20000);
    check_ok(f.app->request(run.upload_json(wrong)));
    check_ok(send_chunk(*f.app, run, 0));
    check_ok(send_chunk(*f.app, run, 1));
    check_ok(f.app->request(run_req("start", "r1")));
    REQUIRE(f.box.advance_until([&] { return wants(f.app->pushes()) == std::vector<uint32_t>{2}; }));
    const uint64_t total = f.box.driver.total();
    CHECK(total < run.first(2).size());
    check_code(send_chunk(*f.app, run, 2), "run_check");
    CHECK(f.state() == BoxState::Failed);
    CHECK(f.view().reason == "run_check");
    // Nothing more is sent, not even the rest of the chunk in the slot.
    const uint64_t offers = f.box.driver.offers();
    f.box.advance(1000);
    CHECK(f.box.driver.offers() == offers);
    CHECK(f.box.driver.total() == total);
  }
}

TEST_CASE("pause_takes_effect_at_command_boundary_and_from_stalled") {
  SUBCASE("running: the command being sent finishes, the next does not start") {
    Fixture f(100000);  // 100 bytes per ms
    Bytes big(10000, 'x');
    big[0] = 'D';
    big.back() = 0x03;
    Bytes rest = {'M', '1', ',', '1', 0x03, 'H', 0x03};
    Bytes chunk = big;
    chunk.insert(chunk.end(), rest.begin(), rest.end());
    const TestRun run = run_of("r1", {chunk});
    load(*f.app, run);
    check_ok(f.app->request(run_req("start", "r1")));
    f.box.advance(1);
    REQUIRE(f.box.driver.total() > 0);
    REQUIRE(f.box.driver.total() < big.size());  // the plotter's buffer is full
    check_ok(f.app->request(run_req("pause", "r1")));
    CHECK(f.state() == BoxState::Paused);
    f.box.advance_until([] { return false; }, 2000);
    CHECK(f.state() == BoxState::Paused);
    CHECK(f.box.driver.total() == big.size());
    check_ok(f.app->request(run_req("resume", "r1")));
    REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
    CHECK(f.box.driver.sha256() == run.sha());
  }
  SUBCASE("stalled: paused at once") {
    Fixture f;
    const TestRun run = make_run("r1", 3, 20000);
    load(*f.app, run);
    check_ok(f.app->request(run_req("start", "r1")));
    REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Stalled; }));
    check_ok(f.app->request(run_req("pause", "r1")));
    CHECK(f.state() == BoxState::Paused);
    check_ok(send_chunk(*f.app, run, 2));
    f.box.advance(1000);
    CHECK(f.state() == BoxState::Paused);
    CHECK(f.box.driver.total() == run.first(2).size());
    check_ok(f.app->request(run_req("resume", "r1")));
    REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
    CHECK(f.box.driver.sha256() == run.sha());
  }
}

TEST_CASE("start_by_non_holder_gets_state_pause_and_stop_by_anyone_ok") {
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_code(other.request(run_req("start", "r1")), "state");
  CHECK(f.state() == BoxState::Loaded);
  check_ok(f.app->request(run_req("start", "r1")));
  check_ok(other.request(run_req("pause", "r1")));
  CHECK(f.state() == BoxState::Paused);
  check_code(other.request(run_req("resume", "r1")), "state");
  CHECK(f.state() == BoxState::Paused);
  check_ok(f.app->request(run_req("resume", "r1")));
  CHECK(f.state() != BoxState::Paused);
  check_ok(other.request(run_req("stop", "r1")));
  CHECK(f.state() == BoxState::Stopped);
  CHECK(!f.view().reason);
}

TEST_CASE("stop_on_loaded_goes_idle_stopped") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  check_ok(f.app->request(run_req("stop", "r1")));
  StateView v = f.view();
  CHECK(v.state == BoxState::Idle);
  CHECK(v.reason == "stopped");
  CHECK(!v.chunk_next);
  check_code(f.app->request(run_req("start", "r1")), "state");
  CHECK(f.box.driver.offers() == 0);
}

TEST_CASE("repeat_start_pause_resume_stop_ok_no_second_effect") {
  Fixture f;
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  const int saves = f.box.store.saves;
  check_ok(f.app->request(run_req("start", "r1")));
  CHECK(f.box.store.saves == saves);
  CHECK(f.state() == BoxState::Running);
  check_ok(f.app->request(run_req("pause", "r1")));
  check_ok(f.app->request(run_req("pause", "r1")));
  CHECK(f.state() == BoxState::Paused);
  check_ok(f.app->request(run_req("resume", "r1")));
  check_ok(f.app->request(run_req("resume", "r1")));
  CHECK(f.state() == BoxState::Running);
  check_ok(f.app->request(run_req("stop", "r1")));
  const int after_stop = f.box.store.saves;
  check_ok(f.app->request(run_req("stop", "r1")));
  CHECK(f.box.store.saves == after_stop);
  CHECK(f.state() == BoxState::Stopped);
  // Stopped: a start of the same run has no effect either.
  check_ok(f.app->request(run_req("start", "r1")));
  CHECK(f.state() == BoxState::Stopped);
}

TEST_CASE("loaded_not_started_in_60s_goes_idle_not_started") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  f.box.advance(59999);
  CHECK(f.state() == BoxState::Loaded);
  f.box.advance(1);
  CHECK(f.state() == BoxState::Idle);
  CHECK(f.view().reason == "not started");
  CHECK(!f.view().chunk_next);
}

TEST_CASE("write_error_fails_and_sends_nothing_more") {
  Fixture f;
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  f.box.advance(5);
  f.box.driver.fail_next_write();
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Failed; }, 100));
  CHECK(f.view().reason == "write_error");
  const uint64_t offers = f.box.driver.offers();
  const uint64_t total = f.box.driver.total();
  // The driver takes bytes again after the run ended (end_run), so any offer
  // after the failure would show here.
  CHECK(!f.box.driver.write_failed());
  f.box.advance(1000);
  check_code(send_chunk(*f.app, run, 2), "state");
  f.box.advance(1000);
  CHECK(f.box.driver.offers() == offers);
  CHECK(f.box.driver.total() == total);
}

TEST_CASE("unplug_while_running_fails_unplugged") {
  Fixture f;
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  f.box.advance(5);
  f.box.unplug();
  CHECK(f.state() == BoxState::Failed);
  CHECK(f.view().reason == "unplugged");
  const uint64_t offers = f.box.driver.offers();
  f.box.advance(1000);
  f.box.plug();
  f.box.advance(1000);
  CHECK(f.state() == BoxState::Failed);
  CHECK(f.box.driver.offers() == offers);
}

TEST_CASE("unplug_while_loaded_goes_no_machine_and_drops") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  f.box.unplug();
  StateView v = f.view();
  CHECK(v.state == BoxState::NoMachine);
  CHECK(v.reason == "unplugged");
  CHECK(!v.chunk_next);
  check_code(f.app->request(run_req("start", "r1")), "state");
  f.box.plug();
  CHECK(f.state() == BoxState::Idle);
  CHECK(f.view().reason == "unplugged");
  check_code(f.app->request(run_req("start", "r1")), "state");
  CHECK(f.box.driver.offers() == 0);
}

TEST_CASE("reset_done_only_after_replug_then_idle_and_repeat_ok") {
  Fixture f;
  TestApp other(f.box, test_key(2));  // needs no hold
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_code(other.request(run_req("reset_done", "r1")), "state");  // loaded
  check_ok(f.app->request(run_req("start", "r1")));
  f.box.advance(5);
  check_ok(f.app->request(run_req("stop", "r1")));
  REQUIRE(f.state() == BoxState::Stopped);
  check_code(other.request(run_req("reset_done", "r1")), "state");
  f.box.unplug();
  CHECK(f.state() == BoxState::Stopped);
  check_code(other.request(run_req("reset_done", "r1")), "state");
  const int saves = f.box.store.saves;
  f.box.plug();
  CHECK(f.box.store.saves == saves + 1);  // the reset mark is kept in flash
  REQUIRE(f.box.store.data.run.has_value());
  CHECK(f.box.store.data.run->replug_seen);
  CHECK(f.state() == BoxState::Stopped);

  check_ok(other.request(run_req("reset_done", "r1")));
  CHECK(f.state() == BoxState::Idle);
  CHECK(!f.view().reason);
  CHECK(f.box.store.data.run->state == BoxState::Idle);
  const int after = f.box.store.saves;
  check_ok(other.request(run_req("reset_done", "r1")));
  CHECK(f.box.store.saves == after);
  CHECK(f.state() == BoxState::Idle);

  // A new upload ends the repeat.
  const TestRun next = make_run("r2", 1);
  check_ok(f.app->request(next.upload_json()));
  check_code(other.request(run_req("reset_done", "r1")), "unknown_run");
  check_code(other.request(run_req("reset_done", "r2")), "state");
}

TEST_CASE("machine_stopped_in_sent_gives_done") {
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 1, 5000);
  load(*f.app, run);
  check_code(other.request(run_req("machine_stopped", "r1")), "state");
  check_ok(f.app->request(run_req("start", "r1")));
  check_code(other.request(run_req("machine_stopped", "r1")), "state");
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Sent; }));
  check_ok(other.request(run_req("machine_stopped", "r1")));
  CHECK(f.state() == BoxState::Done);
  check_ok(other.request(run_req("machine_stopped", "r1")));
  CHECK(f.state() == BoxState::Done);
  CHECK(f.box.driver.sha256() == run.sha());
}

TEST_CASE("sent_becomes_done_when_driver_reports_idle") {
  Fixture f;
  const TestRun run = make_run("r1", 1, 5000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Sent; }));
  // Sent: the plotter accepted the last command.
  CHECK(f.box.driver.total() == run.whole.size());
  CHECK(f.view().bytes_sent == run.whole.size());
  CHECK(f.box.driver.accepted(f.box.now()) == run.whole.size());
  CHECK(!f.box.driver.machine_idle(f.box.now()));
  const uint64_t sent_at = f.box.now();
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  CHECK(f.box.now() - sent_at >= 400);  // the test plotter is idle 500 ms after its last byte
  CHECK(f.view().bytes_sent == run.whole.size());
}

TEST_CASE("upload_in_done_starts_loading") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  const TestRun next = make_run("r2", 2);
  check_ok(f.app->request(next.upload_json()));
  StateView v = f.view();
  CHECK(v.state == BoxState::Idle);
  CHECK(v.run_id == "r2");
  CHECK(v.chunk_next == 0u);
  CHECK(v.bytes_sent == 0);
  CHECK(v.chunks_total == 2);
  CHECK(!v.reason);
  check_ok(send_chunk(*f.app, next, 0));
  check_ok(send_chunk(*f.app, next, 1));
  CHECK(f.state() == BoxState::Loaded);
}

TEST_CASE("started_run_id_cannot_be_reused") {
  Fixture f;
  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  check_code(f.app->request(run.upload_json()), "state");
  CHECK(f.state() == BoxState::Done);

  // A run that was never started may be sent again with its id.
  const TestRun second = make_run("r2", 1);
  load(*f.app, second);
  check_ok(f.app->request(run_req("stop", "r2")));
  check_ok(f.app->request(second.upload_json()));
  CHECK(f.view().chunk_next == 0u);
}

TEST_CASE("update_install_refused_during_active_run") {
  Fixture f;
  const JsonDocument check = f.app->request(R"({"type":"update","action":"check"})");
  check_ok(check);
  CHECK(check["available"].isNull());
  CHECK(!check["available"].isUnbound());
  check_code(f.app->request(R"({"type":"update","action":"other"})"), "bad_request");

  const TestRun run = make_run("r1", 1);
  load(*f.app, run);
  check_code(f.app->request(R"({"type":"update","action":"install"})"), "update");
  CHECK(!f.box.core().snapshot().update_requested);
  check_ok(f.app->request(run_req("stop", "r1")));
  const JsonDocument install = f.app->request(R"({"type":"update","action":"install"})");
  check_ok(install);
  CHECK(install["available"].isNull());
  CHECK(f.box.core().snapshot().update_requested);
}

TEST_CASE("short_press_pauses_running_run_before_event") {
  Fixture f;
  REQUIRE(f.app->request(R"({"type":"waiting","wait_id":"w1","job":"j","step":"s","actions":["continue"]})")["type"] ==
          "ok");
  f.box.advance(1000);  // past the dead time
  const TestRun run = make_run("r1", 3, 20000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  f.box.advance(2);
  f.app->pushes();
  f.box.core().on_press(Press::Short, f.box.now());
  CHECK(f.state() == BoxState::Paused);
  for (const JsonDocument &p : f.app->pushes()) CHECK(p["type"] != "event");
  // Paused: the next press goes on to the event.
  f.box.core().on_press(Press::Short, f.box.now());
  bool event = false;
  for (const JsonDocument &p : f.app->pushes()) event = event || p["type"] == "event";
  CHECK(event);
  CHECK(f.state() == BoxState::Paused);
}

TEST_CASE("a_slot_is_free_when_the_plotter_accepted_its_last_command") {
  Fixture f(100000);  // 100 bytes per ms: the plotter's 4 KiB buffer takes 41 ms to run dry
  const TestRun run = make_run("r1", 3, 6000);
  load(*f.app, run);
  check_ok(f.app->request(run_req("start", "r1")));
  bool wanted = false;
  REQUIRE(f.box.advance_until([&] {
    wanted = !wants(f.app->pushes()).empty();
    return wanted;
  }));
  // Chunk 0 is accepted when chunk 2 is wanted, not only handed to the driver.
  CHECK(f.box.driver.accepted(f.box.now()) >= run.raw[0].size());
  CHECK(f.view().bytes_sent >= run.raw[0].size());
}

TEST_CASE("drop_mid_data_frames_keeps_chunk_next") {
  Fixture f;
  const TestRun run = make_run("r1", 2, 150000, true);
  REQUIRE(run.frames(0).size() >= 2);
  check_ok(f.app->request(run.upload_json()));
  {
    // The app goes away in the middle of the data frames.
    auto gone = std::make_unique<TestApp>(f.box, test_key(2));
    gone->send_json(run.chunk_json(0));
    gone->send_plain(0x02, run.frames(0)[0]);
    gone->disconnect();
  }
  // The box closes an app that sends JSON where a data frame must come. The
  // hub has not called on_disconnect yet.
  TestApp broken(f.box, test_key(3));
  broken.send_json(run.chunk_json(0));
  broken.send_plain(0x02, run.frames(0)[0]);
  broken.send_json(R"({"type":"state","req":7})");
  CHECK(broken.closed());

  StateView v = f.view();
  CHECK(v.state == BoxState::Idle);
  CHECK(v.chunk_next == 0u);
  CHECK(f.box.core().snapshot().connections == 1);
  // Both slots are free again: a slot that stayed taken would make chunk 1
  // get state.
  check_ok(send_chunk(*f.app, run, 0));
  check_ok(send_chunk(*f.app, run, 1));
  CHECK(f.state() == BoxState::Loaded);
  // Four connections work again.
  TestApp b(f.box, test_key(2));
  TestApp c(f.box, test_key(3));
  TestApp d(f.box, test_key(1));
  CHECK(b.open());
  CHECK(c.open());
  CHECK(d.open());
  check_ok(f.app->request(run_req("start", "r1")));
  REQUIRE(f.box.advance_until([&] { return f.state() == BoxState::Done; }));
  CHECK(f.box.driver.sha256() == run.sha());
}

TEST_CASE("a_new_upload_ends_chunks_in_flight") {
  // A chunk whose frames were still coming when the run was dropped and sent
  // again (same id, never started) must not be stored for the new run.
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 2, 150000, true);
  check_ok(f.app->request(run.upload_json()));
  other.send_json(R"({"req":40,)" + run.chunk_json(0).substr(1));
  const std::vector<Bytes> frames = run.frames(0);
  other.send_plain(0x02, frames[0]);
  check_ok(f.app->request(run_req("stop", "r1")));
  check_ok(f.app->request(run.upload_json()));
  for (size_t i = 1; i < frames.size(); i++) other.send_plain(0x02, frames[i]);
  const std::vector<JsonDocument> answers = other.answers();
  REQUIRE(answers.size() == 1);
  check_code(answers[0], "state");
  CHECK(f.view().chunk_next == 0u);
  check_ok(send_chunk(*f.app, run, 0));
  check_ok(send_chunk(*f.app, run, 1));
  CHECK(f.state() == BoxState::Loaded);
}

TEST_CASE("two_connections_send_the_same_chunk_at_once") {
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 1, 150000, true);
  const std::vector<Bytes> frames = run.frames(0);
  check_ok(f.app->request(run.upload_json()));
  f.app->send_json(R"({"req":90,)" + run.chunk_json(0).substr(1));
  other.send_json(R"({"req":91,)" + run.chunk_json(0).substr(1));
  for (const Bytes &frame : frames) {
    f.app->send_plain(0x02, frame);
    other.send_plain(0x02, frame);
  }
  const std::vector<JsonDocument> a = f.app->answers();
  const std::vector<JsonDocument> b = other.answers();
  REQUIRE(a.size() == 1);
  REQUIRE(b.size() == 1);
  check_ok(a[0]);
  check_ok(b[0]);
  CHECK(a[0]["duplicate"] != true);
  CHECK(b[0]["duplicate"] == true);
  CHECK(f.state() == BoxState::Loaded);
}

TEST_CASE("upload_rules") {
  Fixture f;
  TestApp other(f.box, test_key(2));
  const TestRun run = make_run("r1", 1);
  check_code(other.request(run.upload_json()), "busy");
  std::string text = run.upload_json();
  check_code(f.app->request(text.replace(text.find("stream"), 6, "file")), "kind");
  check_code(f.app->request(run.upload_json("abc")), "bad_request");
  check_code(f.app->request(R"({"type":"upload","run_id":"r","name":"n","kind":"stream","size":0,"sha256":")" +
                            hex(run.sha()) + R"(","chunks":1})"),
             "bad_request");
  check_code(f.app->request(R"({"type":"upload","run_id":"r","name":"n","kind":"stream","size":3,"sha256":")" +
                            hex(run.sha()) + R"(","chunks":0})"),
             "bad_request");
  load(*f.app, run);
  check_code(f.app->request(make_run("r2", 1).upload_json()), "state");  // loaded
  f.box.unplug();
  check_code(f.app->request(make_run("r3", 1).upload_json()), "state");  // no_machine
}

TEST_SUITE_END();
