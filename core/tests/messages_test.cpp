#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "uplink_messages.h"
#include "vectors.h"

using namespace maker_uplink::core;
using namespace uplink_test;

namespace {

std::span<const uint8_t> bytes_of(const std::string &s) {
  return {reinterpret_cast<const uint8_t *>(s.data()), s.size()};
}

std::string dump(JsonVariantConst v) {
  std::string out;
  serializeJson(v, out);
  return out;
}

std::optional<std::string> opt_str(JsonVariantConst v) {
  if (v.isNull()) return std::nullopt;
  return v.as<std::string>();
}

HolderView holder_from(JsonObjectConst o) {
  return {o["job_id"].as<std::string>(), o["job_name"].as<std::string>(), o["holder_name"].as<std::string>()};
}

BoxState state_from_name(const std::string &name) {
  for (BoxState s : {BoxState::NoMachine, BoxState::Idle, BoxState::Loaded, BoxState::Running, BoxState::Stalled,
                     BoxState::Paused, BoxState::Sent, BoxState::Done, BoxState::Failed, BoxState::Stopped}) {
    if (name == state_name(s)) return s;
  }
  FAIL("unknown state name " << name);
  return BoxState::Idle;
}

ErrorCode code_from_name(const std::string &name) {
  for (ErrorCode c : {ErrorCode::BadRequest, ErrorCode::UnknownType, ErrorCode::State, ErrorCode::Busy,
                      ErrorCode::NotHolder, ErrorCode::ChunkCheck, ErrorCode::RunCheck, ErrorCode::Kind,
                      ErrorCode::UnknownRun, ErrorCode::Update, ErrorCode::Kem}) {
    if (name == error_code_name(c)) return c;
  }
  FAIL("unknown error code " << name);
  return ErrorCode::BadRequest;
}

StateView state_from(JsonObjectConst o) {
  StateView s;
  s.state = state_from_name(o["state"].as<std::string>());
  s.run_id = opt_str(o["run_id"]);
  s.run_name = opt_str(o["run_name"]);
  s.bytes_total = o["bytes_total"].as<uint64_t>();
  s.bytes_sent = o["bytes_sent"].as<uint64_t>();
  s.chunks_total = o["chunks_total"].as<uint32_t>();
  if (!o["chunk_next"].isNull()) s.chunk_next = o["chunk_next"].as<uint32_t>();
  s.reason = opt_str(o["reason"]);
  if (!o["holder"].isNull()) s.holder = holder_from(o["holder"]);
  if (!o["waiting"].isNull()) {
    JsonObjectConst w = o["waiting"];
    WaitView wv;
    wv.wait_id = opt_str(w["wait_id"]);
    wv.job = w["job"].as<std::string>();
    wv.step = w["step"].as<std::string>();
    for (JsonVariantConst a : w["actions"].as<JsonArrayConst>()) wv.actions.push_back(a.as<std::string>());
    s.waiting = wv;
  }
  return s;
}

// Encodes a box message from the vector with the codec. Returns the JSON text.
std::string encode_box_message(JsonObjectConst m) {
  const std::string type = m["type"].as<std::string>();
  if (type == "hello") {
    HelloView h;
    h.box_id = m["box"]["id"].as<std::string>();
    h.box_name = m["box"]["name"].as<std::string>();
    h.firmware = m["box"]["firmware"].as<std::string>();
    h.board = m["box"]["board"].as<std::string>();
    h.slots = m["limits"]["slots"].as<uint32_t>();
    h.slot_bytes = m["limits"]["slot_bytes"].as<uint64_t>();
    h.chunk_max_bytes = m["limits"]["chunk_max_bytes"].as<uint64_t>();
    h.driver_name = m["driver"]["name"].as<std::string>();
    h.machine_connected = m["machine"]["connected"].as<bool>();
    if (!m["machine"]["vendor"].isNull()) h.vendor = m["machine"]["vendor"].as<uint16_t>();
    if (!m["machine"]["product"].isNull()) h.product = m["machine"]["product"].as<uint16_t>();
    h.machine_name = opt_str(m["machine"]["name"]);
    h.state = state_from(m["state"]);
    return encode_hello(h);
  }
  if (type == "state") return encode_state(state_from(m));
  if (type == "want") return encode_want(m["run_id"].as<std::string>(), m["index"].as<uint32_t>());
  if (type == "event") {
    return encode_event(m["source"].as<std::string>(), m["action"].as<std::string>(), m["wait_id"].as<std::string>());
  }
  if (type == "pair_wait") return encode_pair_wait();
  if (type == "paired") {
    return encode_paired(m["key_id"].as<std::string>(), m["box_random"].as<std::string>(), m["ct"].as<std::string>());
  }
  if (type == "pair_failed") return encode_pair_failed(m["reason"].as<std::string>());
  if (type == "ok") {
    OkExtras extras;
    StateView sv;
    if (!m["state"].isNull()) {
      sv = state_from(m["state"]);
      extras.state = &sv;
    }
    if (m["available"].is<const char *>()) {
      extras.has_available = true;
      extras.available = m["available"].as<std::string>();
    }
    extras.duplicate = m["duplicate"].as<bool>();
    return encode_ok(m["req"].as<uint32_t>(), extras);
  }
  if (type == "error") {
    BusyInfo busy;
    const bool is_busy = !m["holder"].isNull();
    if (is_busy) {
      busy.holder = holder_from(m["holder"]);
      if (!m["away_s"].isNull()) busy.away_s = m["away_s"].as<uint64_t>();
    }
    return encode_error(m["req"].as<uint32_t>(), code_from_name(m["code"].as<std::string>()),
                        m["message"].as<std::string>(), is_busy ? &busy : nullptr);
  }
  FAIL("box message type not covered: " << type);
  return "";
}

RequestType request_type_of(const std::string &t) {
  static const struct {
    const char *n;
    RequestType t;
  } kTable[] = {{"state", RequestType::State},   {"pair", RequestType::Pair},       {"unpair", RequestType::Unpair},
                {"hold", RequestType::Hold},     {"release", RequestType::Release}, {"upload", RequestType::Upload},
                {"chunk", RequestType::Chunk},   {"start", RequestType::Start},     {"pause", RequestType::Pause},
                {"resume", RequestType::Resume}, {"stop", RequestType::Stop},       {"waiting", RequestType::Waiting},
                {"update", RequestType::Update}, {"reset_done", RequestType::ResetDone},
                {"machine_stopped", RequestType::MachineStopped}};
  for (const auto &e : kTable) {
    if (t == e.n) return e.t;
  }
  FAIL("request type not covered: " << t);
  return RequestType::Unknown;
}

std::string str(JsonObjectConst m, const char *k) {
  return m[k].as<std::string>();
}

void check_fields(const ParsedRequest &p, JsonObjectConst m) {
  CHECK(p.req == m["req"].as<uint32_t>());
  switch (p.type) {
    case RequestType::State:
    case RequestType::Unpair:
      break;
    case RequestType::Pair:
      CHECK(p.app_name == str(m, "app_name"));
      CHECK(p.kem == str(m, "kem"));
      CHECK(p.ek == str(m, "ek"));
      break;
    case RequestType::Hold:
      CHECK(p.job_id == str(m, "job_id"));
      CHECK(p.job_name == str(m, "job_name"));
      CHECK(p.holder_id == str(m, "holder_id"));
      CHECK(p.holder_name == str(m, "holder_name"));
      CHECK(p.take_over == m["take_over"].as<bool>());
      break;
    case RequestType::Release:
      CHECK(p.job_id == str(m, "job_id"));
      CHECK(p.holder_id == str(m, "holder_id"));
      break;
    case RequestType::Upload:
      CHECK(p.run_id == str(m, "run_id"));
      CHECK(p.name == str(m, "name"));
      CHECK(p.kind == str(m, "kind"));
      CHECK(p.size == m["size"].as<uint64_t>());
      CHECK(p.sha256 == str(m, "sha256"));
      CHECK(p.chunks == m["chunks"].as<uint32_t>());
      break;
    case RequestType::Chunk:
      CHECK(p.run_id == str(m, "run_id"));
      CHECK(p.index == m["index"].as<uint32_t>());
      CHECK(p.size == m["size"].as<uint64_t>());
      CHECK(p.packed_size == m["packed_size"].as<uint64_t>());
      CHECK(p.sha256 == str(m, "sha256"));
      break;
    case RequestType::Start:
    case RequestType::Pause:
    case RequestType::Resume:
    case RequestType::Stop:
    case RequestType::ResetDone:
    case RequestType::MachineStopped:
      CHECK(p.run_id == str(m, "run_id"));
      break;
    case RequestType::Waiting: {
      CHECK(p.wait_id == opt_str(m["wait_id"]));
      CHECK(p.job == str(m, "job"));
      CHECK(p.step == str(m, "step"));
      JsonArrayConst actions = m["actions"];
      REQUIRE(p.actions.size() == actions.size());
      for (size_t i = 0; i < actions.size(); i++) CHECK(p.actions[i] == actions[i].as<std::string>());
      break;
    }
    case RequestType::Update:
      CHECK(p.action == str(m, "action"));
      break;
    case RequestType::Unknown:
      FAIL("unknown type");
  }
}

ParsedRequest parse_text(const std::string &s) {
  return parse_request(bytes_of(s));
}

}  // namespace

