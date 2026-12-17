#include "uplink_run.h"

#include <sodium.h>

#include <algorithm>
#include <cstring>

#include "uplink_session.h"

namespace maker_uplink::core {

namespace {

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// A SHA-256 as 64 hex characters.
bool read_sha(std::string_view text, std::array<uint8_t, 32> &out) {
  if (text.size() != 64) return false;
  for (size_t i = 0; i < 32; i++) {
    const int hi = hex_digit(text[2 * i]);
    const int lo = hex_digit(text[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>(hi << 4 | lo);
  }
  return true;
}

bool sending(BoxState s) {
  return s == BoxState::Running || s == BoxState::Stalled || s == BoxState::Paused || s == BoxState::Sent;
}

using Outcome = RunMachine::Outcome;

}  // namespace

struct RunMachine::Hash {
  crypto_hash_sha256_state state;
};

RunMachine::RunMachine(Driver &driver, SlotMemory &slots, size_t slot_bytes, size_t chunk_max_bytes)
    : driver_(driver),
      slot_memory_(slots),
      slot_bytes_(std::min(slot_bytes, slots.slot_bytes())),
      chunk_max_bytes_(chunk_max_bytes),
      hash_(new Hash) {
  crypto_hash_sha256_init(&hash_->state);
  receiving_.reserve(kSlots);
}

RunMachine::~RunMachine() = default;

void RunMachine::restore(const std::optional<StoredRun> &stored) {
  if (!stored) return;
  has_run_ = true;
  run_id_ = stored->run_id;
  run_name_ = stored->run_name;
  size_ = stored->size;
  chunks_ = stored->chunks;
  started_ = stored->started;
  replug_seen_ = stored->replug_seen;
  if (!stored->reason.empty()) reason_ = stored->reason;
  if (started_) remember_start(run_id_);
  switch (stored->state) {
    case BoxState::Failed:
    case BoxState::Stopped:
    case BoxState::Done:
      state_ = stored->state;
      break;
    case BoxState::Running:
    case BoxState::Stalled:
    case BoxState::Paused:
    case BoxState::Sent:
      // It never goes on by itself. The plotter may be in the middle of a
      // command: the person resets it.
      state_ = BoxState::Failed;
      reason_ = "interrupted";
      replug_seen_ = false;
      save_ = true;
      break;
    case BoxState::NoMachine:
    case BoxState::Idle:
    case BoxState::Loaded:
      // Idle without a reason is a run that was still loading.
      if (!started_ && !reason_) {
        reason_ = "interrupted";
        save_ = true;
      }
      break;
  }
}

bool RunMachine::active() const {
  return state_ == BoxState::Loaded || sending(state_);
}

void RunMachine::fill(StateView &view) const {
  view.state = state_;
  view.reason = reason_;
  if (!has_run_) return;
  view.run_id = run_id_;
  view.run_name = run_name_;
  view.bytes_total = size_;
  view.bytes_sent = bytes_sent_;
  view.chunks_total = chunks_;
  const bool takes_chunks = state_ == BoxState::Idle || state_ == BoxState::Loaded || state_ == BoxState::Running ||
                            state_ == BoxState::Stalled || state_ == BoxState::Paused;
  if (loading_ && !failing_ && takes_chunks && next_ < chunks_) view.chunk_next = next_;
}

std::optional<StoredRun> RunMachine::stored() const {
  if (!has_run_) return std::nullopt;
  StoredRun r;
  r.run_id = run_id_;
  r.run_name = run_name_;
  r.size = size_;
  r.chunks = chunks_;
  r.state = state_ == BoxState::NoMachine ? BoxState::Idle : state_;
  r.reason = reason_.value_or("");
  r.started = started_;
  r.replug_seen = replug_seen_;
  return r;
}

// Requests ---------------------------------------------------------------------

Outcome RunMachine::upload(const ParsedRequest &p) {
  if (p.kind != "stream") return Outcome::fail(ErrorCode::Kind, "This box only takes runs of the kind stream.");
  std::array<uint8_t, 32> sha{};
  if (!read_sha(p.sha256, sha) || p.size == 0 || p.chunks == 0) {
    return Outcome::fail(ErrorCode::BadRequest, "A run needs a size, chunks and a SHA-256 in 64 hex characters.");
  }
  if (state_ != BoxState::Idle && state_ != BoxState::Done && state_ != BoxState::NoMachine) {
    return Outcome::fail(ErrorCode::State, "The box takes a new run only when it is idle or done.");
  }
  if (!machine_) return Outcome::fail(ErrorCode::State, "No plotter is connected. Plug it in first.");
  if (was_started(p.run_id)) return Outcome::fail(ErrorCode::State, "This run id was started before. Use a new one.");

  clear_slots();
  has_run_ = true;
  run_id_ = p.run_id;
  run_name_ = p.name;
  size_ = p.size;
  sha_ = sha;
  chunks_ = p.chunks;
  next_ = 0;
  raw_received_ = 0;
  crypto_hash_sha256_init(&hash_->state);
  loading_ = true;
  started_ = false;
  failing_ = false;
  last_want_.reset();
  bytes_sent_ = 0;
  reason_.reset();
  reset_for_.reset();
  unplug_seen_ = false;
  replug_seen_ = false;
  state_ = BoxState::Idle;
  save_ = true;
  return Outcome::ok();
}

void RunMachine::chunk_begin(ConnId conn, const ParsedRequest &p) {
  release(conn);
  // The bytes go into a slot only when this chunk can be the next one. Else
  // the frames are read and thrown away, and the answer says why.
  if (!has_run_ || p.run_id != run_id_ || !loading_ || failing_ || p.index != next_) return;
  if (!p.packed_size || *p.packed_size == 0 || *p.packed_size > slot_bytes_) return;
  for (size_t slot = 0; slot < kSlots; slot++) {
    if (!slot_free(slot)) continue;
    const uint64_t packed = *p.packed_size;
    const uint64_t frames = packed / kMaxDataBytes + (packed % kMaxDataBytes != 0 ? 1 : 0);
    receiving_.push_back(Receiving{conn, slot, packed, frames, 0, 0, false});
    return;
  }
}

void RunMachine::chunk_data(ConnId conn, std::span<const uint8_t> data) {
  auto r = std::find_if(receiving_.begin(), receiving_.end(), [&](const Receiving &x) { return x.conn == conn; });
  if (r == receiving_.end()) return;
  r->frames_seen++;
  if (r->bad) return;
  // Every frame is full except the last (protocol.md "Frames"). Together the
  // expected sizes are packed_size, which fits in the slot.
  const uint64_t expected = r->frames_seen < r->frames ? kMaxDataBytes : r->packed - kMaxDataBytes * (r->frames - 1);
  if (r->frames_seen > r->frames || data.size() != expected) {
    r->bad = true;
    return;
  }
  std::memcpy(slot_memory_.slot(r->slot) + r->len, data.data(), data.size());
  r->len += data.size();
}

Outcome RunMachine::chunk_end(ConnId conn, const ParsedRequest &p, uint64_t now_ms) {
  std::optional<Receiving> got;
  auto r = std::find_if(receiving_.begin(), receiving_.end(), [&](const Receiving &x) { return x.conn == conn; });
  if (r != receiving_.end()) {
    got = *r;
    receiving_.erase(r);
  }

  // The order of protocol.md ("chunk").
  std::array<uint8_t, 32> sha{};
  if (!read_sha(p.sha256, sha)) return Outcome::fail(ErrorCode::BadRequest, "The SHA-256 needs 64 hex characters.");
  if (!has_run_ || p.run_id != run_id_) return Outcome::fail(ErrorCode::UnknownRun, "The box has no run with this id.");
  if (p.index >= chunks_) return Outcome::fail(ErrorCode::BadRequest, "The run has no chunk with this index.");
  if (p.index < next_) return Outcome::dup();
  if (!loading_ || failing_) return Outcome::fail(ErrorCode::State, "This run takes no more chunks.");
  if (p.index != next_) return Outcome::fail(ErrorCode::State, "The box wants another chunk next. See chunk_next.");
  if (queued_ >= kSlots) return Outcome::fail(ErrorCode::State, "No slot is free. Wait for want.");

  const uint64_t packed = p.packed_size.value_or(0);
  const bool fits = packed > 0 && packed <= slot_bytes_ && p.size > 0 && p.size <= chunk_max_bytes_;
  if (fits && !got) {
    // Another connection had the free slot when this chunk began.
    return Outcome::fail(ErrorCode::State, "The box could not keep this chunk. Send it again.");
  }
  const bool last = p.index + 1 == chunks_;
  Hash run_hash = *hash_;
  const bool passed = fits && !got->bad && got->len == packed &&
                      check_chunk(std::span<const uint8_t>(slot_memory_.slot(got->slot), got->len), p.size, sha,
                                  driver_, last, &run_hash.state)
                          .ok;
  if (!passed) {
    if (!started_) {
      drop("chunk_check");
    } else {
      // The chunk being fed (it was checked) finishes; then the run fails.
      // It fails here only when the plotter already accepted every byte it
      // was given. Else feed() ends it once it did.
      failing_ = true;
      if (failing_done(now_ms)) end(BoxState::Failed, "chunk_check", now_ms);
    }
    return Outcome::fail(ErrorCode::ChunkCheck, "The chunk did not pass the check. Nothing of it was sent.");
  }

  *hash_ = run_hash;
  raw_received_ += p.size;
  queue_[queued_++] = Filled{got->slot, got->len, std::nullopt};
  next_++;
  if (last) {
    uint8_t digest[32];
    crypto_hash_sha256_final(&hash_->state, digest);
    if (raw_received_ != size_ || sodium_memcmp(digest, sha_.data(), 32) != 0) {
      if (started_) {
        end(BoxState::Failed, "run_check", now_ms);
      } else {
        drop("run_check");
      }
      return Outcome::fail(ErrorCode::RunCheck, "The whole run does not match its size or SHA-256.");
    }
  }
  if (state_ == BoxState::Idle && next_ >= std::min<uint32_t>(kSlots, chunks_)) {
    state_ = BoxState::Loaded;
    loaded_at_ms_ = now_ms;
  } else if (state_ == BoxState::Stalled) {
    state_ = BoxState::Running;
  }
  want_next();
  return Outcome::ok();
}

void RunMachine::release(ConnId conn) {
  receiving_.erase(
      std::remove_if(receiving_.begin(), receiving_.end(), [&](const Receiving &x) { return x.conn == conn; }),
      receiving_.end());
}

std::optional<Outcome> RunMachine::check_run(const ParsedRequest &p) const {
  if (!has_run_) return Outcome::fail(ErrorCode::State, "The box has no run.");
  if (p.run_id != run_id_) return Outcome::fail(ErrorCode::UnknownRun, "The box has no run with this id.");
  return std::nullopt;
}

Outcome RunMachine::start(const ParsedRequest &p, bool holder) {
  if (auto o = check_run(p)) return *o;
  if (!holder) return Outcome::fail(ErrorCode::State, "Only the app that holds the box can start. Send hold first.");
  if (started_) return Outcome::ok();  // a repeat
  if (state_ != BoxState::Loaded) return Outcome::fail(ErrorCode::State, "The run is not loaded.");
  std::string why;
  if (!driver_.ready_for_start(why)) {
    return Outcome::fail(ErrorCode::State, "The plotter is not ready. Check it and start again.");
  }
  started_ = true;
  remember_start(run_id_);
  driver_.begin_run();
  bytes_sent_ = 0;
  offered_ = 0;
  command_.clear();
  command_sent_ = 0;
  state_ = BoxState::Running;
  save_ = true;
  return Outcome::ok();
}

Outcome RunMachine::pause(const ParsedRequest &p) {
  if (auto o = check_run(p)) return *o;
  if (state_ == BoxState::Paused || press_pause()) return Outcome::ok();
  return Outcome::fail(ErrorCode::State, "The run is not running.");
}

bool RunMachine::press_pause() {
  if (state_ != BoxState::Running && state_ != BoxState::Stalled) return false;
  // No new command starts. A command the driver took in part still finishes
  // (see feed): that is the next safe point.
  state_ = BoxState::Paused;
  return true;
}

Outcome RunMachine::resume(const ParsedRequest &p, bool holder) {
  if (auto o = check_run(p)) return *o;
  if (!holder) return Outcome::fail(ErrorCode::State, "Only the app that holds the box can resume. Send hold first.");
  if (state_ == BoxState::Paused) {
    // The next tick feeds again, or finds the run stalled.
    state_ = BoxState::Running;
    return Outcome::ok();
  }
  if (state_ == BoxState::Running || state_ == BoxState::Stalled) return Outcome::ok();
  return Outcome::fail(ErrorCode::State, "The run is not paused.");
}

Outcome RunMachine::stop(const ParsedRequest &p, uint64_t now_ms) {
  if (auto o = check_run(p)) return *o;
  if (sending(state_)) {
    end(BoxState::Stopped, std::nullopt, now_ms);
  } else if ((state_ == BoxState::Idle || state_ == BoxState::Loaded) && loading_) {
    drop("stopped");
  }
  return Outcome::ok();
}

Outcome RunMachine::reset_done(const ParsedRequest &p) {
  if (auto o = check_run(p)) return *o;
  if (state_ == BoxState::Failed || state_ == BoxState::Stopped) {
    if (!replug_seen_ || !machine_) {
      return Outcome::fail(ErrorCode::State,
                           "Unplug the plotter, reset it with its own button and plug it in again first.");
    }
    state_ = BoxState::Idle;
    reason_.reset();
    reset_for_ = run_id_;
    unplug_seen_ = false;
    replug_seen_ = false;
    save_ = true;
    return Outcome::ok();
  }
  if (state_ == BoxState::Idle && reset_for_ == run_id_) return Outcome::ok();  // a repeat
  return Outcome::fail(ErrorCode::State, "The run did not fail and was not stopped.");
}

Outcome RunMachine::machine_stopped(const ParsedRequest &p, uint64_t now_ms) {
  if (auto o = check_run(p)) return *o;
  if (state_ == BoxState::Sent) {
    end(BoxState::Done, std::nullopt, now_ms);
    return Outcome::ok();
  }
  if (state_ == BoxState::Done) return Outcome::ok();  // a repeat
  return Outcome::fail(ErrorCode::State, "The run is not sent yet.");
}

// The machine ------------------------------------------------------------------

void RunMachine::machine_connected() {
  machine_ = true;
  if (state_ == BoxState::NoMachine) {
    state_ = BoxState::Idle;
  } else if ((state_ == BoxState::Failed || state_ == BoxState::Stopped) && unplug_seen_ && !replug_seen_) {
    // The reset mark: reset_done may come now. It is kept in flash.
    replug_seen_ = true;
    save_ = true;
  }
}

void RunMachine::machine_disconnected(uint64_t now_ms) {
  machine_ = false;
  switch (state_) {
    case BoxState::Running:
    case BoxState::Stalled:
    case BoxState::Paused:
    case BoxState::Sent:
      end(BoxState::Failed, "unplugged", now_ms);
      unplug_seen_ = true;
      break;
    case BoxState::Failed:
    case BoxState::Stopped:
      unplug_seen_ = true;
      break;
    case BoxState::Idle:
    case BoxState::Loaded:
    case BoxState::Done:
      if (loading_ && !started_) drop("unplugged");
      // done is kept in flash; no_machine is not (it is stored as idle). So
      // after a power loss the box comes back as no_machine, not as done.
      if (state_ == BoxState::Done) save_ = true;
      state_ = BoxState::NoMachine;
      break;
    case BoxState::NoMachine:
      break;
  }
}

void RunMachine::tick(uint64_t now_ms) {
  if (state_ == BoxState::Loaded && now_ms >= loaded_at_ms_ && now_ms - loaded_at_ms_ >= kLoadTimeoutMs) {
    drop("not started");
  }
  feed(now_ms);
  if (state_ == BoxState::Sent && driver_.machine_idle(now_ms)) end(BoxState::Done, std::nullopt, now_ms);
  want_next();
}

RunMachine::Filled *RunMachine::feeding() {
  for (size_t i = 0; i < queued_; i++) {
    if (!queue_[i].end) return &queue_[i];
  }
  return nullptr;
}

void RunMachine::feed(uint64_t now_ms) {
  if (!sending(state_)) return;
  if (driver_.write_failed()) {
    end(BoxState::Failed, "write_error", now_ms);
    return;
  }
  for (;;) {
    if (command_sent_ < command_.size()) {
      // A command the driver took in part finishes, also when paused.
      if (state_ != BoxState::Running && state_ != BoxState::Paused) break;
      const std::span<const uint8_t> rest = std::span<const uint8_t>(command_).subspan(command_sent_);
      const size_t took = std::min(driver_.offer(rest, now_ms), rest.size());
      command_sent_ += took;
      offered_ += took;
      if (driver_.write_failed()) {
        end(BoxState::Failed, "write_error", now_ms);
        return;
      }
      if (command_sent_ < command_.size()) break;  // the machine is full
      continue;
    }
    // A command boundary: a safe point.
    if (state_ != BoxState::Running) break;
    Filled *slot = feeding();
    if (slot == nullptr) {
      // The chunk boundary before a chunk that failed its check: nothing
      // more is offered. The run fails below, once the plotter accepted it all.
      if (failing_) break;
      // With chunks missing the run waits for the next one. Else it waits
      // for the plotter to accept the rest (below).
      if (next_ < chunks_) state_ = BoxState::Stalled;
      break;
    }
    if (!reader_) {
      reader_ = std::make_unique<ChunkReader>(std::span<const uint8_t>(slot_memory_.slot(slot->slot), slot->packed));
    }
    if (reader_->next_command(command_) == 0) {
      if (reader_->failed()) {
        // A checked chunk does not unpack: the box ran out of memory.
        end(BoxState::Failed, "box_error", now_ms);
        return;
      }
      // The driver took its last command. The slot is free once the plotter
      // accepted it.
      reader_.reset();
      slot->end = offered_;
      continue;
    }
    command_sent_ = 0;
  }
  bytes_sent_ = driver_.accepted(now_ms);
  while (queued_ > 0 && queue_[0].end && bytes_sent_ >= *queue_[0].end) {
    queue_[0] = queue_[1];
    queued_--;
    want_next();
  }
  // A chunk failed its check: the run ends when the chunk before it is
  // written. In running, stalled, and paused with no command left of a
  // checked chunk.
  if (failing_done(now_ms)) {
    end(BoxState::Failed, "chunk_check", now_ms);
    return;
  }
  // The plotter accepted the last command.
  if (state_ == BoxState::Running && queued_ == 0 && next_ >= chunks_) state_ = BoxState::Sent;
}

bool RunMachine::failing_done(uint64_t now_ms) {
  if (!failing_ || command_sent_ < command_.size() || feeding() != nullptr) return false;
  // Every offered byte is accepted (written to the machine).
  bytes_sent_ = driver_.accepted(now_ms);
  return bytes_sent_ >= offered_;
}

void RunMachine::end(BoxState state, std::optional<std::string> reason, uint64_t now_ms) {
  if (started_ && sending(state_)) {
    bytes_sent_ = driver_.accepted(now_ms);
    driver_.end_run();
  }
  state_ = state;
  reason_ = std::move(reason);
  loading_ = false;
  failing_ = false;
  clear_slots();
  // A new end: the plotter must be unplugged and plugged in again after it.
  unplug_seen_ = false;
  replug_seen_ = false;
  save_ = true;
}

void RunMachine::drop(const char *reason) {
  state_ = machine_ ? BoxState::Idle : BoxState::NoMachine;
  reason_ = reason;
  loading_ = false;
  failing_ = false;
  clear_slots();
  save_ = true;
}

void RunMachine::clear_slots() {
  // A chunk whose frames are still coming is not kept for a later run.
  receiving_.clear();
  queued_ = 0;
  reader_.reset();
  command_.clear();
  command_sent_ = 0;
}

bool RunMachine::slot_free(size_t slot) const {
  for (size_t i = 0; i < queued_; i++) {
    if (queue_[i].slot == slot) return false;
  }
  return std::none_of(receiving_.begin(), receiving_.end(), [&](const Receiving &r) { return r.slot == slot; });
}

void RunMachine::want_next() {
  if (state_ != BoxState::Running && state_ != BoxState::Stalled && state_ != BoxState::Paused) return;
  if (!loading_ || failing_ || next_ >= chunks_ || last_want_ == next_) return;
  bool free = false;
  for (size_t slot = 0; slot < kSlots; slot++) free = free || slot_free(slot);
  if (!free) return;
  // One chunk at a time, and never twice for the same index.
  last_want_ = next_;
  want_ = next_;
}

void RunMachine::remember_start(const std::string &run_id) {
  // Only the ring counts here: the current run is already marked started.
  if (std::any_of(started_ids_.begin(), started_ids_.end(), [&](const std::string &id) { return id == run_id; })) {
    return;
  }
  started_ids_[started_pos_] = run_id;
  started_pos_ = (started_pos_ + 1) % kRememberedStarts;
}

bool RunMachine::was_started(std::string_view run_id) const {
  if (has_run_ && started_ && run_id_ == run_id) return true;
  return std::any_of(started_ids_.begin(), started_ids_.end(),
                     [&](const std::string &id) { return !id.empty() && id == run_id; });
}

std::optional<uint32_t> RunMachine::take_want() {
  std::optional<uint32_t> w = want_;
  want_.reset();
  return w;
}

bool RunMachine::take_save() {
  const bool s = save_;
  save_ = false;
  return s;
}

}  // namespace maker_uplink::core
