// Who holds the box (docs/protocol.md "Holding"). Plain rules, no I/O: the core
// tells it the time, whether a run is active and whether a connection that
// holds the box is open.
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "uplink_ports.h"
#include "uplink_types.h"

namespace maker_uplink::core {

class Hold {
 public:
  // Another app may take the hold over after the holder was away this long.
  static constexpr uint64_t kTakeOverAfterMs = 30ull * 60 * 1000;

  struct Request {
    std::string_view holder_id;
    std::string_view job_id;
    std::string_view job_name;
    std::string_view holder_name;
    bool take_over = false;
  };

  enum class Outcome {
    Held,      // the hold is the requester's (new, or again)
    TookOver,  // it was another holder's; the caller clears the wait
    Busy,      // another holder keeps it
  };

  // A stored hold has no connection yet: its holder is away from now_ms on.
  Hold(std::optional<StoredHold> stored, uint64_t now_ms);

  // A hold request. run_active: the state is loaded, running, stalled, paused
  // or sent. On Held and TookOver the requesting connection holds the box, so
  // the holder is present. changed tells whether the stored hold changed (and
  // must be saved).
  Outcome hold(const Request &req, bool run_active, uint64_t now_ms, bool &changed);
  // False when another holder holds the box. Releasing a box that nobody
  // holds is fine.
  bool release(std::string_view holder_id, bool &changed);
  // Whether a connection that holds the box for the holder is open.
  void set_present(bool present, uint64_t now_ms);

  bool held() const { return stored_.has_value(); }
  bool is_holder(std::string_view holder_id) const { return stored_ && stored_->holder_id == holder_id; }
  const std::optional<StoredHold> &stored() const { return stored_; }
  std::optional<HolderView> view() const;
  // Whole seconds since the holder last had a holding connection. Empty while
  // it has one, or when nobody holds the box.
  std::optional<uint64_t> away_s(uint64_t now_ms) const;

 private:
  std::optional<StoredHold> stored_;
  std::optional<uint64_t> away_since_ms_;
};

}  // namespace maker_uplink::core
