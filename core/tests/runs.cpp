#include "runs.h"

#include <doctest/doctest.h>
#include <miniz_tdef.h>
#include <sodium.h>

#include <algorithm>

#include "uplink_session.h"

namespace uplink_test {

namespace {

constexpr uint8_t kEtx = 0x03;

void add(Bytes &out, const std::string &text) { out.insert(out.end(), text.begin(), text.end()); }

}  // namespace

Bytes pack(const Bytes &raw) {
  Bytes out(raw.size() + raw.size() / 2 + 1024);
  const size_t n = tdefl_compress_mem_to_mem(out.data(), out.size(), raw.data(), raw.size(), TDEFL_DEFAULT_MAX_PROBES);
  REQUIRE(n != 0);
  out.resize(n);
  return out;
}

std::string hex(const std::array<uint8_t, 32> &bytes) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  for (uint8_t b : bytes) {
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 15]);
  }
  return out;
}

std::array<uint8_t, 32> sha_of(const Bytes &raw) {
  std::array<uint8_t, 32> out{};
  crypto_hash_sha256(out.data(), raw.data(), raw.size());
  return out;
}

std::array<uint8_t, 32> TestRun::sha() const { return sha_of(whole); }

Bytes TestRun::first(size_t n) const {
  Bytes out;
  for (size_t i = 0; i < n && i < raw.size(); i++) out.insert(out.end(), raw[i].begin(), raw[i].end());
  return out;
}

std::string TestRun::upload_json(const std::string &sha_hex) const {
  JsonDocument doc;
  doc["type"] = "upload";
  doc["run_id"] = id;
  doc["name"] = name;
  doc["kind"] = "stream";
  doc["size"] = whole.size();
  doc["sha256"] = sha_hex.empty() ? hex(sha()) : sha_hex;
  doc["chunks"] = raw.size();
  std::string out;
  serializeJson(doc, out);
  return out;
}

std::string TestRun::chunk_json(size_t i, int64_t index, const std::string &sha_hex) const {
  JsonDocument doc;
  doc["type"] = "chunk";
  doc["run_id"] = id;
  doc["index"] = index < 0 ? static_cast<int64_t>(i) : index;
  doc["size"] = raw[i].size();
  doc["packed_size"] = packed[i].size();
  doc["sha256"] = sha_hex.empty() ? hex(sha_of(raw[i])) : sha_hex;
  std::string out;
  serializeJson(doc, out);
  return out;
}

std::vector<Bytes> TestRun::frames(size_t i) const {
  std::vector<Bytes> out;
  const Bytes &p = packed[i];
  for (size_t at = 0; at < p.size(); at += maker_uplink::core::kMaxDataBytes) {
    const size_t n = std::min(maker_uplink::core::kMaxDataBytes, p.size() - at);
    out.emplace_back(p.begin() + static_cast<std::ptrdiff_t>(at), p.begin() + static_cast<std::ptrdiff_t>(at + n));
  }
  return out;
}

TestRun run_of(const std::string &id, std::vector<Bytes> raw) {
  TestRun run;
  run.id = id;
  run.name = "Run " + id;
  run.raw = std::move(raw);
  for (const Bytes &r : run.raw) {
    run.packed.push_back(pack(r));
    run.whole.insert(run.whole.end(), r.begin(), r.end());
  }
  return run;
}

TestRun make_run(const std::string &id, size_t chunks, size_t chunk_bytes, bool noisy) {
  static const char kNoise[] = "ABCDEGIJKLNOPQRSUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  uint32_t x = 2166136261u;
  for (char c : id) x = (x ^ static_cast<uint8_t>(c)) * 16777619u;
  std::vector<Bytes> raw(chunks);
  for (size_t c = 0; c < chunks; c++) {
    Bytes &chunk = raw[c];
    while (chunk.size() < chunk_bytes) {
      x = x * 1664525u + 1013904223u;
      if (noisy) {
        // A drawing command with a long body of noise: deflate cannot pack it much.
        add(chunk, "D");
        for (int i = 0; i < 200; i++) {
          x = x * 1664525u + 1013904223u;
          chunk.push_back(static_cast<uint8_t>(kNoise[(x >> 16) % (sizeof(kNoise) - 1)]));
        }
        chunk.push_back(kEtx);
      } else {
        add(chunk, ((x >> 30) == 0 ? "M" : "D") + std::to_string((x >> 8) % 4000) + "," +
                       std::to_string((x >> 4) % 3000));
        chunk.push_back(kEtx);
      }
    }
    if (c + 1 == chunks) add(chunk, "H\x03");
  }
  return run_of(id, std::move(raw));
}

JsonDocument send_chunk(TestApp &app, const TestRun &run, size_t i) {
  return app.send_chunk(run.chunk_json(i), run.frames(i));
}

void load(TestApp &app, const TestRun &run) {
  const JsonDocument up = app.request(run.upload_json());
  CAPTURE(up.as<std::string>());
  REQUIRE(up["type"] == "ok");
  for (size_t i = 0; i < std::min<size_t>(2, run.chunks()); i++) {
    const JsonDocument answer = send_chunk(app, run, i);
    CAPTURE(answer.as<std::string>());
    REQUIRE(answer["type"] == "ok");
  }
}

std::string run_req(const std::string &type, const std::string &run_id) {
  return R"({"type":")" + type + R"(","run_id":")" + run_id + R"("})";
}

std::vector<uint32_t> wants(const std::vector<JsonDocument> &pushes) {
  std::vector<uint32_t> out;
  for (const JsonDocument &p : pushes) {
    if (p["type"] == "want") out.push_back(p["index"].as<uint32_t>());
  }
  return out;
}

}  // namespace uplink_test
