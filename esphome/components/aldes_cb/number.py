"""Generic number bound to an ``aldes_cb.values`` key with a write descriptor."""

import esphome.codegen as cg
from esphome.components import number
import esphome.config_validation as cv
from esphome.const import CONF_MAX_VALUE, CONF_MIN_VALUE, CONF_STEP
from esphome.helpers import cpp_string_escape

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    CONF_MAX,
    CONF_MIN,
    PLATFORM_SCHEMA_BASE,
    ControlNumber,
    ValueSink,
    get_value_config,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb"]

CONFIG_SCHEMA = (
    number.number_schema(ControlNumber)
    .extend(PLATFORM_SCHEMA_BASE)
    .extend(
        {
            cv.Required(CONF_ALDES_VALUE): cv.string,
            cv.Optional(CONF_MIN_VALUE): cv.float_,
            cv.Optional(CONF_MAX_VALUE): cv.float_,
            cv.Optional(CONF_STEP): cv.float_,
        }
    )
    .extend(sink_schema(ValueSink))
)


async def to_code(config):
    name = config[CONF_ALDES_VALUE]
    write = get_value_config(name).get("write", {})
    min_value = config.get(CONF_MIN_VALUE, write.get(CONF_MIN, 0.0))
    max_value = config.get(CONF_MAX_VALUE, write.get(CONF_MAX, 100.0))
    step = config.get(CONF_STEP, write.get(CONF_STEP, 1.0))

    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    sink = await new_sink(ValueSink, parent, config)
    var = await number.new_number(
        config, min_value=min_value, max_value=max_value, step=step
    )
    cg.add(parent.add_value_sink(name, sink))
    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f"{{ {var}->publish_state(valid ? value : NAN); }}"
            )
        )
    )
    name_lit = cpp_string_escape(name)
    cg.add(
        var.set_number_control_callback(
            cg.RawExpression(
                f"[](float value) {{ {parent}->request_write({name_lit}, value); }}"
            )
        )
    )