TEST_CASE("message vectors: app requests parse, box messages encode to equal JSON") {
  JsonDocument doc = load_vector("messages.json");
  size_t app = 0, box = 0;
  for (JsonObject entry : doc.as<JsonArray>()) {
    const std::string name = entry["name"].as<std::string>();
    const std::string direction = entry["direction"].as<std::string>();
    CAPTURE(name);
    JsonObjectConst m = entry["message"];
    if (direction == "app") {
      app++;
      const std::string text = dump(m);
      const ParsedRequest p = parse_text(text);
      REQUIRE(p.status == ParseStatus::Ok);
      CHECK(p.type == request_type_of(m["type"].as<std::string>()));
      check_fields(p, m);
    } else {
      REQUIRE(direction == "box");
      box++;
      const std::string text = encode_box_message(m);
      JsonDocument encoded = parse_json(text);
      CHECK_MESSAGE(json_equal(encoded, m), "got " << text << " want " << dump(m));
    }
  }
  CHECK(app == 18);
  CHECK(box > 20);
}

TEST_CASE("unknown_fields_are_ignored") {
  const ParsedRequest p = parse_text(R"({"type":"start","req":8,"run_id":"r","future":{"a":[1,2]},"x":null})");
  CHECK(p.status == ParseStatus::Ok);
  CHECK(p.type == RequestType::Start);
  CHECK(p.run_id == "r");
}

