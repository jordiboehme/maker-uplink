#include "uplink_hold.h"

#include <string>
#include <utility>

namespace maker_uplink::core {

Hold::Hold(std::optional<StoredHold> stored, uint64_t now_ms) : stored_(std::move(stored)) {
  if (stored_) away_since_ms_ = now_ms;
}

Hold::Outcome Hold::hold(const Request &req, bool run_active, uint64_t now_ms, bool &changed) {
  changed = false;
  Outcome outcome = Outcome::Held;
  if (stored_ && stored_->holder_id != req.holder_id) {
    // A hold never ends by itself. Another app may take it over only when the
    // holder was away long enough and no run is active.
    const bool away_long = away_since_ms_ && now_ms >= *away_since_ms_ && now_ms - *away_since_ms_ >= kTakeOverAfterMs;
    if (!req.take_over || !away_long || run_active) return Outcome::Busy;
    outcome = Outcome::TookOver;
  }
  StoredHold next{std::string(req.holder_id), std::string(req.job_id), std::string(req.job_name),
                  std::string(req.holder_name)};
  changed = !stored_ || stored_->holder_id != next.holder_id || stored_->job_id != next.job_id ||
            stored_->job_name != next.job_name || stored_->holder_name != next.holder_name;
  stored_ = std::move(next);
  away_since_ms_.reset();
  return outcome;
}

bool Hold::release(std::string_view holder_id, bool &changed) {
  changed = false;
  if (!stored_) return true;
  if (stored_->holder_id != holder_id) return false;
  stored_.reset();
  away_since_ms_.reset();
  changed = true;
  return true;
}

void Hold::set_present(bool present, uint64_t now_ms) {
  if (!stored_ || present) {
    away_since_ms_.reset();
  } else if (!away_since_ms_) {
    away_since_ms_ = now_ms;
  }
}

std::optional<HolderView> Hold::view() const {
  if (!stored_) return std::nullopt;
  return HolderView{stored_->job_id, stored_->job_name, stored_->holder_name};
}

std::optional<uint64_t> Hold::away_s(uint64_t now_ms) const {
  if (!stored_ || !away_since_ms_) return std::nullopt;
  return now_ms > *away_since_ms_ ? (now_ms - *away_since_ms_) / 1000 : 0;
}

}  // namespace maker_uplink::core
