// The chunk check and the chunk reader (docs/protocol.md, "The chunk check").
#include <doctest/doctest.h>
#include <miniz_tdef.h>
#include <sodium.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "uplink_chunk.h"
#include "uplink_test_driver.h"
#include "vectors.h"

using namespace maker_uplink::core;
using Bytes = std::vector<uint8_t>;

namespace {

constexpr uint8_t kEsc = 0x1b;
constexpr uint8_t kEtx = 0x03;

// Raw deflate (no zlib header) with miniz tdefl.
Bytes pack(const Bytes &raw) {
  Bytes out(raw.size() * 2 + 128);
  const size_t n = tdefl_compress_mem_to_mem(out.data(), out.size(), raw.data(), raw.size(), TDEFL_DEFAULT_MAX_PROBES);
  REQUIRE(n != 0);
  out.resize(n);
  return out;
}

std::array<uint8_t, 32> sha_of(const uint8_t *data, size_t len) {
  std::array<uint8_t, 32> out{};
  crypto_hash_sha256(out.data(), data, len);
  return out;
}

std::array<uint8_t, 32> sha_of(const Bytes &raw) { return sha_of(raw.data(), raw.size()); }

Bytes bytes(const std::string &s) { return Bytes(s.begin(), s.end()); }

CheckResult check_raw(const Bytes &raw, const Driver &driver, bool last = false) {
  const Bytes packed = pack(raw);
  return check_chunk(packed, raw.size(), sha_of(raw), driver, last);
}

// Records what the check asks of the driver.
class RecordingDriver : public Driver {
 public:
  bool allows(std::span<const uint8_t> command) const override {
    const size_t at = seen_.size();
    seen_.emplace_back(command.begin(), command.end());
    return at != refuse_at;
  }
  bool last_chunk_ok(std::span<const uint8_t> last) const override {
    last_calls_++;
    last_.assign(last.begin(), last.end());
    return last_ok;
  }
  const char *name() const override { return "recording"; }
  bool ready_for_start(std::string &) override { return true; }
  void begin_run() override {}
  size_t offer(std::span<const uint8_t> b, uint64_t) override {
    offers++;
    return b.size();
  }
  uint64_t accepted(uint64_t) override { return 0; }
  bool write_failed() const override { return false; }
  bool machine_idle(uint64_t) override { return true; }
  void end_run() override {}
  size_t refuse_at = SIZE_MAX;
  bool last_ok = true;
  size_t offers = 0;
  mutable std::vector<Bytes> seen_;
  mutable Bytes last_;
  mutable int last_calls_ = 0;
};

// Whole commands of a raw buffer by the framing rule, written out by hand.
const std::vector<Bytes> kCommands = {
    {kEsc, 0x04},                         // ESC + one byte
    bytes("FN0\x03"),                     //
    {kEsc, kEtx},                         // ESC followed by ETX: still 2 bytes
    bytes("M1,1\x03"),                    //
    {kEsc, 'x'},                          //
    bytes("D10,10\x03"),                  //
    bytes("H\x03"),
};

Bytes join(const std::vector<Bytes> &commands) {
  Bytes out;
  for (const Bytes &c : commands) out.insert(out.end(), c.begin(), c.end());
  return out;
}

// A larger run: many commands of changing length, more than the 32 KiB window.
std::vector<Bytes> big_commands() {
  std::vector<Bytes> out;
  uint32_t x = 12345;
  size_t total = 0;
  while (total < 150000) {
    x = x * 1664525u + 1013904223u;
    Bytes c;
    if ((x >> 28) == 0) {
      c = {kEsc, static_cast<uint8_t>(0x20 + (x >> 8) % 90)};
    } else {
      const size_t len = 1 + (x >> 8) % 300;
      for (size_t i = 0; i + 1 < len; i++) c.push_back(static_cast<uint8_t>('A' + (x >> 3) % 20 + i % 3));
      c.push_back(kEtx);
    }
    total += c.size();
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<Bytes> read_all(std::span<const uint8_t> packed) {
  ChunkReader reader(packed);
  std::vector<Bytes> out;
  Bytes cmd;
  while (reader.next_command(cmd) != 0) out.push_back(cmd);
  CHECK(!reader.failed());
  return out;
}

}  // namespace

TEST_CASE("chunks_json_cases_pass_the_check") {
  const JsonDocument doc = uplink_test::load_vector("chunks.json");
  TestDriver driver(1000);
  size_t chunks = 0;
  for (JsonVariantConst c : doc.as<JsonArrayConst>()) {
    const Bytes run = uplink_test::hex_decode(c["run_hex"].as<std::string>());
    JsonArrayConst bounds = c["boundaries"];
    JsonArrayConst shas = c["sha256s"];
    for (size_t i = 0; i < bounds.size(); i++) {
      const size_t from = bounds[i][0], to = bounds[i][1];
      const Bytes raw(run.begin() + from, run.begin() + to);
      const Bytes want_sha = uplink_test::hex_decode(shas[i].as<std::string>());
      CAPTURE(c["name"].as<std::string>());
      CAPTURE(i);
      REQUIRE(want_sha.size() == 32);
      REQUIRE(std::memcmp(sha_of(raw).data(), want_sha.data(), 32) == 0);
      const Bytes packed = pack(raw);
      const CheckResult r = check_chunk(packed, raw.size(), sha_of(raw), driver, i + 1 == bounds.size());
      CHECK(r.ok);
      chunks++;
    }
  }
  CHECK(chunks >= 10);
}

TEST_CASE("wrong_sha_fails") {
  TestDriver driver(1000);
  const Bytes raw = join(kCommands);
  const Bytes packed = pack(raw);
  std::array<uint8_t, 32> sha = sha_of(raw);
  CHECK(check_chunk(packed, raw.size(), sha, driver, false).ok);
  sha[7] ^= 1;
  const CheckResult r = check_chunk(packed, raw.size(), sha, driver, false);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadSha);
}

TEST_CASE("unpacks_to_more_than_size_fails_and_stops") {
  RecordingDriver driver;
  Bytes raw;
  for (int i = 0; i < 512; i++) raw.insert(raw.end(), {'H', kEtx});  // 1 KB, 512 commands
  const Bytes packed = pack(raw);
  const CheckResult r = check_chunk(packed, 100, sha_of(raw.data(), 100), driver, false);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::TooLong);
  // It stopped at the first window that held more than size: never 512 commands.
  CHECK(driver.seen_.size() <= 50);
}

