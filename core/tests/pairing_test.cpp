// Pairing with ML-KEM, keys and the button (protocol.md "Pairing", "App
// requests" and "Holding").
#include <doctest/doctest.h>

#include <mlkem_native.h>
#include <sodium.h>

#include <algorithm>
#include <initializer_list>
#include <string>
#include <vector>

#include "harness.h"
#include "uplink_kem.h"
#include "vectors.h"

using namespace maker_uplink::core;
using namespace uplink_test;

TEST_SUITE_BEGIN("pairing");

namespace {

constexpr uint64_t kWindow = 2 * 60 * 1000;

void check_code(const JsonDocument &answer, const char *code) {
  CAPTURE(answer.as<std::string>());
  CHECK(answer["type"] == "error");
  CHECK(answer["code"] == code);
}

// The app's side of ML-KEM: a key pair made with mlkem-native.
struct AppKem {
  std::vector<uint8_t> ek = std::vector<uint8_t>(MLKEM1024_PUBLICKEYBYTES);
  std::vector<uint8_t> dk = std::vector<uint8_t>(MLKEM1024_SECRETKEYBYTES);
};

AppKem keygen(uint8_t n) {
  AppKem k;
  std::vector<uint8_t> seed(64, n);
  REQUIRE(uplink_mlkem_keypair_derand(k.ek.data(), k.dk.data(), seed.data()) == 0);
  return k;
}

std::string b64(std::span<const uint8_t> bin) {
  std::string out(sodium_base64_encoded_len(bin.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
  sodium_bin2base64(out.data(), out.size(), bin.data(), bin.size(), sodium_base64_VARIANT_ORIGINAL);
  out.resize(out.size() - 1);  // the terminating zero
  return out;
}

std::vector<uint8_t> unb64(const std::string &text) {
  std::vector<uint8_t> out(text.size());
  size_t len = 0;
  REQUIRE(sodium_base642bin(out.data(), out.size(), text.data(), text.size(), nullptr, &len, nullptr,
                            sodium_base64_VARIANT_ORIGINAL) == 0);
  out.resize(len);
  return out;
}

std::string pair_json(const std::string &ek_b64, const std::string &app_name = "FlatCraft") {
  JsonDocument doc;
  doc["type"] = "pair";
  doc["app_name"] = app_name;
  doc["kem"] = "ML-KEM-1024";
  doc["ek"] = ek_b64;
  std::string out;
  serializeJson(doc, out);
  return out;
}

std::string pair_json(const AppKem &kem) { return pair_json(b64(kem.ek)); }

std::vector<std::string> types(const std::vector<JsonDocument> &docs) {
  std::vector<std::string> out;
  for (const JsonDocument &d : docs) out.push_back(d["type"].as<std::string>());
  return out;
}

// Moves the clock on in 10 s steps; each app sends a keepalive state. The
// pushes that came meanwhile are kept in each app.
void keep_alive(TestBox &box, std::initializer_list<TestApp *> apps, uint64_t ms) {
  for (uint64_t done = 0; done < ms; done += 10000) {
    box.advance(std::min<uint64_t>(10000, ms - done));
    for (TestApp *app : apps) REQUIRE(app->request(R"({"type":"state"})")["type"] == "ok");
  }
}

// The key the app derives from `paired`.
StoredKey app_key(const TestApp &app, const AppKem &kem, const JsonDocument &paired) {
  const std::vector<uint8_t> ct = unb64(paired["ct"].as<std::string>());
  const std::vector<uint8_t> box_random = unb64(paired["box_random"].as<std::string>());
  REQUIRE(ct.size() == kKemCtBytes);
  REQUIRE(box_random.size() == 32);
  std::array<uint8_t, 32> ss{};
  REQUIRE(uplink_mlkem_dec(ss.data(), ct.data(), kem.dk.data()) == 0);
  const std::array<uint8_t, 32> h = app.handshake_hash();
  REQUIRE(h != std::array<uint8_t, 32>{});
  StoredKey k;
  k.key = pairing_key(h, ss, std::span<const uint8_t, 32>(box_random.data(), 32), kem.ek, ct);
  const std::vector<uint8_t> id = hex_decode(paired["key_id"].as<std::string>());
  REQUIRE(id.size() == 16);
  std::copy(id.begin(), id.end(), k.key_id.begin());
  return k;
}

// Opens the window, connects a pairing app and sends a valid pair. The app
// then waits for the press.
std::unique_ptr<TestApp> waiting_pair(TestBox &box, const AppKem &kem) {
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  REQUIRE(app->request(pair_json(kem))["type"] == "ok");
  REQUIRE(types(app->pushes()) == std::vector<std::string>{"pair_wait"});
  return app;
}

const char *kWait = R"({"type":"waiting","wait_id":"w1","job":"Box lid","step":"Load the mat","actions":["continue"]})";

}  // namespace

TEST_CASE("pair_flow_gives_the_key_the_app_derives") {
  TestBox box({});
  const AppKem kem = keygen(1);
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  CHECK(app->request(pair_json(kem))["type"] == "ok");
  CHECK(app->order() == std::vector<std::string>{"ok", "pair_wait"});
  CHECK(types(app->pushes()) == std::vector<std::string>{"pair_wait"});
  CHECK(box.store.saves == 0);

  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"paired"});
  CHECK(pushes[0]["key_id"].as<std::string>().size() == 32);
  const StoredKey key = app_key(*app, kem, pushes[0]);