TEST_CASE("wrong_field_type_is_bad_request") {
  const ParsedRequest p = parse_text(
      R"({"type":"chunk","req":7,"run_id":"r","index":"3","size":300,"packed_size":120,"sha256":"aa"})");
  CHECK(p.status == ParseStatus::BadRequest);
  CHECK(p.req == 7);
  // packed_size is still known, so the caller can skip the data frames.
  CHECK(p.packed_size == 120);

  CHECK(parse_text(R"({"type":"start","req":1,"run_id":5})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"start","req":1})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"hold","req":1,"job_id":"a","job_name":"b","holder_id":"c","holder_name":"d","take_over":"yes"})")
            .status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"waiting","req":1,"wait_id":"w","job":"j","step":"s","actions":[1]})").status ==
        ParseStatus::BadRequest);
}

TEST_CASE("chunk without a packed_size number has no packed_size") {
  const ParsedRequest p = parse_text(R"({"type":"chunk","req":7,"run_id":"r","index":0,"size":3,"sha256":"aa"})");
  CHECK(p.status == ParseStatus::BadRequest);
  CHECK(!p.packed_size.has_value());
  const ParsedRequest q =
      parse_text(R"({"type":"chunk","req":7,"run_id":"r","index":0,"size":3,"packed_size":"9","sha256":"aa"})");
  CHECK(q.status == ParseStatus::BadRequest);
  CHECK(!q.packed_size.has_value());
}

