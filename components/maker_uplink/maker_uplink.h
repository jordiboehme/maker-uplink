#pragma once
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/component.h"

namespace esphome::maker_uplink {

/// Answers every firmware upload on the box's own pages with 403.
///
/// ESPHome's setup hotspot also takes a firmware file, without a password.
/// The first handler that matches wins, so this one registers earlier.
class UploadBlock : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;
  bool isRequestHandlerTrivial() const override { return false; }
};

/// The box. Knows whether a machine is working right now.
class MakerUplink : public Component {
 public:
  void setup() override;
  void dump_config() override;
  // Before ESPHome's upload handler, which registers at AFTER_WIFI.
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI + 10.0f; }

  /// While a run is active the box does not update or restart itself.
  bool run_active() const { return this->run_active_; }
  void set_run_active(bool active) { this->run_active_ = active; }

 protected:
  UploadBlock upload_block_;
  bool run_active_{false};
};

}  // namespace esphome::maker_uplink