  CHECK(box.store.saves == 1);
  REQUIRE(box.store.data.keys.size() == 1);
  CHECK(box.store.data.keys[0].key_id == key.key_id);
  CHECK(box.store.data.keys[0].key == key.key);
  CHECK(box.store.data.keys[0].app_name == "FlatCraft");
  CHECK(box.core().snapshot().key_count == 1);

  // The app checks the key with a keyed connection.
  TestApp keyed(box, key);
  CHECK(keyed.intro_status() == 0);
  REQUIRE(keyed.open());
  CHECK(keyed.request(R"({"type":"state"})")["type"] == "ok");
  CHECK(!keyed.garbled());
  CHECK(!app->garbled());
}

TEST_CASE("pair_without_kem_gets_kem") {
  TestBox box({});
  const AppKem kem = keygen(1);
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  JsonDocument doc;
  doc["type"] = "pair";
  doc["app_name"] = "FlatCraft";
  doc["ek"] = b64(kem.ek);
  check_code(app->request(doc.as<std::string>()), "kem");
  // A missing app_name or a field of the wrong type comes first.
  check_code(app->request(R"({"type":"pair","kem":"X","ek":"AAAA"})"), "bad_request");
  check_code(app->request(R"({"type":"pair","app_name":"a","kem":1024,"ek":"AAAA"})"), "bad_request");
  CHECK(app->pushes().empty());
  CHECK(!app->closed());
}

TEST_CASE("pair_with_other_kem_gets_kem") {
  TestBox box({});
  const AppKem kem = keygen(1);
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  for (const char *name : {"ML-KEM-768", "ml-kem-1024", "", "X25519"}) {
    CAPTURE(name);
    JsonDocument doc;
    doc["type"] = "pair";
    doc["app_name"] = "FlatCraft";
    doc["kem"] = name;
    doc["ek"] = b64(kem.ek);
    check_code(app->request(doc.as<std::string>()), "kem");
  }
  CHECK(app->pushes().empty());
  // A good one still works afterwards.
  CHECK(app->request(pair_json(kem))["type"] == "ok");
}

