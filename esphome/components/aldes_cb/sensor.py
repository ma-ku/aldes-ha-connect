"""Generic sensor bound to an ``aldes_cb.values`` key."""

import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    PLATFORM_SCHEMA_BASE,
    ValueSink,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb"]

CONFIG_SCHEMA = (
    sensor.sensor_schema()
    .extend(PLATFORM_SCHEMA_BASE)
    .extend({cv.Required(CONF_ALDES_VALUE): cv.string})
    .extend(sink_schema(ValueSink))
)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    sink = await new_sink(ValueSink, parent, config)
    var = await sensor.new_sensor(config)
    cg.add(parent.add_value_sink(config[CONF_ALDES_VALUE], sink))
    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f"{{ {var}->publish_state(valid ? value : NAN); }}"
            )
        )
    )
