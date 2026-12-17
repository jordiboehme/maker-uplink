#include "harness.h"

#include <doctest/doctest.h>

#include <algorithm>

#include "uplink_noise.h"
#include "uplink_wire.h"

namespace uplink_test {

using namespace maker_uplink::core;

bool MemStore::load(Persisted &out) {
  out = data;
  return true;
}

bool MemStore::save(const Persisted &p) {
  data = p;
  saves++;
  return true;
}

void CountingRandom::fill(uint8_t *out, size_t len) {
  for (size_t i = 0; i < len; i++) out[i] = next_++;
}

StoredKey test_key(uint8_t n) {
  StoredKey k;
  k.key_id.fill(n);
  k.key.fill(static_cast<uint8_t>(0x80 + n));
  k.app_name = "app " + std::to_string(n);
  return k;
}

Config test_config() {
  Config c;
  c.box_id = "a1b2c3d4e5f6";
  c.name = "Workshop";
  c.firmware = "1.2.3";
  c.board = "esp32-s3";
  return c;
}

TestBox::TestBox(std::vector<StoredKey> keys, std::optional<StoredHold> hold, uint64_t start_ms, size_t slot_bytes)
    : slots(slot_bytes), now_(start_ms) {
  store.data.keys = std::move(keys);
  store.data.hold = std::move(hold);
  core_ = std::make_unique<Core>(test_config(), driver, store, random, slots, now_);
}

void TestBox::advance(uint64_t ms) {
  now_ += ms;
  core_->tick(now_);
}

void TestBox::plug() { core_->on_machine_connected(MachineInfo{0x0b4d, 0x1137, "Test plotter"}, now_); }

void TestBox::unplug() { core_->on_machine_disconnected(now_); }

void TestBox::restart() {
  core_.reset();
  core_ = std::make_unique<Core>(test_config(), driver, store, random, slots, now_);
}

// TestApp ---------------------------------------------------------------------

TestApp::TestApp(TestBox &box, bool raw) : box_(box), raw_(raw) { id_ = box_.core().on_connect(box_.now()); }

TestApp::TestApp(TestBox &box, const std::array<uint8_t, 16> &key_id, const std::array<uint8_t, 32> &psk,
                 std::vector<uint8_t> versions)
    : TestApp(box, false) {
  connect(key_id, psk, versions);
}

TestApp::TestApp(TestBox &box, const StoredKey &key) : TestApp(box, key.key_id, key.key) {}

std::unique_ptr<TestApp> TestApp::pairing(TestBox &box) {
  return std::make_unique<TestApp>(box, std::array<uint8_t, 16>{}, kPairingPsk);
}

std::unique_ptr<TestApp> TestApp::bare(TestBox &box) { return std::unique_ptr<TestApp>(new TestApp(box, true)); }

TestApp::~TestApp() { disconnect(); }

void TestApp::connect(const std::array<uint8_t, 16> &key_id, const std::array<uint8_t, 32> &psk,
                      const std::vector<uint8_t> &versions) {
  psk_ = psk;
  app_intro_ = {'M', 'K', 'U', 'P', static_cast<uint8_t>(versions.size())};
  app_intro_.insert(app_intro_.end(), versions.begin(), versions.end());
  app_intro_.insert(app_intro_.end(), key_id.begin(), key_id.end());
  send_raw(app_intro_);
}

void TestApp::send_raw(std::span<const uint8_t> bytes) {
  if (disconnected_) return;
  box_.core().on_bytes(id_, bytes, box_.now());
  pump();
}

void TestApp::send_frame(std::span<const uint8_t> frame) {
  std::vector<uint8_t> out(frame.size() + 2);
  REQUIRE(encode_frame(frame, out.data(), out.size()) == out.size());
  send_raw(out);
}

void TestApp::send_plaintext(std::span<const uint8_t> plaintext) {
  std::vector<uint8_t> cipher;
  REQUIRE(noise_.encrypt(plaintext, cipher));
  send_frame(cipher);
}

void TestApp::send_plain(uint8_t kind, std::span<const uint8_t> payload) {
  std::vector<uint8_t> plain;
  plain.reserve(payload.size() + 1);
  plain.push_back(kind);
  plain.insert(plain.end(), payload.begin(), payload.end());
  send_plaintext(plain);
}

void TestApp::send_json(const std::string &json) {
  send_plain(0x01, std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(json.data()), json.size()));
}

JsonDocument TestApp::request(const std::string &json) {
  JsonDocument doc;
  REQUIRE(!deserializeJson(doc, json));
  if (!doc["req"].is<uint32_t>()) doc["req"] = ++next_req_;
  const uint32_t req = doc["req"].as<uint32_t>();
  std::string text;
  serializeJson(doc, text);
  send_json(text);
  return take_answer(req);
}

JsonDocument TestApp::take_answer(uint32_t req) {
  JsonDocument answer;
  for (auto it = answers_.begin(); it != answers_.end(); ++it) {
    REQUIRE(!deserializeJson(answer, *it));
    if (answer["req"].as<uint32_t>() == req) {
      answers_.erase(it);
      return answer;
    }
  }
  answer.clear();
  return answer;
}