TEST_CASE("pair_with_bad_ek_gets_kem") {
  TestBox box({});
  const AppKem kem = keygen(1);
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);

  std::vector<uint8_t> bad_coefficient = kem.ek;
  bad_coefficient[0] = 0x01;  // the first coefficient is q (3329)
  bad_coefficient[1] = static_cast<uint8_t>((bad_coefficient[1] & 0xf0) | 0x0d);
  const std::string good = b64(kem.ek);
  std::string unpadded = good;
  while (!unpadded.empty() && unpadded.back() == '=') unpadded.pop_back();
  const std::vector<std::string> bad = {
      b64(bad_coefficient),
      b64(std::span<const uint8_t>(kem.ek).first(kKemEkBytes - 1)),
      b64(std::vector<uint8_t>(kKemEkBytes + 3, 0)),
      "",
      "!!!!",
      good + "AAAA",
      good + " ",
      "-" + good.substr(1),
      unpadded,
  };
  REQUIRE(unpadded != good);
  for (const std::string &ek : bad) {
    CAPTURE(ek.substr(0, 16));
    check_code(app->request(pair_json(ek)), "kem");
  }
  // A missing ek.
  check_code(app->request(R"({"type":"pair","app_name":"FlatCraft","kem":"ML-KEM-1024"})"), "kem");
  CHECK(app->pushes().empty());
  CHECK(box.store.saves == 0);
}

TEST_CASE("pair_on_keyed_connection_gets_bad_request") {
  TestBox box;
  box.core().on_press(Press::Long, box.now());
  TestApp app(box, test_key(1));
  check_code(app.request(pair_json(keygen(1))), "bad_request");
  CHECK(app.pushes().empty());
}

TEST_CASE("second_pair_while_waiting_gets_state") {
  TestBox box({});
  const AppKem kem = keygen(1);
  auto app = waiting_pair(box, kem);
  check_code(app->request(pair_json(keygen(2))), "state");
  CHECK(app->pushes().empty());
  // The first one still waits, and the press confirms it.
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"paired"});
  app_key(*app, kem, pushes[0]);  // decapsulates with the first key
  CHECK(box.store.data.keys.size() == 1);
}

TEST_CASE("window_closes_after_2_minutes_with_pair_failed_timeout") {
  TestBox box({});
  const AppKem kem = keygen(1);
  auto app = waiting_pair(box, kem);
  keep_alive(box, {app.get()}, kWindow - 1);
  CHECK(app->pushes().empty());
  CHECK(box.core().snapshot().pairing_open);
  box.advance(1);
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"pair_failed"});
  CHECK(pushes[0]["reason"] == "timeout");
  CHECK(!box.core().snapshot().pairing_open);
  // The window ended: the pairing connection closes after the pair_failed.
  CHECK(app->closed());
  CHECK(!app->garbled());
  // The press has nothing to confirm now.
  box.core().on_press(Press::Short, box.now());
  CHECK(app->pushes().empty());
  CHECK(box.store.saves == 0);
  CHECK(box.store.data.keys.empty());
}

TEST_CASE("press_after_the_window_ran_out_does_not_confirm") {
  // The press comes before the tick that would close the window.
  TestBox box({});
  auto app = waiting_pair(box, keygen(1));
  box.core().on_press(Press::Short, box.now() + kWindow);
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"pair_failed"});
  CHECK(pushes[0]["reason"] == "timeout");
  CHECK(app->closed());
  CHECK(box.store.data.keys.empty());
}

TEST_CASE("ninth_pairing_gets_pair_failed_full_at_once") {
  std::vector<StoredKey> keys;
  for (uint8_t n = 1; n <= 8; n++) keys.push_back(test_key(n));
  TestBox box(keys);
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  CHECK(app->request(pair_json(keygen(1)))["type"] == "ok");
  CHECK(app->order() == std::vector<std::string>{"ok", "pair_failed"});
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes[0]["reason"] == "full");
  CHECK(app->closed());
  // Nothing waits for the press.
  box.core().on_press(Press::Short, box.now());
  CHECK(app->pushes().empty());
  CHECK(box.store.saves == 0);
  CHECK(box.store.data.keys.size() == 8);
}

