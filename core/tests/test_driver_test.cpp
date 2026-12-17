// The test driver: a machine of a set speed that remembers what it took.
#include <doctest/doctest.h>
#include <sodium.h>

#include <vector>

#include "uplink_test_driver.h"

using namespace maker_uplink::core;

TEST_CASE("accepts_at_its_speed") {
  TestDriver driver(1000);  // bytes per second
  driver.begin_run();
  const std::vector<uint8_t> bytes(5000, 0x41);
  const size_t took = driver.offer(bytes, 0);
  CHECK(took > 0);
  CHECK(took < bytes.size());
  CHECK(took >= 2000);
  CHECK(driver.accepted(0) == 0);
  CHECK(driver.accepted(1000) == 1000);
  CHECK(driver.accepted(2000) == 2000);
  CHECK(driver.accepted(1000000) == took);
  CHECK(driver.total() == took);
  // Room is made at its speed: after one second 1000 bytes more fit.
  const size_t again = driver.offer(std::vector<uint8_t>(5000, 0x42), 3000);
  CHECK(again > 0);
  CHECK(driver.total() == took + again);
}

TEST_CASE("sha_of_accepted_bytes") {
  TestDriver driver(1000);
  driver.begin_run();
  const std::vector<uint8_t> a = {'M', '1', ',', '1', 3};
  const std::vector<uint8_t> b = {'H', 3};
  CHECK(driver.offer(a, 0) == a.size());
  CHECK(driver.offer(b, 10) == b.size());
  std::vector<uint8_t> both = a;
  both.insert(both.end(), b.begin(), b.end());
  std::array<uint8_t, 32> want{};
  crypto_hash_sha256(want.data(), both.data(), both.size());
  CHECK(driver.total() == both.size());
  CHECK(driver.sha256() == want);
  // A new run starts from nothing.
  driver.begin_run();
  CHECK(driver.total() == 0);
  crypto_hash_sha256(want.data(), nullptr, 0);
  CHECK(driver.sha256() == want);
}

TEST_CASE("fail_next_write") {
  TestDriver driver(1000);
  driver.begin_run();
  CHECK(!driver.write_failed());
  CHECK(driver.offer(std::vector<uint8_t>(10, 1), 0) == 10);
  driver.fail_next_write();
  CHECK(driver.write_failed());
  CHECK(driver.offer(std::vector<uint8_t>(10, 1), 5) == 0);
  CHECK(driver.total() == 10);
  driver.end_run();
  CHECK(!driver.write_failed());
}

TEST_CASE("idle_500_ms_after_the_last_byte") {
  TestDriver driver(1000);
  driver.begin_run();
  CHECK(driver.machine_idle(0));  // nothing was sent
  CHECK(driver.offer(std::vector<uint8_t>(1000, 1), 0) == 1000);
  CHECK(!driver.machine_idle(500));
  CHECK(!driver.machine_idle(1000));   // the last byte just went
  CHECK(!driver.machine_idle(1499));
  CHECK(driver.machine_idle(1500));
}

TEST_CASE("test_driver_has_no_rules") {
  TestDriver driver(1000);
  const uint8_t any[] = {'Z', 'Z', 3};
  CHECK(std::string(driver.name()) == "test");
  CHECK(driver.allows(any));
  CHECK(driver.last_chunk_ok(any));
  std::string reason;
  CHECK(driver.ready_for_start(reason));
}

TEST_CASE("huge_rate_and_long_time_do_not_wrap") {
  TestDriver driver(UINT64_MAX / 3);
  driver.begin_run();
  CHECK(driver.offer(std::vector<uint8_t>(100, 1), 0) == 100);
  CHECK(driver.accepted(UINT64_MAX - 1) == 100);
  CHECK(driver.machine_idle(UINT64_MAX - 1));
  // Time that goes back does not undo the idle machine.
  CHECK(driver.machine_idle(5));
}
