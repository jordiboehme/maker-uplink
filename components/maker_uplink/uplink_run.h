// The run state machine (docs/protocol.md "States", "Chunks", "Loading and
// streaming"): upload, chunks into the two slots, start, pause, resume, stop,
// the machine events, feeding the driver and what goes to flash. Plain rules,
// no connections: the core turns each Outcome into an answer, and after each
// call it takes the want and the save this left behind.
//
// The driver gets whole commands from the slots, in order and once. A slot is
// free when the plotter accepted its last command (Driver::accepted). After a
// failed write, a stop or a failure, nothing more goes to the driver for that
// run.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "uplink_chunk.h"
#include "uplink_messages.h"
#include "uplink_ports.h"
#include "uplink_types.h"

namespace maker_uplink::core {

class RunMachine {
 public:
  static constexpr size_t kSlots = 2;
  // A loaded run that is not started within this time is dropped.
  static constexpr uint64_t kLoadTimeoutMs = 60000;
  // The box remembers this many run ids started since it started (and the
  // one in flash), so none is started twice.
  static constexpr size_t kRememberedStarts = 16;

  // What a request gets: ok, or an error with a message for people.
  struct Outcome {
    std::optional<ErrorCode> error;
    const char *message = "";
    bool duplicate = false;

    static Outcome ok() { return {}; }
    static Outcome dup() { return {std::nullopt, "", true}; }
    static Outcome fail(ErrorCode code, const char *message) { return {code, message, false}; }
  };

  // slot_bytes: what one slot holds (at most SlotMemory::slot_bytes()).
  RunMachine(Driver &driver, SlotMemory &slots, size_t slot_bytes, size_t chunk_max_bytes);
  ~RunMachine();
  RunMachine(const RunMachine &) = delete;
  RunMachine &operator=(const RunMachine &) = delete;

  // The run from flash, once, when the box starts. A started run that was
  // still going is failed with `interrupted`; one that was not started yet
  // is dropped with `interrupted`. Neither goes on by itself.
  void restore(const std::optional<StoredRun> &stored);

  BoxState state() const { return state_; }
  // What one slot holds: the smaller of the Config's slot_bytes and the slot
  // memory. hello sends this one.
  size_t slot_bytes() const { return slot_bytes_; }
  // loaded, running, stalled, paused or sent.
  bool active() const;
  void fill(StateView &view) const;
  // What goes to flash.
  std::optional<StoredRun> stored() const;

  // Requests. The core checked the hold where the request needs it (upload);
  // `holder` tells start and resume whether this connection holds the box.
  Outcome upload(const ParsedRequest &p);
  // A chunk: begin at its request (before the data frames), data for each
  // data frame, end once all frames were read. end answers.
  void chunk_begin(ConnId conn, const ParsedRequest &p);
  void chunk_data(ConnId conn, std::span<const uint8_t> data);
  Outcome chunk_end(ConnId conn, const ParsedRequest &p, uint64_t now_ms);
  // The connection is closed or its chunk is answered: its slot is free.
  void release(ConnId conn);
  Outcome start(const ParsedRequest &p, bool holder);
  Outcome pause(const ParsedRequest &p);
  Outcome resume(const ParsedRequest &p, bool holder);
  Outcome stop(const ParsedRequest &p, uint64_t now_ms);
  Outcome reset_done(const ParsedRequest &p);
  Outcome machine_stopped(const ParsedRequest &p, uint64_t now_ms);

  // The short press: true when it paused a running or stalled run.
  bool press_pause();
  void machine_connected();
  void machine_disconnected(uint64_t now_ms);
  // Timers, and it feeds the driver.
  void tick(uint64_t now_ms);

  // Left behind by the calls above. Taking clears them.
  std::optional<uint32_t> take_want();
  bool take_save();

 private:
  struct Filled {
    size_t slot;
    size_t packed;
    // Set when the driver took its last command: the run offset where it
    // ends. The slot is free once the plotter accepted that far.
    std::optional<uint64_t> end;
  };
  // A chunk whose data frames are being read into a slot.
  struct Receiving {
    ConnId conn;
    size_t slot;
    uint64_t packed;       // packed_size of the request
    uint64_t frames;       // data frames it has
    uint64_t frames_seen;  // data frames read so far
    size_t len;            // bytes in the slot so far
    bool bad;              // a frame broke the frame rules
  };
  struct Hash;

  // The checks every run request makes first: a run at all, and this run.
  std::optional<Outcome> check_run(const ParsedRequest &p) const;
  bool slot_free(size_t slot) const;
  void set_loaded(uint64_t now_ms);
  // Gives whole commands to the driver while it takes them, and frees the
  // slots the plotter accepted.
  void feed(uint64_t now_ms);
  // The slot whose commands are being given to the driver, if any.
  Filled *feeding();
  // A chunk failed its check after the start, nothing of a checked chunk is
  // left to offer, and the driver accepted every byte it took. The run may
  // fail now without dropping a byte of the chunk before the bad one.
  bool failing_done(uint64_t now_ms);
  // A started run ends: done, failed or stopped. Nothing more is sent.
  void end(BoxState state, std::optional<std::string> reason, uint64_t now_ms);
  // A run that was not started is dropped: idle (or no_machine) with reason.
  void drop(const char *reason);
  void clear_slots();
  void want_next();
  void remember_start(const std::string &run_id);
  bool was_started(std::string_view run_id) const;

  Driver &driver_;
  SlotMemory &slot_memory_;
  size_t slot_bytes_;
  size_t chunk_max_bytes_;

  BoxState state_ = BoxState::NoMachine;
  bool machine_ = false;
  std::optional<std::string> reason_;

  // The run, also after it ended (the last result), until the next upload.
  bool has_run_ = false;
  std::string run_id_;
  std::string run_name_;
  uint64_t size_ = 0;
  std::array<uint8_t, 32> sha_{};
  uint32_t chunks_ = 0;
  uint32_t next_ = 0;         // the next chunk index to receive
  uint64_t raw_received_ = 0;
  std::unique_ptr<Hash> hash_;  // of the raw chunks so far
  bool loading_ = false;      // loading or sending: chunks still count
  bool started_ = false;
  bool failing_ = false;      // a chunk failed its check after the start
  std::optional<uint32_t> last_want_;
  uint64_t loaded_at_ms_ = 0;
  uint64_t bytes_sent_ = 0;

  // The slots: chunks in order. The front ones may wait for the plotter to
  // accept them; the first one without an end is being fed.
  std::array<Filled, kSlots> queue_{};
  size_t queued_ = 0;
  std::unique_ptr<ChunkReader> reader_;  // of the slot being fed
  std::vector<uint8_t> command_;         // the command being sent
  size_t command_sent_ = 0;              // bytes of it the driver took
  uint64_t offered_ = 0;                 // run bytes the driver took
  std::vector<Receiving> receiving_;     // at most kSlots

  // The end of the last run: the plotter must be unplugged and plugged in
  // again before reset_done.
  bool unplug_seen_ = false;
  bool replug_seen_ = false;
  std::optional<std::string> reset_for_;

  std::array<std::string, kRememberedStarts> started_ids_;
  size_t started_pos_ = 0;

  std::optional<uint32_t> want_;
  bool save_ = false;
};

}  // namespace maker_uplink::core