TEST_CASE("pair_after_window_closed_gets_pair_failed_closed") {
  // The pair comes after the window ran out, before the tick that would see
  // it.
  TestBox box({});
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  keep_alive(box, {app.get()}, kWindow - 10000);
  app->pushes();
  box.skip(10000);
  CHECK(app->request(pair_json(keygen(1)))["type"] == "ok");
  CHECK(app->order().back() == "pair_failed");
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"pair_failed"});
  CHECK(pushes[0]["reason"] == "closed");
  CHECK(app->closed());
  CHECK(!app->garbled());
  box.core().on_press(Press::Short, box.now());
  CHECK(app->pushes().empty());
  CHECK(box.store.data.keys.empty());
}

TEST_CASE("window_end_closes_a_pairing_connection_without_a_pair") {
  TestBox box({});
  box.core().on_press(Press::Long, box.now());
  auto app = TestApp::pairing(box);
  REQUIRE(app->open());
  keep_alive(box, {app.get()}, kWindow - 1);
  CHECK(!app->closed());
  app->pushes();
  box.advance(1);
  CHECK(app->closed());
  CHECK(app->pushes().empty());
  CHECK(box.core().snapshot().connections == 0);
  // A new pairing connection works in the next window.
  app.reset();
  box.core().on_press(Press::Long, box.now());
  auto next = TestApp::pairing(box);
  REQUIRE(next->open());
  const AppKem kem = keygen(2);
  CHECK(next->request(pair_json(kem))["type"] == "ok");
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = next->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"pair_wait", "paired"});
  app_key(*next, kem, pushes[1]);
  CHECK(box.store.data.keys.size() == 1);
}

TEST_CASE("window_closes_after_a_pairing_worked") {
  TestBox box({});
  auto app = waiting_pair(box, keygen(1));
  box.core().on_press(Press::Short, box.now());
  CHECK(types(app->pushes()) == std::vector<std::string>{"paired"});
  CHECK(!box.core().snapshot().pairing_open);
  // The pairing connection closes after `paired` went out.
  CHECK(app->closed());
  CHECK(!app->garbled());
  CHECK(box.core().snapshot().connections == 0);

  app->disconnect();
  auto late = TestApp::pairing(box);
  CHECK(late->intro_status() == 3);
  CHECK(box.store.data.keys.size() == 1);
  CHECK(box.store.saves == 1);
}

TEST_CASE("pending_pair_of_a_closed_connection_is_dropped") {
  TestBox box({test_key(1)});
  TestApp holder(box, test_key(1));
  REQUIRE(holder.request(hold_json("h1"))["type"] == "ok");
  REQUIRE(holder.request(kWait)["type"] == "ok");
  auto app = waiting_pair(box, keygen(1));
  app->disconnect();
  box.advance(1000);
  holder.pushes();
  // The press goes on to the event.
  box.core().on_press(Press::Short, box.now());
  CHECK(types(holder.pushes()) == std::vector<std::string>{"event"});
  CHECK(box.store.data.keys.size() == 1);
  CHECK(box.store.saves == 1);  // the hold only
  // The window stays open: another app may pair.
  auto again = TestApp::pairing(box);
  CHECK(again->intro_status() == 0);
}

TEST_CASE("wipe_press_removes_all_keys") {
  TestBox box;
  TestApp keyed(box, test_key(1));
  REQUIRE(keyed.open());
  box.core().on_press(Press::Wipe, box.now());
  CHECK(box.store.saves == 1);
  CHECK(box.store.data.keys.empty());
  CHECK(box.core().snapshot().key_count == 0);
  for (uint8_t n = 1; n <= 3; n++) {
    TestApp app(box, test_key(n));
    CHECK(app.intro_status() == 2);
  }
  // Nothing left to remove: no write to the flash.
  box.core().on_press(Press::Wipe, box.now());
  CHECK(box.store.saves == 1);
}

TEST_CASE("wipe_closes_keyed_connections") {
  // A wipe takes access away: no session with a removed key goes on.
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  box.core().on_press(Press::Long, box.now());
  auto pairing = TestApp::pairing(box);
  REQUIRE(a.open());
  REQUIRE(b.open());
  REQUIRE(pairing->open());
  box.core().on_press(Press::Wipe, box.now());
  CHECK(a.closed());
  CHECK(b.closed());
  CHECK(a.pushes().empty());
  CHECK(!a.garbled());
  // The pairing connection closes too: the window is closed.
  CHECK(pairing->closed());
  CHECK(!pairing->garbled());
  CHECK(box.core().snapshot().connections == 0);
}

