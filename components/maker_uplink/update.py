"""The box's firmware update: ESPHome's own check, with a veto during a run.

ESPHome's http_request update starts as soon as it is asked to. So it is set
to internal, and this entity stands in front of it: it shows the same state
and only passes the order on when no run is active. An order that reaches the
internal one directly is stopped too.
"""

import esphome.codegen as cg
from esphome.components import update
from esphome.components.http_request.ota import OtaHttpRequestComponent
from esphome.components.http_request.update import HttpRequestUpdate
import esphome.config_validation as cv

from . import CONF_MAKER_UPLINK_ID, MakerUplink, maker_uplink_ns

DEPENDENCIES = ["maker_uplink", "ota.http_request"]

CONF_CHECKER_ID = "checker_id"
CONF_OTA_ID = "ota_id"

GuardedUpdate = maker_uplink_ns.class_("GuardedUpdate", update.UpdateEntity, cg.Component)

CONFIG_SCHEMA = (
    update.update_schema(GuardedUpdate, device_class="firmware")
    .extend(
        {
            cv.GenerateID(CONF_MAKER_UPLINK_ID): cv.use_id(MakerUplink),
            cv.GenerateID(CONF_CHECKER_ID): cv.use_id(HttpRequestUpdate),
            cv.GenerateID(CONF_OTA_ID): cv.use_id(OtaHttpRequestComponent),
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
)


async def to_code(config):
    var = await update.new_update(config)
    await cg.register_component(var, config)
    cg.add(var.set_parent(await cg.get_variable(config[CONF_MAKER_UPLINK_ID])))
    cg.add(var.set_checker(await cg.get_variable(config[CONF_CHECKER_ID])))
    cg.add(var.set_ota(await cg.get_variable(config[CONF_OTA_ID])))
