#include "guarded_update.h"
#ifdef USE_UPDATE
#include "esphome/core/log.h"

namespace esphome::maker_uplink {

static const char *const TAG = "maker_uplink.update";

void GuardedUpdate::setup() {
  this->checker_->add_on_state_callback([this]() { this->on_checker_state_(); });
}

void GuardedUpdate::on_checker_state_() {
  if (this->checker_->state == update::UPDATE_STATE_INSTALLING && this->parent_->run_active()) {
    // The checker got an order directly. It starts the download with a defer
    // after this callback, so this one runs first and takes the address away:
    // without an address the download does not start.
    this->defer([this]() {
      this->ota_->set_url("");
      this->refuse_();
    });
    return;
  }
  this->update_info_ = this->checker_->update_info;
  this->state_ = this->checker_->state;
  this->publish_state();
}

void GuardedUpdate::refuse_() {
  ESP_LOGW(TAG, "Update refused: the machine is working");
  this->publish_state();  // again, so nobody keeps showing "installing"
}

void GuardedUpdate::perform(bool force) {
  if (this->parent_->run_active()) {
    this->refuse_();
    return;
  }
  if (this->state_ != update::UPDATE_STATE_AVAILABLE && !force)
    return;
  this->checker_->perform(true);  // the checker's own state may be stale after a refusal
}

}  // namespace esphome::maker_uplink
#endif
