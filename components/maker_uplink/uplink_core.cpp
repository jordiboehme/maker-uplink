#include "uplink_core.h"

#include <sodium.h>

#include <algorithm>
#include <utility>

#include "uplink_noise.h"

namespace maker_uplink::core {

namespace {

Persisted load(Store &store) {
  Persisted p;
  if (!store.load(p)) {
    // Keys may be half loaded: wipe them before they go.
    for (StoredKey &k : p.keys) sodium_memzero(k.key.data(), k.key.size());
    p = Persisted{};
  }
  return p;
}

bool is_zero(const std::array<uint8_t, 16> &id) {
  return std::all_of(id.begin(), id.end(), [](uint8_t b) { return b == 0; });
}

}  // namespace

Core::Core(const Config &config, Driver &driver, Store &store, Random &random, SlotMemory &slots, uint64_t now_ms)
    : config_(config),
      driver_(driver),
      store_(store),
      random_(random),
      persisted_(load(store)),
      hold_(persisted_.hold, now_ms),
      runs_(driver, slots, config.slot_bytes, config.chunk_max_bytes) {
  runs_.restore(persisted_.run);
  if (runs_.take_save()) save();
}

Core::~Core() {
  for (StoredKey &k : persisted_.keys) sodium_memzero(k.key.data(), k.key.size());
}

// Connections ------------------------------------------------------------------

ConnId Core::on_connect(uint64_t now_ms) {
  ConnId id = next_id_;
  while (id == 0 || find(id) != nullptr) id++;
  next_id_ = id + 1;
  sessions_.push_back(std::make_unique<Session>(id, now_ms));
  return id;
}

void Core::on_bytes(ConnId conn, std::span<const uint8_t> bytes, uint64_t now_ms) {
  Session *s = find(conn);
  if (s == nullptr || s->closed()) return;
  s->feed(bytes, now_ms, *this);
  if (s->closed()) {
    runs_.release(conn);
    refresh_presence(now_ms);
  }
}

void Core::on_disconnect(ConnId conn, uint64_t now_ms) {
  auto it = std::find_if(sessions_.begin(), sessions_.end(), [&](const auto &s) { return s->id() == conn; });
  if (it == sessions_.end()) return;
  if (pairing_.pending && pairing_.pending->conn == conn) pairing_.pending.reset();
  runs_.release(conn);
  sessions_.erase(it);
  refresh_presence(now_ms);
}

size_t Core::take_output(ConnId conn, uint8_t *out, size_t cap) {
  Session *s = find(conn);
  return s == nullptr ? 0 : s->take_output(out, cap);
}

bool Core::wants_close(ConnId conn) const {
  const Session *s = find(conn);
  return s == nullptr || s->closed();
}

uint8_t Core::admit(Session &s, const IntroResult &intro, std::array<uint8_t, 32> &psk, uint64_t now_ms) {
  // The order of the checks is the order of the statuses in protocol.md.
  const auto versions = std::span<const uint8_t>(intro.versions.data(), intro.version_count);
  if (std::find(versions.begin(), versions.end(), kProtocolVersion) == versions.end()) return 1;
  if (admitted_count() >= kMaxConnections) return 4;
  if (is_zero(intro.key_id)) {
    if (!pairing_.window_open(now_ms)) return 3;
    for (const auto &other : sessions_) {
      if (other->admitted() && other->pairing) return 4;
    }
    s.pairing = true;
    psk = kPairingPsk;
    return 0;
  }
  for (const StoredKey &k : persisted_.keys) {
    if (k.key_id == intro.key_id) {
      s.key_id = intro.key_id;
      psk = k.key;
      return 0;
    }
  }
  return 2;
}

void Core::opened(Session &s, uint64_t now_ms) {
  (void)now_ms;
  HelloView h;
  h.box_id = config_.box_id;
  h.box_name = config_.name;
  h.firmware = config_.firmware;
  h.board = config_.board;
  h.slots = 2;
  h.slot_bytes = runs_.slot_bytes();  // the limit the box enforces
  h.chunk_max_bytes = config_.chunk_max_bytes;
  h.driver_name = driver_.name();
  h.machine_connected = machine_.has_value();
  if (machine_) {
    h.vendor = machine_->vendor;
    h.product = machine_->product;
    h.machine_name = machine_->name;
  }
  h.state = state_view();
  s.send_json(encode_hello(h));
  s.gate.sent(h.state);
}

void Core::received(Session &s, std::span<const uint8_t> plaintext, uint64_t now_ms) {
  if (plaintext.empty()) {
    close(s, now_ms);
    return;
  }
  const uint8_t kind = plaintext[0];
  const std::span<const uint8_t> payload = plaintext.subspan(1);

  if (s.data_frames_left > 0) {
    // A JSON frame where a data frame must come ends the connection.
    if (kind != kKindData) {
      close(s, now_ms);
      return;
    }
    chunk_data(s, payload, now_ms);
    if (--s.data_frames_left == 0) {
      const ParsedRequest chunk = std::move(*s.pending_chunk);
      s.pending_chunk.reset();
      dispatch(s, chunk, now_ms);
    }
    return;
  }
  // A data frame that does not follow a chunk, or an unknown kind.
  if (kind != kKindJson) {
    close(s, now_ms);
    return;
  }
  ParsedRequest p = parse_request(payload);
  if (p.status == ParseStatus::Unreadable) {
    close(s, now_ms);
    return;
  }
  if (p.type == RequestType::Chunk && p.packed_size) {
    // Written so that it cannot wrap: ceil(packed_size / 65518).
    const uint64_t frames = *p.packed_size / kMaxDataBytes + (*p.packed_size % kMaxDataBytes != 0 ? 1 : 0);
    if (frames > 0) {
      // The box reads all of them before it answers, whatever the answer is.
      // A valid chunk may get a slot to read its bytes into.
      if (p.status == ParseStatus::Ok && !s.pairing) runs_.chunk_begin(s.id(), p);
      s.data_frames_left = frames;
      s.pending_chunk = std::move(p);
      return;
    }
  }
  dispatch(s, p, now_ms);
}

// Requests ---------------------------------------------------------------------

Core::Route Core::route(RequestType type) {
  switch (type) {
    case RequestType::State: return {&Core::on_state, true, true};
    case RequestType::Pair: return {&Core::on_pair, false, true};
    case RequestType::Unpair: return {&Core::on_unpair, true, false};
    case RequestType::Hold: return {&Core::on_hold, true, false};
    case RequestType::Release: return {&Core::on_release, true, false};
    case RequestType::Upload: return {&Core::on_upload, true, false};
    case RequestType::Chunk: return {&Core::on_chunk, true, false};
    case RequestType::Start:
    case RequestType::Pause:
    case RequestType::Resume:
    case RequestType::Stop:
    case RequestType::ResetDone:
    case RequestType::MachineStopped: return {&Core::on_run_request, true, false};
    case RequestType::Waiting: return {&Core::on_waiting, true, false};
    case RequestType::Update: return {&Core::on_update, true, false};
    case RequestType::Unknown: break;
  }
  return {nullptr, false, false};
}

void Core::dispatch(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  const uint32_t req = p.req.value_or(0);
  if (p.status == ParseStatus::UnknownType) {
    answer_error(s, req, ErrorCode::UnknownType, "The box does not know this request. Update the box.");
  } else if (p.status != ParseStatus::Ok) {
    answer_error(s, req, ErrorCode::BadRequest, "The request is not valid.");
  } else {
    const Route r = route(p.type);
    if (r.handler == nullptr) {
      answer_error(s, req, ErrorCode::UnknownType, "The box does not know this request. Update the box.");
    } else if (s.pairing && !r.pairing) {
      answer_error(s, req, ErrorCode::BadRequest, "A pairing connection can only pair and ask for the state.");
    } else if (!s.pairing && !r.keyed) {
      answer_error(s, req, ErrorCode::BadRequest, "Pairing needs a pairing connection.");
    } else {
      (this->*r.handler)(s, p, now_ms);
    }
  }
  // A chunk is answered: its slot is no longer being read into.
  if (p.type == RequestType::Chunk) runs_.release(s.id());
  // The answer goes before the pushes it caused, and before pushes that
  // waited for the end of a chunk.
  s.flush_held();
  push_state(now_ms);
  run_effects();
}

void Core::chunk_data(Session &s, std::span<const uint8_t> data, uint64_t now_ms) {
  (void)now_ms;
  runs_.chunk_data(s.id(), data);
}

void Core::on_state(Session &s, const ParsedRequest &p, uint64_t) {
  const StateView view = state_view();
  OkExtras extras;
  extras.state = &view;
  answer_ok(s, *p.req, extras);
}

void Core::on_hold(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  const Hold::Request req{p.holder_id, p.job_id, p.job_name, p.holder_name, p.take_over};
  bool changed = false;
  const Hold::Outcome outcome = hold_.hold(req, run_active(), now_ms, changed);
  if (outcome == Hold::Outcome::Busy) {
    answer_busy(s, *p.req, now_ms);
    return;
  }
  if (outcome == Hold::Outcome::TookOver) waiting_.reset();
  // Connections that held for another holder_id hold nothing now.
  for (const auto &other : sessions_) {
    if (other->held_by != p.holder_id) other->held_by.reset();
  }
  s.held_by = p.holder_id;
  if (changed) save();
  refresh_presence(now_ms);
  answer_ok(s, *p.req);
}

void Core::on_release(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  bool changed = false;
  if (!hold_.release(p.holder_id, changed)) {
    answer_error(s, *p.req, ErrorCode::NotHolder, "Another app holds the box.");
    return;
  }
  if (changed) {
    waiting_.reset();
    for (const auto &other : sessions_) other->held_by.reset();
    save();
    refresh_presence(now_ms);
  }
  answer_ok(s, *p.req);
}

void Core::on_waiting(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  if (!is_holder(s)) {
    answer_error(s, *p.req, ErrorCode::NotHolder, "Only the app that holds the box can say what to do next.");
    return;
  }
  if (!p.wait_id && p.actions.empty()) {
    waiting_.reset();
  } else {
    waiting_ = WaitView{p.wait_id, p.job, p.step, p.actions};
    // A new wait starts the button's dead time.
    wait_set_ms_ = now_ms;
  }
  answer_ok(s, *p.req);
}

void Core::on_pair(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  // The order of the checks is the order in protocol.md ("pair").
  if (p.kem != kKemName) {
    answer_error(s, *p.req, ErrorCode::Kem, "The box pairs only with ML-KEM-1024. Update the app.");
    return;
  }
  std::vector<uint8_t> ek;
  if (!read_ek(p.ek, ek)) {
    answer_error(s, *p.req, ErrorCode::Kem, "The ML-KEM-1024 key is not valid.");
    return;
  }
  expire_pairing(now_ms, &s);
  if (pairing_.pending) {
    answer_error(s, *p.req, ErrorCode::State, "A pairing already waits for the button.");
    return;
  }
  answer_ok(s, *p.req);
  // After pair_failed the pairing connection closes.
  if (persisted_.keys.size() >= Persisted::kMaxKeys) {
    s.send_last(encode_pair_failed("full"));
  } else if (!pairing_.window_open(now_ms)) {
    s.send_last(encode_pair_failed("closed"));
  } else {
    pairing_.pending = Pairing::Pending{s.id(), p.app_name, std::move(ek)};
    s.push(encode_pair_wait());
  }
}

void Core::on_unpair(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  const std::array<uint8_t, 16> key_id = s.key_id;
  auto it = std::find_if(persisted_.keys.begin(), persisted_.keys.end(),
                         [&](const StoredKey &k) { return k.key_id == s.key_id; });
  if (it != persisted_.keys.end()) {
    sodium_memzero(it->key.data(), it->key.size());
    persisted_.keys.erase(it);
    save();
  }
  // The answer is queued before the close, so it still goes out. Every other
  // connection with this key closes too: no session with a removed key goes
  // on.
  answer_ok(s, *p.req);
  for (const auto &other : sessions_) {
    if (other->admitted() && !other->pairing && other->key_id == key_id) other->close();
  }
  refresh_presence(now_ms);
}

void Core::on_upload(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  if (is_holder(s)) {
    answer(s, *p.req, runs_.upload(p));
  } else if (hold_.held()) {
    answer_busy(s, *p.req, now_ms);
  } else {
    answer_error(s, *p.req, ErrorCode::NotHolder, "Hold the box first.");
  }
}

void Core::on_chunk(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  answer(s, *p.req, runs_.chunk_end(s.id(), p, now_ms));
}

void Core::on_run_request(Session &s, const ParsedRequest &p, uint64_t now_ms) {
  // Only the holder may start and resume. Pause, stop, reset_done and
  // machine_stopped need no hold.
  switch (p.type) {
    case RequestType::Start: answer(s, *p.req, runs_.start(p, is_holder(s))); break;
    case RequestType::Pause: answer(s, *p.req, runs_.pause(p)); break;
    case RequestType::Resume: answer(s, *p.req, runs_.resume(p, is_holder(s))); break;
    case RequestType::Stop: answer(s, *p.req, runs_.stop(p, now_ms)); break;
    case RequestType::ResetDone: answer(s, *p.req, runs_.reset_done(p)); break;
    case RequestType::MachineStopped: answer(s, *p.req, runs_.machine_stopped(p, now_ms)); break;
    default: answer_error(s, *p.req, ErrorCode::BadRequest, "The request is not valid."); break;
  }
}

void Core::on_update(Session &s, const ParsedRequest &p, uint64_t) {
  OkExtras extras;
  extras.has_available = true;  // the hub knows of updates; the core says none
  if (p.action == "check") {
    answer_ok(s, *p.req, extras);
  } else if (p.action == "install") {
    if (runs_.active()) {
      answer_error(s, *p.req, ErrorCode::Update, "The box does not update during a run.");
      return;
    }
    update_requested_ = true;
    answer_ok(s, *p.req, extras);
  } else {
    answer_error(s, *p.req, ErrorCode::BadRequest, "The action must be check or install.");
  }
}

// Answers and pushes -----------------------------------------------------------

void Core::answer(Session &s, uint32_t req, const RunMachine::Outcome &outcome) {
  if (outcome.error) {
    answer_error(s, req, *outcome.error, outcome.message);
    return;
  }
  OkExtras extras;
  extras.duplicate = outcome.duplicate;
  answer_ok(s, req, extras);
}

void Core::answer_ok(Session &s, uint32_t req, const OkExtras &extras) { s.send_json(encode_ok(req, extras)); }

void Core::answer_error(Session &s, uint32_t req, ErrorCode code, std::string_view message) {
  s.send_json(encode_error(req, code, message));
}

void Core::answer_busy(Session &s, uint32_t req, uint64_t now_ms) {
  BusyInfo busy;
  busy.holder = hold_.view().value_or(HolderView{});
  busy.away_s = hold_.away_s(now_ms);
  s.send_json(encode_error(req, ErrorCode::Busy, "Another app holds the box. Material may still be on the mat.", &busy));
}

void Core::push_state(uint64_t now_ms) {
  const StateView view = state_view();
  std::string text;
  for (const auto &s : sessions_) {
    // While the box reads a chunk's data frames it sends that app nothing. The
    // push goes out after the chunk's answer.
    if (!s->open() || s->data_frames_left > 0) continue;
    if (!s->gate.should_push(view, now_ms)) continue;
    if (text.empty()) text = encode_state(view);
    s->send_json(text);
  }
}

void Core::run_effects() {
  if (runs_.take_save()) save();
  const std::optional<uint32_t> want = runs_.take_want();
  if (!want) return;
  // To every connection: sending chunks needs no hold. The box sends it once.
  StateView v;
  runs_.fill(v);
  const std::string text = encode_want(v.run_id.value_or(""), *want);
  for (const auto &s : sessions_) s->push(text);
}

void Core::release_closed() {
  for (const auto &s : sessions_) {
    if (s->closed()) runs_.release(s->id());
  }
}

StateView Core::state_view() const {
  StateView v;
  runs_.fill(v);
  v.holder = hold_.view();
  v.waiting = waiting_;
  return v;
}

// Events -----------------------------------------------------------------------

void Core::on_press(Press press, uint64_t now_ms) {
  // A press after the window ran out, before the tick that would close it,
  // must not confirm.
  expire_pairing(now_ms);
  switch (press) {
    case Press::Long: pairing_.open_window(now_ms); break;
    case Press::Wipe: wipe_keys(now_ms); break;
    case Press::Short: short_press(now_ms); break;
  }
  push_state(now_ms);
  run_effects();
}

void Core::short_press(uint64_t now_ms) {
  // One thing, in this order (protocol.md "Holding").
  if (confirm_pair()) return;
  if (runs_.press_pause()) return;
  (void)button_event(now_ms);
}

bool Core::confirm_pair() {
  if (!pairing_.pending) return false;
  const Pairing::Pending pending = std::move(*pairing_.pending);
  pairing_.pending.reset();
  Session *s = find(pending.conn);
  // A pair whose connection is gone waits for nothing: the press goes on.
  if (s == nullptr || !s->open()) return false;
  if (persisted_.keys.size() >= Persisted::kMaxKeys) {
    s->send_last(encode_pair_failed("full"));
    return true;
  }
  std::array<uint8_t, 32> h = s->handshake_hash();
  StoredKey key;
  std::string paired;
  const bool made = make_key(h, pending, random_, persisted_.keys, key, paired);
  sodium_memzero(h.data(), h.size());
  if (!made) {
    // Cannot happen with a working Random and a live connection. The app
    // waits for the timeout.
    return true;
  }
  // Stored before `paired` goes out: the app connects with it at once.
  persisted_.keys.push_back(key);
  sodium_memzero(key.key.data(), key.key.size());
  save();
  pairing_.close_window();
  // paired is the last message of the pairing connection.
  s->send_last(paired);
  close_pairing_connections();
  return true;
}

bool Core::button_event(uint64_t now_ms) {
  if (!waiting_ || !waiting_->wait_id) return false;
  if (now_ms < wait_set_ms_ + kButtonDeadTimeMs) return false;
  const std::string event = encode_event("button", "continue", *waiting_->wait_id);
  for (const auto &s : sessions_) {
    if (s->open() && is_holder(*s)) s->push(event);
  }
  return true;
}

void Core::wipe_keys(uint64_t now_ms) {
  // A wipe takes access away (a lost laptop): no session with a removed key
  // goes on.
  for (const auto &s : sessions_) {
    if (s->admitted() && !s->pairing) s->close();
  }
  refresh_presence(now_ms);
  // A pair sent before the wipe gets no key after it. The window closes, and
  // with it every pairing connection, after its pair_failed.
  pairing_.close_window();
  if (pairing_.pending) {
    Session *p = find(pairing_.pending->conn);
    pairing_.pending.reset();
    if (p != nullptr) p->send_last(encode_pair_failed("closed"));
  }
  close_pairing_connections();
  if (persisted_.keys.empty()) return;
  for (StoredKey &k : persisted_.keys) sodium_memzero(k.key.data(), k.key.size());
  persisted_.keys.clear();
  save();
}

void Core::expire_pairing(uint64_t now_ms, const Session *keep) {
  const bool was_set = pairing_.window_set();
  const std::optional<Pairing::Pending> expired = pairing_.expire(now_ms);
  if (expired) {
    Session *s = find(expired->conn);
    if (s == keep) {
      if (s != nullptr) s->push(encode_pair_failed("timeout"));
    } else if (s != nullptr) {
      s->send_last(encode_pair_failed("timeout"));
    }
  }
  if (was_set && !pairing_.window_set()) close_pairing_connections(keep);
}

void Core::close_pairing_connections(const Session *keep) {
  for (const auto &s : sessions_) {
    if (s->pairing && !s->closed() && s.get() != keep) s->close();
  }
}

void Core::on_machine_connected(const MachineInfo &machine, uint64_t now_ms) {
  machine_ = machine;
  runs_.machine_connected();
  push_state(now_ms);
  run_effects();
}

void Core::on_machine_disconnected(uint64_t now_ms) {
  machine_.reset();
  runs_.machine_disconnected(now_ms);
  push_state(now_ms);
  run_effects();
}

void Core::tick(uint64_t now_ms) {
  for (const auto &s : sessions_) {
    if (s->closed() || now_ms < s->last_frame_ms()) continue;
    const uint64_t quiet = now_ms - s->last_frame_ms();
    // In the handshake, last_frame_ms is when the intro was accepted: the
    // next whole frame ends the handshake one way or the other.
    const uint64_t limit = s->phase() == Session::Phase::Handshake ? kHandshakeStartMs : kIdleCloseMs;
    if (quiet >= limit) s->close();
  }
  release_closed();
  expire_pairing(now_ms);
  runs_.tick(now_ms);
  refresh_presence(now_ms);
  push_state(now_ms);
  run_effects();
}

Snapshot Core::snapshot() const {
  Snapshot snap;
  snap.state = state_view();
  snap.pairing_open = pairing_.window_set();
  snap.key_count = persisted_.keys.size();
  snap.connections = admitted_count();
  snap.update_requested = update_requested_;
  return snap;
}

// Helpers ----------------------------------------------------------------------

Session *Core::find(ConnId conn) {
  for (const auto &s : sessions_) {
    if (s->id() == conn) return s.get();
  }
  return nullptr;
}

const Session *Core::find(ConnId conn) const {
  for (const auto &s : sessions_) {
    if (s->id() == conn) return s.get();
  }
  return nullptr;
}

void Core::close(Session &s, uint64_t now_ms) {
  s.close();
  refresh_presence(now_ms);
}

size_t Core::admitted_count() const {
  return static_cast<size_t>(
      std::count_if(sessions_.begin(), sessions_.end(), [](const auto &s) { return s->admitted(); }));
}

bool Core::is_holder(const Session &s) const {
  return !s.closed() && s.held_by && hold_.is_holder(*s.held_by);
}

void Core::refresh_presence(uint64_t now_ms) {
  const bool present =
      std::any_of(sessions_.begin(), sessions_.end(), [&](const auto &s) { return is_holder(*s); });
  hold_.set_present(present, now_ms);
}

bool Core::run_active() const { return runs_.active(); }

void Core::save() {
  persisted_.hold = hold_.stored();
  persisted_.run = runs_.stored();
  // A failed save keeps the state in memory; the next change tries again.
  (void)store_.save(persisted_);
}

}  // namespace maker_uplink::core
