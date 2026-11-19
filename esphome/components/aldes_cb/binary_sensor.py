"""Binary sensor for a value or a computed vacation state."""

import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    PLATFORM_SCHEMA_BASE,
    ValueSink,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb", "binary_sensor"]

CONF_COMPUTED = "computed"
COMPUTED = {
    "vacation_active": "set_vacation_active_sensor",
    "freeze_protection": "set_freeze_protection_sensor",
}

VALUE_SCHEMA = (
    binary_sensor.binary_sensor_schema()
    .extend(PLATFORM_SCHEMA_BASE)
    .extend({cv.Required(CONF_ALDES_VALUE): cv.string})
    .extend(sink_schema(ValueSink))
)

COMPUTED_SCHEMA = (
    binary_sensor.binary_sensor_schema()
    .extend(PLATFORM_SCHEMA_BASE)
    .extend({cv.Required(CONF_COMPUTED): cv.one_of(*COMPUTED, lower=True)})
)

CONFIG_SCHEMA = cv.Any(VALUE_SCHEMA, COMPUTED_SCHEMA)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    var = await binary_sensor.new_binary_sensor(config)
    if CONF_COMPUTED in config:
        cg.add(getattr(parent, COMPUTED[config[CONF_COMPUTED]])(var))
        return

    sink = await new_sink(ValueSink, parent, config)
    cg.add(parent.add_value_sink(config[CONF_ALDES_VALUE], sink))
    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f"{{ {var}->publish_state(valid && value >= 0.5f); }}"
            )
        )
    )