TEST_CASE("u64_above_2_pow_32_round_trips") {
  const ParsedRequest p = parse_text(
      R"({"type":"upload","req":6,"run_id":"r","name":"n","kind":"stream","size":5000000000,"sha256":"aa","chunks":4})");
  REQUIRE(p.status == ParseStatus::Ok);
  CHECK(p.size == 5000000000ULL);

  const ParsedRequest big = parse_text(
      R"({"type":"chunk","req":7,"run_id":"r","index":0,"size":3,"packed_size":18446744073709551615,"sha256":"aa"})");
  REQUIRE(big.status == ParseStatus::Ok);
  CHECK(big.packed_size == 18446744073709551615ULL);

  // 2^64 is not a u64.
  const ParsedRequest over = parse_text(
      R"({"type":"chunk","req":7,"run_id":"r","index":0,"size":3,"packed_size":18446744073709551616,"sha256":"aa"})");
  CHECK(over.status == ParseStatus::BadRequest);
  CHECK(!over.packed_size.has_value());

  // u32 fields refuse a number above 2^32 - 1 and a negative number.
  CHECK(parse_text(R"({"type":"state","req":4294967296})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"state","req":-1})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"state","req":4294967295})").req == 4294967295u);

  StateView s;
  s.bytes_total = 5000000000ULL;
  s.bytes_sent = 18446744073709551615ULL;
  JsonDocument out = parse_json(encode_state(s));
  CHECK(out["bytes_total"].as<uint64_t>() == 5000000000ULL);
  CHECK(out["bytes_sent"].as<uint64_t>() == 18446744073709551615ULL);
}

TEST_CASE("json_over_65519_bytes_is_refused") {
  const std::string head = R"({"type":"state","req":1,"pad":")";
  const std::string tail = R"("})";
  auto make = [&](size_t total) {
    return head + std::string(total - head.size() - tail.size(), 'a') + tail;
  };
  const std::string ok = make(65519);
  REQUIRE(ok.size() == 65519);
  CHECK(parse_text(ok).status == ParseStatus::Ok);
  const std::string big = make(65520);
  REQUIRE(big.size() == 65520);
  const ParsedRequest p = parse_text(big);
  CHECK(p.status == ParseStatus::Unreadable);
  CHECK(!p.req.has_value());
}

TEST_CASE("missing_req_is_bad_request_without_req") {
  const ParsedRequest p = parse_text(R"({"type":"state"})");
  CHECK(p.status == ParseStatus::BadRequest);
  CHECK(!p.req.has_value());
  // An unknown type without req is also a bad request.
  CHECK(parse_text(R"({"type":"nope"})").status == ParseStatus::BadRequest);
}

TEST_CASE("unknown_type_keeps_the_req") {
  const ParsedRequest p = parse_text(R"({"type":"frobnicate","req":9})");
  CHECK(p.status == ParseStatus::UnknownType);
  CHECK(p.req == 9);
}

TEST_CASE("hostile_json_is_bad_request") {
  for (const char *text : {"[]", "null", "42", R"({"type":5,"req":1})", R"({"req":1})", R"({"type":null,"req":1})"}) {
    CAPTURE(text);
    const ParsedRequest p = parse_text(text);
    CHECK(p.status == ParseStatus::BadRequest);
  }
}

TEST_CASE("not_json_is_unreadable") {
  for (std::string text : {"", "{", "not json", R"({"type":"state","req":1,"run_id":[1,})"}) {
    CAPTURE(text);
    CHECK(parse_text(text).status == ParseStatus::Unreadable);
  }
  // The filter skips what it does not keep without reading it closely, so
  // some broken input reads as "no object": a bad request, never Ok.
  CHECK(parse_text("\xff\xfe").status == ParseStatus::BadRequest);
  // Deep nesting is refused, not a crash. 10 levels are fine, 11 are not.
  CHECK(parse_text(R"({"type":"state","req":1,"run_id":[[[[[[[[[1]]]]]]]]]})").status == ParseStatus::Ok);
  CHECK(parse_text(R"({"type":"state","req":1,"run_id":[[[[[[[[[[1]]]]]]]]]]})").status == ParseStatus::Unreadable);
  std::string deep(5000, '[');
  CHECK(parse_text(deep).status == ParseStatus::Unreadable);
}

