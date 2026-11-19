"""text_sensor: diagnostics and value-backed text.

Diagnostic keys (``log``, ``status``, ``frame``, ``frame_event``) keep the Pico
line format. A generic entry references ``aldes_cb.values`` and formats the
decoded value:

    text_sensor:
      - platform: aldes_cb
        aldes_cb_id: cb
        aldes_value: air_mode
        name: "Air mode"
        format: label        # label | raw | hex | datetime

``label`` uses ``values.<key>.write.options``; without options it falls back to
the raw value. ``datetime`` formats a FAT-clock epoch as ISO-8601 UTC.
"""

import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_ENTITY_CATEGORY,
    CONF_ICON,
    CONF_ID,
    ENTITY_CATEGORY_DIAGNOSTIC,
)
from esphome.helpers import cpp_string_escape

from . import (
    CONF_ALDES_CB_ID,
    CONF_ALDES_VALUE,
    CONF_FORMAT,
    CONF_OPTIONS,
    PLATFORM_SCHEMA_BASE,
    TextSink,
    ValueSink,
    get_time_program_config,
    get_value_config,
    new_sink,
    sink_schema,
)

DEPENDENCIES = ["aldes_cb"]

CONF_LOG = "log"
CONF_STATUS = "status"
CONF_FRAME = "frame"
CONF_FRAME_EVENT = "frame_event"
CONF_COMPUTED = "computed"
CONF_PROGRAM = "program"

# key -> (setter on the component, icon, default entity_category)
TEXTS = {
    CONF_LOG: ("set_log_sink", "mdi:text-box-outline", ENTITY_CATEGORY_DIAGNOSTIC),
    CONF_STATUS: (
        "set_status_text",
        "mdi:information-outline",
        ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    CONF_FRAME: ("set_frame_text", "mdi:code-braces", ENTITY_CATEGORY_DIAGNOSTIC),
    # Frames should appear in HA history, so they are not diagnostic entities.
    CONF_FRAME_EVENT: ("set_frame_event_text", "mdi:code-json", None),
}


def _fixed_schema(icon, category):
    extra = {cv.Optional(CONF_ICON, default=icon): cv.icon}
    if category is not None:
        extra[cv.Optional(CONF_ENTITY_CATEGORY, default=category)] = cv.entity_category
    return text_sensor.text_sensor_schema(
        text_sensor.text_sensor_ns.class_("TextSensor")
    ).extend(sink_schema(TextSink)).extend(extra)


# The platform itself is not a device: the ID stays empty; the entities
# carry their own IDs (like ld2410/sensor.py).
FIXED_SCHEMA = PLATFORM_SCHEMA_BASE.extend(
    {cv.GenerateID(CONF_ID): cv.declare_id(cg.EntityBase)}
).extend(
    {
        cv.Optional(key): _fixed_schema(icon, category)
        for key, (_setter, icon, category) in TEXTS.items()
    }
)

GENERIC_SCHEMA = (
    text_sensor.text_sensor_schema(
        text_sensor.text_sensor_ns.class_("TextSensor")
    )
    .extend(PLATFORM_SCHEMA_BASE)
    .extend(
        {
            cv.Required(CONF_ALDES_VALUE): cv.string,
            cv.Optional(CONF_FORMAT, default="label"): cv.one_of(
                "label", "raw", "hex", "datetime", lower=True
            ),
        }
    )
    .extend(sink_schema(ValueSink))
)

def _validate_computed(config):
    computed = config[CONF_COMPUTED]
    if computed == "time_program":
        if CONF_PROGRAM not in config:
            raise cv.Invalid("computed: time_program requires program")
    elif CONF_PROGRAM in config:
        raise cv.Invalid("program is only valid with computed: time_program")
    return config


COMPUTED_SCHEMA = cv.All(
    text_sensor.text_sensor_schema(
        text_sensor.text_sensor_ns.class_("TextSensor")
    )
    .extend(PLATFORM_SCHEMA_BASE)
    .extend(
        {
            cv.Required(CONF_COMPUTED): cv.one_of(
                "vacation_state", "time_program", lower=True
            ),
            cv.Optional(CONF_PROGRAM): cv.one_of("a", "b", "c", "d", lower=True),
        }
    )
    .extend(sink_schema(TextSink)),
    _validate_computed,
)

CONFIG_SCHEMA = cv.Any(FIXED_SCHEMA, GENERIC_SCHEMA, COMPUTED_SCHEMA)


async def _generic_to_code(parent, config):
    name = config[CONF_ALDES_VALUE]
    sink = await new_sink(ValueSink, parent, config)
    var = await text_sensor.new_text_sensor(config)
    cg.add(parent.add_value_sink(name, sink))

    fmt = config[CONF_FORMAT]
    options = get_value_config(name).get("write", {}).get(CONF_OPTIONS, {})
    if fmt == "label":
        cases = " ".join(
            f"case {int(raw)}: state = {cpp_string_escape(str(label))}; break;"
            for raw, label in sorted(options.items())
        )
        body = (
            "std::string state; "
            f"switch (raw) {{ {cases} default: state = std::to_string(raw); break; }} "
            f"{var}->publish_state(state);"
        )
    elif fmt == "raw":
        body = f"{var}->publish_state(std::to_string(raw));"
    elif fmt == "hex":
        body = (
            'char buf[16]; snprintf(buf, sizeof(buf), "0x%02X", raw); '
            f"{var}->publish_state(buf);"
        )
    else:
        body = f"{var}->publish_state(esphome::aldes_cb::format_epoch_datetime(value));"

    cg.add(
        sink.add_on_value_callback(
            cg.RawExpression(
                f"[](float value, uint32_t raw, bool valid) "
                f'{{ if (!valid) {{ {var}->publish_state(""); return; }} {body} }}'
            )
        )
    )


async def to_code(config):
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    if CONF_COMPUTED in config:
        if config[CONF_COMPUTED] == "time_program" and not get_time_program_config():
            raise cv.Invalid("computed: time_program requires aldes_cb.time_program")
        sink = await new_sink(TextSink, parent, config)
        var = await text_sensor.new_text_sensor(config)
        cg.add(
            sink.add_on_state_callback(
                cg.RawExpression(
                    f"[](std::string value) {{ {var}->publish_state(value); }}"
                )
            )
        )
        if config[CONF_COMPUTED] == "time_program":
            program = "abcd".index(config[CONF_PROGRAM])
            cg.add(parent.set_time_program_text(program, sink))
        else:
            cg.add(parent.set_vacation_state_text(sink))
        return
    if CONF_ALDES_VALUE in config:
        await _generic_to_code(parent, config)
        return

    for key, (setter, _icon, _category) in TEXTS.items():
        if key not in config:
            continue
        sub = config[key]
        sink = await new_sink(TextSink, parent, sub)
        cg.add(getattr(parent, setter)(sink))
        var = await text_sensor.new_text_sensor(sub)
        cg.add(
            sink.add_on_state_callback(
                cg.RawExpression(
                    f"[](std::string value) {{ {var}->publish_state(value); }}"
                )
            )
        )
