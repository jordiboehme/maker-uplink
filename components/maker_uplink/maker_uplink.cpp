#include "maker_uplink.h"
#include "esphome/core/log.h"
#include "esphome/core/string_ref.h"

namespace esphome::maker_uplink {

static const char *const TAG = "maker_uplink";

bool UploadBlock::canHandle(AsyncWebServerRequest *request) const {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  return request->method() == HTTP_POST && request->url_to(url_buf) == "/update";
}

void UploadBlock::handleRequest(AsyncWebServerRequest *request) {
  ESP_LOGW(TAG, "Firmware upload refused");
  request->send(403, "text/plain", "This box takes no firmware files here. Use https://uplink.flatcraft.diy");
}

void MakerUplink::setup() {
  web_server_base::global_web_server_base->add_handler_without_auth(&this->upload_block_);
}

void MakerUplink::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Maker Uplink:\n"
                "  Machine support: none yet");
}

}  // namespace esphome::maker_uplink