TEST_CASE("unknown_fields_take_no_memory_but_known_ones_are_capped") {
  std::string junk = R"({"type":"state","req":1,"junk":[)";
  while (junk.size() < 60000) junk += R"("abc",)";
  junk += "1]}";
  CHECK(parse_text(junk).status == ParseStatus::Ok);
  std::string big = R"({"type":"waiting","req":1,"job":"j","step":"s","actions":[)";
  while (big.size() < 60000) big += "0,";
  big += "0]}";
  CHECK(parse_text(big).status == ParseStatus::Unreadable);
}

TEST_CASE("embedded_nul_and_long_text_are_bad_request") {
  CHECK(parse_text(R"({"type":"start","req":1,"run_id":"r\u0000x"})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type\u0000x":"state","req":1})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"state\u0000","req":1})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"waiting","req":1,"wait_id":"w\u0000","job":"j","step":"s","actions":[]})").status ==
        ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"waiting","req":1,"wait_id":"w","job":"j","step":"s","actions":["a\u0000"]})")
            .status == ParseStatus::BadRequest);

  const std::string max(256, 'x');
  const std::string over(257, 'x');
  CHECK(parse_text(R"({"type":"start","req":1,"run_id":")" + max + R"("})").status == ParseStatus::Ok);
  CHECK(parse_text(R"({"type":"start","req":1,"run_id":")" + over + R"("})").status == ParseStatus::BadRequest);
  std::string actions = "[";
  for (int i = 0; i < 16; i++) actions += std::string(i ? "," : "") + R"("a")";
  CHECK(parse_text(R"({"type":"waiting","req":1,"wait_id":"w","job":"j","step":"s","actions":)" + actions + "]}")
            .status == ParseStatus::Ok);
  CHECK(parse_text(R"({"type":"waiting","req":1,"wait_id":"w","job":"j","step":"s","actions":)" + actions +
                   R"(,"b"]})")
            .status == ParseStatus::BadRequest);
  // The limits hold in every request, also for fields the type does not use.
  CHECK(parse_text(R"({"type":"state","req":1,"run_id":")" + over + R"("})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"frobnicate","req":1,"job_id":")" + over + R"("})").status ==
        ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"state","req":1,"step":"a\u0000"})").status == ParseStatus::BadRequest);
  CHECK(parse_text(R"({"type":"state","req":1,"actions":)" + actions + R"(,"b"]})").status ==
        ParseStatus::BadRequest);
  // A value that is not a string is not checked there.
  CHECK(parse_text(R"({"type":"state","req":1,"run_id":5,"actions":[1,2]})").status == ParseStatus::Ok);
  // ek may be longer: base64 of an ML-KEM-1024 key is 2092 characters.
  const std::string ek(2092, 'A');
  CHECK(parse_text(R"({"type":"pair","req":1,"app_name":"a","kem":"ML-KEM-1024","ek":")" + ek + R"("})").status ==
        ParseStatus::Ok);
}

TEST_CASE("chunk_packed_size_is_read_without_req") {
  const ParsedRequest p = parse_text(R"({"type":"chunk","packed_size":70000})");
  CHECK(p.status == ParseStatus::BadRequest);
  CHECK(!p.req.has_value());
  CHECK(p.type == RequestType::Chunk);
  CHECK(p.packed_size == 70000u);
}

TEST_CASE("non-ASCII text survives") {
  const ParsedRequest p = parse_text(
      R"({"type":"hold","req":2,"job_id":"j1","job_name":"Grüße aus Köln","holder_id":"h1","holder_name":"FlatCraft"})");
  REQUIRE(p.status == ParseStatus::Ok);
  CHECK(p.job_name == "Grüße aus Köln");
  JsonDocument out = parse_json(encode_error(1, ErrorCode::State, "Grüße"));
  CHECK(std::string(out["message"].as<const char *>()) == "Grüße");
}