TEST_CASE("wipe_drops_waiting_pair_and_closes_window") {
  // A pair sent before the wipe must not get a key after it.
  TestBox box({});
  auto app = waiting_pair(box, keygen(1));
  box.core().on_press(Press::Wipe, box.now());
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"pair_failed"});
  CHECK(pushes[0]["reason"] == "closed");
  CHECK(!box.core().snapshot().pairing_open);
  // The connection closes after the pair_failed.
  CHECK(app->closed());
  CHECK(!app->garbled());
  box.core().on_press(Press::Short, box.now());
  CHECK(app->pushes().empty());
  CHECK(box.store.data.keys.empty());
  CHECK(box.store.saves == 0);
  auto late = TestApp::pairing(box);
  CHECK(late->intro_status() == 3);
  late.reset();
  app.reset();
  // The next window pairs as usual.
  const AppKem kem = keygen(3);
  auto next = waiting_pair(box, kem);
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> after = next->pushes();
  REQUIRE(types(after) == std::vector<std::string>{"paired"});
  app_key(*next, kem, after[0]);
  CHECK(box.store.data.keys.size() == 1);
}

TEST_CASE("unpair_closes_every_connection_with_that_key") {
  TestBox box;
  TestApp a1(box, test_key(1));
  TestApp a2(box, test_key(1));
  TestApp b(box, test_key(2));
  CHECK(a1.request(R"({"type":"unpair"})")["type"] == "ok");
  CHECK(a1.closed());
  CHECK(a2.closed());
  CHECK(!a2.garbled());
  CHECK(!b.closed());
  CHECK(b.request(R"({"type":"state"})")["type"] == "ok");
  CHECK(box.core().snapshot().connections == 1);
}

TEST_CASE("unpair_deletes_this_key_and_closes") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  const JsonDocument answer = b.request(R"({"type":"unpair"})");
  CHECK(answer["type"] == "ok");
  CHECK(b.closed());
  CHECK(!a.closed());
  CHECK(box.store.saves == 1);
  REQUIRE(box.store.data.keys.size() == 2);
  CHECK(box.store.data.keys[0].key_id == test_key(1).key_id);
  CHECK(box.store.data.keys[1].key_id == test_key(3).key_id);
  TestApp again(box, test_key(2));
  CHECK(again.intro_status() == 2);
  TestApp other(box, test_key(3));
  CHECK(other.open());
}

TEST_CASE("short_press_sends_event_to_holder_only") {
  TestBox box;
  TestApp a(box, test_key(1));
  TestApp b(box, test_key(2));
  REQUIRE(a.request(hold_json("h1"))["type"] == "ok");
  REQUIRE(a.request(kWait)["type"] == "ok");
  box.advance(1000);
  a.pushes();
  b.pushes();
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = a.pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"event"});
  CHECK(pushes[0]["source"] == "button");
  CHECK(pushes[0]["action"] == "continue");
  CHECK(pushes[0]["wait_id"] == "w1");
  CHECK(b.pushes().empty());

  // A wait without a wait_id: the press does nothing.
  REQUIRE(a.request(R"({"type":"waiting","wait_id":null,"job":"j","step":"s","actions":["continue"]})")["type"] ==
          "ok");
  box.advance(2000);
  a.pushes();
  box.core().on_press(Press::Short, box.now());
  CHECK(a.pushes().empty());

  // The holder's connection is gone: nobody gets the event.
  REQUIRE(a.request(kWait)["type"] == "ok");
  box.advance(2000);
  a.disconnect();
  b.pushes();
  box.core().on_press(Press::Short, box.now());
  CHECK(b.pushes().empty());
}

