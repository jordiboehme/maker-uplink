#include "uplink_messages.h"

#include <ArduinoJson.h>

#include <cstring>

namespace maker_uplink::core {

namespace {

// Reading ------------------------------------------------------------------

// A string field. A missing field is fine unless required. Any other type is a
// failure.
bool read_string(JsonObjectConst obj, const char *key, std::string &out, bool required) {
  JsonVariantConst v = obj[key];
  if (v.isNull()) return !required;
  if (!v.is<const char *>()) return false;
  out = v.as<const char *>();
  return true;
}

template <typename T>
bool read_uint(JsonObjectConst obj, const char *key, T &out) {
  JsonVariantConst v = obj[key];
  if (v.isNull() || !v.is<T>()) return false;
  out = v.as<T>();
  return true;
}

bool read_bool(JsonObjectConst obj, const char *key, bool &out) {
  JsonVariantConst v = obj[key];
  if (v.isNull()) return true;  // optional
  if (!v.is<bool>()) return false;
  out = v.as<bool>();
  return true;
}

RequestType type_from_name(const char *name) {
  struct Entry {
    const char *name;
    RequestType type;
  };
  static const Entry kTable[] = {
      {"state", RequestType::State},       {"pair", RequestType::Pair},
      {"unpair", RequestType::Unpair},     {"hold", RequestType::Hold},
      {"release", RequestType::Release},   {"upload", RequestType::Upload},
      {"chunk", RequestType::Chunk},       {"start", RequestType::Start},
      {"pause", RequestType::Pause},       {"resume", RequestType::Resume},
      {"stop", RequestType::Stop},         {"waiting", RequestType::Waiting},
      {"update", RequestType::Update},     {"reset_done", RequestType::ResetDone},
      {"machine_stopped", RequestType::MachineStopped},
  };
  for (const Entry &e : kTable) {
    if (std::strcmp(e.name, name) == 0) return e.type;
  }
  return RequestType::Unknown;
}

bool read_fields(JsonObjectConst o, ParsedRequest &p) {
  switch (p.type) {
    case RequestType::State:
    case RequestType::Unpair:
    case RequestType::Unknown:
      return true;
    case RequestType::Pair:
      // kem and ek may be missing: the core answers `kem` for that.
      return read_string(o, "app_name", p.app_name, true) && read_string(o, "kem", p.kem, false) &&
             read_string(o, "ek", p.ek, false);
    case RequestType::Hold:
      return read_string(o, "job_id", p.job_id, true) && read_string(o, "job_name", p.job_name, true) &&
             read_string(o, "holder_id", p.holder_id, true) &&
             read_string(o, "holder_name", p.holder_name, true) && read_bool(o, "take_over", p.take_over);
    case RequestType::Release:
      return read_string(o, "job_id", p.job_id, true) && read_string(o, "holder_id", p.holder_id, true);
    case RequestType::Upload:
      return read_string(o, "run_id", p.run_id, true) && read_string(o, "name", p.name, true) &&
             read_string(o, "kind", p.kind, true) && read_uint(o, "size", p.size) &&
             read_string(o, "sha256", p.sha256, true) && read_uint(o, "chunks", p.chunks);
    case RequestType::Chunk: {
      // Read packed_size first: it tells how many data frames follow.
      uint64_t packed = 0;
      const bool packed_ok = read_uint(o, "packed_size", packed);
      if (packed_ok) p.packed_size = packed;
      return packed_ok && read_string(o, "run_id", p.run_id, true) && read_uint(o, "index", p.index) &&
             read_uint(o, "size", p.size) && read_string(o, "sha256", p.sha256, true);
    }
    case RequestType::Start:
    case RequestType::Pause:
    case RequestType::Resume:
    case RequestType::Stop:
    case RequestType::ResetDone:
    case RequestType::MachineStopped:
      return read_string(o, "run_id", p.run_id, true);
    case RequestType::Waiting: {
      JsonVariantConst id = o["wait_id"];
      if (!id.isNull()) {
        if (!id.is<const char *>()) return false;
        p.wait_id = std::string(id.as<const char *>());
      }
      if (!read_string(o, "job", p.job, true) || !read_string(o, "step", p.step, true)) return false;
      JsonVariantConst actions = o["actions"];
      if (!actions.is<JsonArrayConst>()) return false;
      for (JsonVariantConst a : actions.as<JsonArrayConst>()) {
        if (!a.is<const char *>()) return false;
        p.actions.emplace_back(a.as<const char *>());
      }
      return true;
    }
    case RequestType::Update:
      return read_string(o, "action", p.action, true);
  }
  return false;
}

// Writing ------------------------------------------------------------------

std::string finish(const JsonDocument &doc) {
  std::string out;
  serializeJson(doc, out);
  return out;
}

void set_opt(JsonObject o, const char *key, const std::optional<std::string> &v) {
  if (v) {
    o[key] = *v;
  } else {
    o[key] = nullptr;
  }
}

void fill_holder(JsonObject o, const HolderView &h) {
  o["job_id"] = h.job_id;
  o["job_name"] = h.job_name;
  o["holder_name"] = h.holder_name;
}

void fill_state(JsonObject o, const StateView &s) {
  o["type"] = "state";
  o["state"] = state_name(s.state);
  set_opt(o, "run_id", s.run_id);
  set_opt(o, "run_name", s.run_name);
  o["bytes_total"] = s.bytes_total;
  o["bytes_sent"] = s.bytes_sent;
  o["chunks_total"] = s.chunks_total;
  if (s.chunk_next) {
    o["chunk_next"] = *s.chunk_next;
  } else {
    o["chunk_next"] = nullptr;
  }
  set_opt(o, "reason", s.reason);
  if (s.holder) {
    fill_holder(o["holder"].to<JsonObject>(), *s.holder);
  } else {
    o["holder"] = nullptr;
  }
  if (s.waiting) {
    JsonObject w = o["waiting"].to<JsonObject>();
    set_opt(w, "wait_id", s.waiting->wait_id);
    w["job"] = s.waiting->job;
    w["step"] = s.waiting->step;
    JsonArray a = w["actions"].to<JsonArray>();
    for (const std::string &action : s.waiting->actions) a.add(action);
  } else {
    o["waiting"] = nullptr;
  }
}

}  // namespace

ParsedRequest parse_request(std::span<const uint8_t> json) {
  ParsedRequest p;
  if (json.empty() || json.size() > kMaxJsonBytes) return p;

  JsonDocument doc;
  if (deserializeJson(doc, reinterpret_cast<const char *>(json.data()), json.size())) return p;
  if (!doc.is<JsonObject>()) return p;
  JsonObjectConst o = doc.as<JsonObjectConst>();

  uint32_t req = 0;
  if (!read_uint(o, "req", req)) return p;
  p.req = req;

  std::string type;
  if (!read_string(o, "type", type, true)) return p;
  p.type = type_from_name(type.c_str());
  if (p.type == RequestType::Unknown) {
    p.status = ParseStatus::UnknownType;
    return p;
  }
  if (read_fields(o, p)) p.status = ParseStatus::Ok;
  return p;
}

std::string encode_ok(uint32_t req, const OkExtras &extras) {
  JsonDocument doc;
  doc["type"] = "ok";
  doc["req"] = req;
  if (extras.state) fill_state(doc["state"].to<JsonObject>(), *extras.state);
  if (extras.has_available) {
    if (extras.available.empty()) {
      doc["available"] = nullptr;
    } else {
      doc["available"] = extras.available;
    }
  }
  if (extras.duplicate) doc["duplicate"] = true;
  return finish(doc);
}

std::string encode_error(uint32_t req, ErrorCode code, std::string_view message, const BusyInfo *busy) {
  JsonDocument doc;
  doc["type"] = "error";
  doc["req"] = req;
  doc["code"] = error_code_name(code);
  doc["message"] = std::string(message);
  if (busy) {
    fill_holder(doc["holder"].to<JsonObject>(), busy->holder);
    if (busy->away_s) {
      doc["away_s"] = *busy->away_s;
    } else {
      doc["away_s"] = nullptr;
    }
  }
  return finish(doc);
}

std::string encode_hello(const HelloView &h) {
  JsonDocument doc;
  doc["type"] = "hello";
  doc["protocol"] = 1;
  JsonObject box = doc["box"].to<JsonObject>();
  box["id"] = h.box_id;
  box["name"] = h.box_name;
  box["firmware"] = h.firmware;
  box["board"] = h.board;
  JsonObject limits = doc["limits"].to<JsonObject>();
  limits["slots"] = h.slots;
  limits["slot_bytes"] = h.slot_bytes;
  limits["chunk_max_bytes"] = h.chunk_max_bytes;
  doc["kems"].to<JsonArray>().add("ML-KEM-1024");
  JsonObject driver = doc["driver"].to<JsonObject>();
  driver["name"] = h.driver_name;
  driver["framing"] = "gpgl";
  JsonObject machine = doc["machine"].to<JsonObject>();
  machine["connected"] = h.machine_connected;
  if (h.vendor) {
    machine["vendor"] = *h.vendor;
  } else {
    machine["vendor"] = nullptr;
  }
  if (h.product) {
    machine["product"] = *h.product;
  } else {
    machine["product"] = nullptr;
  }
  set_opt(machine, "name", h.machine_name);
  fill_state(doc["state"].to<JsonObject>(), h.state);
  return finish(doc);
}

std::string encode_state(const StateView &state) {
  JsonDocument doc;
  fill_state(doc.to<JsonObject>(), state);
  return finish(doc);
}

std::string encode_want(std::string_view run_id, uint32_t index) {
  JsonDocument doc;
  doc["type"] = "want";
  doc["run_id"] = std::string(run_id);
  doc["index"] = index;
  return finish(doc);
}

std::string encode_event(std::string_view source, std::string_view action, std::string_view wait_id) {
  JsonDocument doc;
  doc["type"] = "event";
  doc["source"] = std::string(source);
  doc["action"] = std::string(action);
  doc["wait_id"] = std::string(wait_id);
  return finish(doc);
}

std::string encode_pair_wait() {
  return R"({"type":"pair_wait"})";
}

std::string encode_paired(std::string_view key_id_hex, std::string_view box_random_b64, std::string_view ct_b64) {
  JsonDocument doc;
  doc["type"] = "paired";
  doc["key_id"] = std::string(key_id_hex);
  doc["box_random"] = std::string(box_random_b64);
  doc["ct"] = std::string(ct_b64);
  return finish(doc);
}

std::string encode_pair_failed(std::string_view reason) {
  JsonDocument doc;
  doc["type"] = "pair_failed";
  doc["reason"] = std::string(reason);
  return finish(doc);
}

}  // namespace maker_uplink::core