TEST_CASE("unpacks_to_less_fails") {
  TestDriver driver(1000);
  Bytes raw;
  for (int i = 0; i < 50; i++) raw.insert(raw.end(), {'H', kEtx});  // 100 bytes
  const Bytes packed = pack(raw);
  const CheckResult r = check_chunk(packed, 200, sha_of(raw), driver, false);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::TooShort);
}

TEST_CASE("size_zero_fails") {
  TestDriver driver(1000);
  const Bytes raw = bytes("H\x03");
  const Bytes packed = pack(raw);
  CHECK(!check_chunk(packed, 0, sha_of(raw), driver, false).ok);
}

TEST_CASE("deflate_bomb_stays_bounded") {
  // 1 GiB of zeros, packed by a streaming tdefl into about 1 MB.
  Bytes packed;
  {
    auto d = std::make_unique<tdefl_compressor>();
    auto put = [](const void *buf, int len, void *user) -> mz_bool {
      auto *out = static_cast<Bytes *>(user);
      const auto *p = static_cast<const uint8_t *>(buf);
      out->insert(out->end(), p, p + len);
      return MZ_TRUE;
    };
    REQUIRE(tdefl_init(d.get(), put, &packed, TDEFL_DEFAULT_MAX_PROBES) == TDEFL_STATUS_OKAY);
    const Bytes zeros(1 << 20, 0);
    for (int i = 0; i < 1024; i++) REQUIRE(tdefl_compress_buffer(d.get(), zeros.data(), zeros.size(), TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY);
    REQUIRE(tdefl_compress_buffer(d.get(), nullptr, 0, TDEFL_FINISH) == TDEFL_STATUS_DONE);
  }
  CAPTURE(packed.size());
  REQUIRE(packed.size() > 500000);
  REQUIRE(packed.size() < 2000000);

  TestDriver driver(1000);
  const std::array<uint8_t, 32> sha{};
  const auto t0 = std::chrono::steady_clock::now();
  const CheckResult r = check_chunk(packed, 1000, sha, driver, false);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::TooLong);
  CHECK(ms < 1000);
}

TEST_CASE("garbage_deflate_fails") {
  TestDriver driver(1000);
  const Bytes garbage(100, 0xff);  // block type 3 does not exist
  const std::array<uint8_t, 32> sha{};
  const CheckResult r = check_chunk(garbage, 100, sha, driver, false);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadDeflate);
  // Cut short: a valid stream missing its end.
  const Bytes raw = join(kCommands);
  Bytes packed = pack(raw);
  packed.resize(packed.size() - 2);
  CHECK(!check_chunk(packed, raw.size(), sha_of(raw), driver, false).ok);
  CHECK(!check_chunk(std::span<const uint8_t>(), 10, sha, driver, false).ok);
}

TEST_CASE("trailing_bytes_after_deflate_end_fail") {
  TestDriver driver(1000);
  const Bytes raw = join(kCommands);
  Bytes packed = pack(raw);
  CHECK(check_chunk(packed, raw.size(), sha_of(raw), driver, false).ok);
  packed.push_back(0);
  const CheckResult r = check_chunk(packed, raw.size(), sha_of(raw), driver, false);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::TrailingBytes);
}