TEST_CASE("press_in_first_second_of_a_new_wait_sends_no_event") {
  TestBox box;
  TestApp a(box, test_key(1));
  REQUIRE(a.request(hold_json("h1"))["type"] == "ok");
  REQUIRE(a.request(kWait)["type"] == "ok");
  box.advance(999);
  a.pushes();
  box.core().on_press(Press::Short, box.now());
  CHECK(a.pushes().empty());
  box.advance(1);
  box.core().on_press(Press::Short, box.now());
  CHECK(types(a.pushes()) == std::vector<std::string>{"event"});

  // A wait that replaces it starts the dead time again.
  REQUIRE(a.request(R"({"type":"waiting","wait_id":"w2","job":"j","step":"s","actions":["continue"]})")["type"] ==
          "ok");
  box.advance(999);
  a.pushes();
  box.core().on_press(Press::Short, box.now());
  CHECK(a.pushes().empty());
  box.advance(1);
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = a.pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"event"});
  CHECK(pushes[0]["wait_id"] == "w2");
}

TEST_CASE("pending_pair_wins_over_event") {
  TestBox box({test_key(1)});
  TestApp holder(box, test_key(1));
  REQUIRE(holder.request(hold_json("h1"))["type"] == "ok");
  REQUIRE(holder.request(kWait)["type"] == "ok");
  box.advance(1000);
  auto app = waiting_pair(box, keygen(1));
  holder.pushes();

  box.core().on_press(Press::Short, box.now());
  CHECK(types(app->pushes()) == std::vector<std::string>{"paired"});
  CHECK(holder.pushes().empty());

  box.core().on_press(Press::Short, box.now());
  CHECK(types(holder.pushes()) == std::vector<std::string>{"event"});
  CHECK(app->pushes().empty());
}

TEST_CASE("event_waits_until_the_chunk_is_read") {
  // While the box reads a chunk's data frames it sends that app nothing.
  TestBox box;
  TestApp a(box, test_key(1));
  REQUIRE(a.request(hold_json("h1"))["type"] == "ok");
  REQUIRE(a.request(kWait)["type"] == "ok");
  box.advance(1000);
  a.pushes();
  const size_t before = a.order().size();
  a.send_json(R"({"type":"chunk","req":50,"run_id":"r","index":0,"size":9,"packed_size":65519,"sha256":"aa"})");
  a.send_plain(0x02, std::vector<uint8_t>(65518, 7));
  box.core().on_press(Press::Short, box.now());
  CHECK(a.pushes().empty());
  CHECK(a.order().size() == before);
  a.send_plain(0x02, std::vector<uint8_t>(1, 7));
  const std::vector<std::string> order(a.order().begin() + static_cast<std::ptrdiff_t>(before), a.order().end());
  CHECK(order == std::vector<std::string>{"error", "event"});
}

TEST_CASE("box_random_and_key_id_come_from_random") {
  // A fresh box: CountingRandom gives 1, 2, 3, ... The box draws box_random,
  // then key_id, then the ML-KEM m.
  TestBox box({});
  const AppKem kem = keygen(1);
  auto app = waiting_pair(box, kem);
  box.core().on_press(Press::Short, box.now());
  const std::vector<JsonDocument> pushes = app->pushes();
  REQUIRE(types(pushes) == std::vector<std::string>{"paired"});

  std::vector<uint8_t> box_random(32);
  for (size_t i = 0; i < 32; i++) box_random[i] = static_cast<uint8_t>(1 + i);
  CHECK(pushes[0]["box_random"] == b64(box_random));
  CHECK(pushes[0]["key_id"] == "2122232425262728292a2b2c2d2e2f30");

  std::array<uint8_t, 32> m{};
  for (size_t i = 0; i < 32; i++) m[i] = static_cast<uint8_t>(0x31 + i);
  std::vector<uint8_t> ct;
  std::array<uint8_t, 32> ss{};
  REQUIRE(kem_encaps(kem.ek, m, ct, ss));
  CHECK(pushes[0]["ct"] == b64(ct));
  const StoredKey key = app_key(*app, kem, pushes[0]);
  CHECK(box.store.data.keys.at(0).key == key.key);
}

TEST_SUITE_END();
