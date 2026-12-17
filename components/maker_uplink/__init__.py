"""Maker Uplink: connects a maker machine to the network."""

from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID

DEPENDENCIES = ["network"]
AUTO_LOAD = ["web_server_base"]

CONF_MAKER_UPLINK_ID = "maker_uplink_id"

maker_uplink_ns = cg.esphome_ns.namespace("maker_uplink")
MakerUplink = maker_uplink_ns.class_("MakerUplink", cg.Component)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(MakerUplink),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)


# Plan 3 removes this when the hub builds the core.
def FILTER_SOURCE_FILES() -> list[str]:
    folder = Path(__file__).parent
    return sorted(p.name for p in folder.glob("uplink_*") if p.suffix in (".h", ".cpp"))