JsonDocument TestApp::hello() const {
  JsonDocument doc;
  if (!hello_.empty()) REQUIRE(!deserializeJson(doc, hello_));
  return doc;
}

JsonDocument TestApp::send_chunk(const std::string &json, const std::vector<std::vector<uint8_t>> &frames) {
  JsonDocument doc;
  REQUIRE(!deserializeJson(doc, json));
  if (!doc["req"].is<uint32_t>()) doc["req"] = ++next_req_;
  const uint32_t req = doc["req"].as<uint32_t>();
  std::string text;
  serializeJson(doc, text);
  send_json(text);
  for (const std::vector<uint8_t> &f : frames) send_plain(0x02, f);
  return take_answer(req);
}

namespace {
std::vector<JsonDocument> parse_all(std::deque<std::string> &texts) {
  std::vector<JsonDocument> out(texts.size());
  for (size_t i = 0; i < texts.size(); i++) REQUIRE(!deserializeJson(out[i], texts[i]));
  texts.clear();
  return out;
}
}  // namespace

std::vector<JsonDocument> TestApp::pushes() {
  pump();
  return parse_all(pushes_);
}

std::vector<JsonDocument> TestApp::answers() {
  pump();
  return parse_all(answers_);
}

bool TestApp::closed() const { return disconnected_ || box_.core().wants_close(id_); }

void TestApp::disconnect() {
  if (disconnected_) return;
  pump();
  box_.core().on_disconnect(id_, box_.now());
  disconnected_ = true;
}

void TestApp::pump() {
  if (disconnected_ || raw_ || stop_reading_) return;
  if (read_step_ > 0) {
    std::vector<uint8_t> buf(read_step_);
    const size_t n = box_.core().take_output(id_, buf.data(), buf.size());
    inbox_.insert(inbox_.end(), buf.begin(), buf.begin() + n);
  } else {
    uint8_t buf[4096];
    for (size_t n; (n = box_.core().take_output(id_, buf, sizeof(buf))) > 0;) {
      inbox_.insert(inbox_.end(), buf, buf + n);
    }
  }

  size_t pos = 0;
  for (;;) {
    const size_t left = inbox_.size() - pos;
    if (phase_ == Phase::Intro) {
      if (left < 7 || left < 7u + inbox_[pos + 6]) break;
      const std::vector<uint8_t> box_intro(inbox_.begin() + pos, inbox_.begin() + pos + 7 + inbox_[pos + 6]);
      pos += box_intro.size();
      if (!std::equal(box_intro.begin(), box_intro.begin() + 4, "MKUP")) garbled_ = true;
      status_ = box_intro[4];
      version_ = box_intro[5];
      box_versions_.assign(box_intro.begin() + 7, box_intro.end());
      if (status_ != 0) {
        phase_ = Phase::Refused;
        continue;
      }
      phase_ = Phase::Handshake;
      REQUIRE(noise_.start(psk_, prologue(app_intro_, box_intro)));
      std::vector<uint8_t> msg;
      REQUIRE(noise_.write_message(msg));
      inbox_.erase(inbox_.begin(), inbox_.begin() + pos);
      send_frame(msg);  // pumps again
      return;
    }
    if (phase_ == Phase::Refused) {
      if (left > 0) garbled_ = true;  // nothing may follow a refusal
      pos = inbox_.size();
      break;
    }
    if (left < 2) break;
    const size_t len = (static_cast<size_t>(inbox_[pos]) << 8) | inbox_[pos + 1];
    if (left < 2 + len) break;
    const std::span<const uint8_t> frame(inbox_.data() + pos + 2, len);
    pos += 2 + len;
    if (phase_ == Phase::Handshake) {
      if (!noise_.read_message(frame)) garbled_ = true;
      phase_ = Phase::Open;
      continue;
    }
    std::vector<uint8_t> plain;
    if (!noise_.decrypt(frame, plain) || plain.empty() || plain[0] != 0x01) {
      garbled_ = true;
      continue;
    }
    JsonDocument doc;
    if (deserializeJson(doc, reinterpret_cast<const char *>(plain.data() + 1), plain.size() - 1) ||
        !doc.is<JsonObject>() || !doc["type"].is<const char *>()) {
      garbled_ = true;
      continue;
    }
    const std::string type = doc["type"].as<std::string>();
    std::string text(reinterpret_cast<const char *>(plain.data() + 1), plain.size() - 1);
    if (hello_.empty()) {
      if (type != "hello") garbled_ = true;
      hello_ = std::move(text);
      continue;
    }
    order_.push_back(type);
    if (type == "ok" || type == "error") {
      if (!doc["req"].is<uint32_t>()) garbled_ = true;
      answers_.push_back(std::move(text));
    } else {
      pushes_.push_back(std::move(text));
    }
  }
  inbox_.erase(inbox_.begin(), inbox_.begin() + pos);
}

std::string hold_json(const std::string &holder_id, const std::string &job, bool take_over) {
  JsonDocument doc;
  doc["type"] = "hold";
  doc["job_id"] = job;
  doc["job_name"] = "Job " + job;
  doc["holder_id"] = holder_id;
  doc["holder_name"] = "App " + holder_id;
  if (take_over) doc["take_over"] = true;
  std::string out;
  serializeJson(doc, out);
  return out;
}

}  // namespace uplink_test
