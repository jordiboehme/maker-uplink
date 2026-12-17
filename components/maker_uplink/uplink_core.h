// The Uplink protocol core of the box. Sans-IO: it takes bytes per connection,
// button presses, machine events and the time, and gives back bytes per
// connection and bytes for the driver. Randomness, storage, slot memory and the
// driver are injected (uplink_ports.h).
//
// ONE THREAD: every call into Core comes from one thread. The hub runs it in
// one "uplink" task. The USB side reaches the core only through Driver (offer
// never blocks). The main loop reads copies made by snapshot().
//
// TIME: the time is always the now_ms argument. The core never sleeps and
// never reads a clock.
//
// CONNECTIONS: the hub calls on_connect for each accepted socket and passes
// every received byte to on_bytes. After each call it drains take_output and
// writes those bytes to the socket. When wants_close is true it drains
// take_output once more, closes the socket and calls on_disconnect. A socket
// that the peer closed also ends with on_disconnect. tick runs often (every
// few milliseconds while a run streams, at least every second otherwise): it
// closes idle connections and those whose handshake did not come within 5 s,
// and sends held-back state pushes. The core caps connections only once their
// intro is accepted: the hub caps the sockets it accepts.
//
// MEMORY: sessions live on the heap. Each admitted connection has a 64 KiB
// frame buffer, a receive buffer of up to one frame (64 KiB), a send plaintext
// and a send ciphertext of up to one message each (64 KiB each at most; a
// state is under 45 KiB), and an output queue of at most kMaxQueuedOutputBytes
// (256 KiB; full only while the app does not read). So one connection takes at
// most 512 KiB, and kMaxConnections of them at most 2 MiB. The JSON of one
// request takes at most kJsonMemoryBytes while it is read.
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

#include "uplink_hold.h"
#include "uplink_messages.h"
#include "uplink_pairing.h"
#include "uplink_ports.h"
#include "uplink_run.h"
#include "uplink_session.h"
#include "uplink_types.h"

namespace maker_uplink::core {

struct Config {
  std::string box_id;
  std::string name;
  std::string firmware;
  std::string board;
  size_t slot_bytes = 2097152;
  size_t chunk_max_bytes = 8388608;
};

struct Snapshot {
  StateView state;
  bool pairing_open = false;
  size_t key_count = 0;
  size_t connections = 0;
  bool update_requested = false;
};

// Box limits.
constexpr size_t kMaxConnections = 4;
// For this long after a wait begins, a short press sends no event for it.
constexpr uint64_t kButtonDeadTimeMs = 1000;

class Core final : private SessionHost {
 public:
  Core(const Config &config, Driver &driver, Store &store, Random &random, SlotMemory &slots, uint64_t now_ms);
  ~Core();
  Core(const Core &) = delete;
  Core &operator=(const Core &) = delete;

  // Connections.
  ConnId on_connect(uint64_t now_ms);
  void on_bytes(ConnId conn, std::span<const uint8_t> bytes, uint64_t now_ms);
  void on_disconnect(ConnId conn, uint64_t now_ms);
  size_t take_output(ConnId conn, uint8_t *out, size_t cap);
  bool wants_close(ConnId conn) const;

  // Events.
  void on_press(Press press, uint64_t now_ms);
  void on_machine_connected(const MachineInfo &machine, uint64_t now_ms);
  void on_machine_disconnected(uint64_t now_ms);
  // Timers, and it feeds the driver.
  void tick(uint64_t now_ms);

  Snapshot snapshot() const;

 private:
  // SessionHost.
  uint8_t admit(Session &s, const IntroResult &intro, std::array<uint8_t, 32> &psk, uint64_t now_ms) override;
  void opened(Session &s, uint64_t now_ms) override;
  void received(Session &s, std::span<const uint8_t> plaintext, uint64_t now_ms) override;

  // Requests. route() maps each request type to its handler.
  using Handler = void (Core::*)(Session &s, const ParsedRequest &p, uint64_t now_ms);
  struct Route {
    Handler handler;
    bool keyed;    // allowed on a keyed connection
    bool pairing;  // allowed on a pairing connection
  };
  static Route route(RequestType type);
  void dispatch(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void chunk_data(Session &s, std::span<const uint8_t> data, uint64_t now_ms);

  void on_state(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_hold(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_release(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_waiting(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_pair(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_unpair(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_upload(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_chunk(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_run_request(Session &s, const ParsedRequest &p, uint64_t now_ms);
  void on_update(Session &s, const ParsedRequest &p, uint64_t now_ms);

  void answer(Session &s, uint32_t req, const RunMachine::Outcome &outcome);
  void answer_ok(Session &s, uint32_t req, const OkExtras &extras = {});
  void answer_error(Session &s, uint32_t req, ErrorCode code, std::string_view message);
  void answer_busy(Session &s, uint32_t req, uint64_t now_ms);

  // The button.
  void short_press(uint64_t now_ms);
  // True when a pair waited for the press (it is confirmed now).
  bool confirm_pair();
  // True when a wait with a wait_id is past its dead time (the event went to
  // every connection that holds the box).
  bool button_event(uint64_t now_ms);
  // Removes every key, closes every connection and the pairing window. A
  // pair that waits gets pair_failed with closed first.
  void wipe_keys(uint64_t now_ms);
  // Closes the window when it ran out. A pair that waited gets pair_failed
  // with timeout. Then every pairing connection closes, except `keep`: a pair
  // request on it still gets its answer.
  void expire_pairing(uint64_t now_ms, const Session *keep = nullptr);
  // The window is closed: every pairing connection except `keep` closes.
  void close_pairing_connections(const Session *keep = nullptr);

  // Sends the state to every open connection whose gate lets it through.
  void push_state(uint64_t now_ms);
  // Saves and sends the want that the run machine left behind.
  void run_effects();
  // Frees the slots that closed connections were reading chunks into.
  void release_closed();
  StateView state_view() const;

  Session *find(ConnId conn);
  const Session *find(ConnId conn) const;
  void close(Session &s, uint64_t now_ms);
  size_t admitted_count() const;
  bool is_holder(const Session &s) const;
  // Tells the hold whether a connection that holds the box is open.
  void refresh_presence(uint64_t now_ms);
  bool run_active() const;
  void save();

  Config config_;
  Driver &driver_;
  Store &store_;
  Random &random_;
  Persisted persisted_;
  Hold hold_;
  std::vector<std::unique_ptr<Session>> sessions_;
  ConnId next_id_ = 1;
  RunMachine runs_;
  std::optional<MachineInfo> machine_;
  std::optional<WaitView> waiting_;
  uint64_t wait_set_ms_ = 0;  // when the wait was last set or replaced
  Pairing pairing_;
  bool update_requested_ = false;
};

}  // namespace maker_uplink::core
