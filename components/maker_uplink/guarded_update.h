#pragma once
#include "esphome/core/defines.h"
#ifdef USE_UPDATE
#include "esphome/components/http_request/ota/ota_http_request.h"
#include "esphome/components/http_request/update/http_request_update.h"
#include "esphome/components/update/update_entity.h"
#include "esphome/core/component.h"
#include "maker_uplink.h"

namespace esphome::maker_uplink {

/// The update entity people see. Refuses to install while a run is active.
class GuardedUpdate : public update::UpdateEntity, public Component {
 public:
  void setup() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  void perform(bool force) override;
  void check() override { this->checker_->check(); }

  void set_parent(MakerUplink *parent) { this->parent_ = parent; }
  void set_checker(http_request::HttpRequestUpdate *checker) { this->checker_ = checker; }
  void set_ota(http_request::OtaHttpRequestComponent *ota) { this->ota_ = ota; }

 protected:
  void on_checker_state_();
  void refuse_();

  MakerUplink *parent_{nullptr};
  http_request::HttpRequestUpdate *checker_{nullptr};
  http_request::OtaHttpRequestComponent *ota_{nullptr};
};

}  // namespace esphome::maker_uplink
#endif
