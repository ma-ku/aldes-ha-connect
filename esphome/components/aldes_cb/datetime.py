"""Generic datetime bound to a FAT-clock ``aldes_cb.values`` key."""

import esphome.codegen as cg
from esphome.components import datetime
import esphome.config_validation as cv
from esphome.helpers import cpp_string_escape

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    PLATFORM_SCHEMA_BASE,
    ControlDatetime,
    ValueSink,
    get_value_config,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb", "datetime"]


CONFIG_SCHEMA = (
    datetime.datetime_schema(ControlDatetime)
    .extend(PLATFORM_SCHEMA_BASE)
    .extend({cv.Required(CONF_ALDES_VALUE): cv.string})
    .extend(sink_schema(ValueSink))
)


async def to_code(config):
    name = config[CONF_ALDES_VALUE]
    value = get_value_config(name)
    if value.get("read", {}).get("format") != "fat_clock":
        raise cv.Invalid("datetime requires a value with read.format: fat_clock")
    if not value.get("write"):
        raise cv.Invalid("datetime requires a value with a write descriptor")
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    sink = await new_sink(ValueSink, parent, config)
    var = await datetime.new_datetime(config)
    cg.add(parent.add_value_sink(name, sink))
    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f"{{ {var}->publish_raw(valid ? raw : 0); }}"
            )
        )
    )
    name_lit = cpp_string_escape(name)
    cg.add(
        var.set_datetime_control_callback(
            cg.RawExpression(
                "[](uint16_t year, uint8_t month, uint8_t day, uint8_t hour, "
                "uint8_t minute, uint8_t second) { "
                "uint32_t raw = 0; "
                "if (!aldes_fat_clock_encode_fields(year, month, day, hour, minute, second, &raw)) { "
                f"{parent}->log_line_(\"WRITE %s: invalid datetime\", {name_lit}); "
                "return; "
                "} "
                f"{parent}->request_write_raw({name_lit}, raw); "
                "}"
            )
        )
    )
