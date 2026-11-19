"""Generic select bound to an ``aldes_cb.values`` key.

``options`` are the HA labels. ``raw_values`` maps each option index to the
protocol's raw value (default: 0, 1, 2, ...). The read side publishes the raw
value through ``ControlSelect::publish_raw``; the write side queues
``request_write_raw``.
"""

import esphome.codegen as cg
from esphome.components import select
import esphome.config_validation as cv
from esphome.helpers import cpp_string_escape

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    CONF_OPTIONS,
    CONF_RAW_VALUES,
    PLATFORM_SCHEMA_BASE,
    ControlSelect,
    ValueSink,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb"]


def _validate_select(config):
    raw_values = config.get(CONF_RAW_VALUES, list(range(len(config[CONF_OPTIONS]))))
    if len(raw_values) != len(config[CONF_OPTIONS]):
        raise cv.Invalid("raw_values length must match options")
    return config


CONFIG_SCHEMA = cv.All(
    select.select_schema(ControlSelect)
    .extend(PLATFORM_SCHEMA_BASE)
    .extend(
        {
            cv.Required(CONF_ALDES_VALUE): cv.string,
            cv.Required(CONF_OPTIONS): cv.All(cv.ensure_list(cv.string), cv.Length(min=1)),
            cv.Optional(CONF_RAW_VALUES): cv.All(cv.ensure_list(cv.uint32_t), cv.Length(min=1)),
        }
    )
    .extend(sink_schema(ValueSink)),
    _validate_select,
)


async def to_code(config):
    name = config[CONF_ALDES_VALUE]
    raw_values = config.get(CONF_RAW_VALUES, list(range(len(config[CONF_OPTIONS]))))
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    sink = await new_sink(ValueSink, parent, config)
    var = await select.new_select(config, options=config[CONF_OPTIONS])

    cg.add(
        var.set_raw_values(
            cg.RawExpression(
                "std::vector<uint32_t>{"
                + ", ".join(str(value) for value in raw_values)
                + "}"
            )
        )
    )
    cg.add(parent.add_value_sink(name, sink))
    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f"{{ {var}->publish_raw(valid ? raw : NAN); }}"
            )
        )
    )
    name_lit = cpp_string_escape(name)
    cg.add(
        var.set_sink_index_callback(
            cg.RawExpression(
                f"[](size_t index) "
                f"{{ {parent}->request_write_raw({name_lit}, {var}->raw_value(index)); }}"
            )
        )
    )
