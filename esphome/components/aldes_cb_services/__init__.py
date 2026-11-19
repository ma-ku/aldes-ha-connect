"""API services of the AldesConnect Box clone (write/write_raw/flush/arm/stop/usb_on).

A separate component because ESPHome service names need their own entry format
in YAML. It attaches to exactly one `aldes_cb` and exposes that component's
services on the native API (requires `api: custom_services: true`).
"""

import esphome.codegen as cg
import esphome.config_validation as cv

from esphome.components.aldes_cb import AldesCB

CODEOWNERS = ["@kikisarem"]
DEPENDENCIES = ["aldes_cb"]

CONF_ALDES_CB_ID = "aldes_cb_id"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ALDES_CB_ID): cv.use_id(AldesCB),
    }
)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    cg.add(parent.enable_services())