TEST_CASE("chunk_ending_inside_command_fails") {
  TestDriver driver(1000);
  const Bytes raw = bytes("M1,1\x03" "D2,2");
  const CheckResult r = check_raw(raw, driver);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadCommand);
}

TEST_CASE("lone_esc_at_end_fails") {
  TestDriver driver(1000);
  const Bytes raw = {'H', kEtx, kEsc};
  const CheckResult r = check_raw(raw, driver);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadCommand);
}

TEST_CASE("driver_sees_every_command_including_esc_pairs") {
  RecordingDriver driver;
  CHECK(check_raw(join(kCommands), driver).ok);
  CHECK(driver.seen_ == kCommands);
  CHECK(driver.offers == 0);
}

TEST_CASE("driver_sees_commands_across_the_window") {
  RecordingDriver driver;
  const std::vector<Bytes> commands = big_commands();
  CHECK(join(commands).size() > 100000);
  CHECK(check_raw(join(commands), driver).ok);
  CHECK(driver.seen_ == commands);
}

TEST_CASE("driver_refusal_fails_before_any_offer") {
  RecordingDriver driver;
  driver.refuse_at = 2;
  const CheckResult r = check_raw(join(kCommands), driver);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::NotAllowed);
  CHECK(driver.offers == 0);
  CHECK(driver.seen_.size() == 3);  // it stopped at the refusal
}

TEST_CASE("last_chunk_ok_gets_the_last_command") {
  RecordingDriver driver;
  const Bytes raw = join(kCommands);
  CHECK(check_raw(raw, driver, true).ok);
  CHECK(driver.last_calls_ == 1);
  CHECK(driver.last_ == kCommands.back());

  RecordingDriver other;
  CHECK(check_raw(raw, other, false).ok);
  CHECK(other.last_calls_ == 0);

  RecordingDriver refusing;
  refusing.last_ok = false;
  const CheckResult r = check_raw(raw, refusing, true);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadLastCommand);
}

TEST_CASE("reader_gives_the_same_commands_as_the_check") {
  {
    const Bytes packed = pack(join(kCommands));
    CHECK(read_all(packed) == kCommands);
  }
  {
    const std::vector<Bytes> commands = big_commands();
    const Bytes packed = pack(join(commands));
    CHECK(read_all(packed) == commands);
  }
  {
    // The vectors.
    const JsonDocument doc = uplink_test::load_vector("chunks.json");
    for (JsonVariantConst c : doc.as<JsonArrayConst>()) {
      const Bytes run = uplink_test::hex_decode(c["run_hex"].as<std::string>());
      for (JsonVariantConst b : c["boundaries"].as<JsonArrayConst>()) {
        const Bytes raw(run.begin() + b[0].as<size_t>(), run.begin() + b[1].as<size_t>());
        RecordingDriver driver;
        REQUIRE(check_raw(raw, driver).ok);
        CHECK(read_all(pack(raw)) == driver.seen_);
      }
    }
  }
  // Nothing is not a deflate stream.
  ChunkReader reader(std::span<const uint8_t>{});
  Bytes cmd = {1, 2, 3};
  CHECK(reader.next_command(cmd) == 0);
  CHECK(reader.failed());
  CHECK(cmd.empty());
}

TEST_CASE("command_of_exactly_64k_is_whole") {
  TestDriver driver(1000);
  Bytes raw(kMaxCommandBytes - 1, 'A');
  raw.push_back(kEtx);
  CHECK(raw.size() == kMaxCommandBytes);
  CHECK(check_raw(raw, driver).ok);
  const std::vector<Bytes> got = read_all(pack(raw));
  REQUIRE(got.size() == 1);
  CHECK(got[0] == raw);
}

TEST_CASE("command_over_64k_fails") {
  TestDriver driver(1000);
  Bytes raw(kMaxCommandBytes, 'A');
  raw.push_back(kEtx);
  const CheckResult r = check_raw(raw, driver);
  CHECK(!r.ok);
  CHECK(r.reason == CheckFailure::BadCommand);
  // Without any ETX at all.
  const Bytes none(200000, 'A');
  CHECK(!check_raw(none, driver).ok);
}

TEST_CASE("splitter_keeps_a_command_across_pushes") {
  struct Collect : CommandSink {
    bool command(std::span<const uint8_t> c) override {
      got.emplace_back(c.begin(), c.end());
      return true;
    }
    std::vector<Bytes> got;
  } sink;
  CommandSplitter splitter;
  const Bytes raw = join(kCommands);
  for (uint8_t b : raw) CHECK(splitter.push(std::span<const uint8_t>(&b, 1), sink));
  CHECK(!splitter.in_command());
  CHECK(sink.got == kCommands);

  Collect sink2;
  CommandSplitter s2;
  const uint8_t esc = kEsc;
  CHECK(s2.push(std::span<const uint8_t>(&esc, 1), sink2));
  CHECK(s2.in_command());
  CHECK(sink2.got.empty());
}
