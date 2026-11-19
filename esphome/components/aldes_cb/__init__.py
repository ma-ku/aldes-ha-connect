"""AldesConnect-Box clone on ESP32-S3 (ESPHome-native).

The component exposes the Aldes USB CDC protocol and lets YAML describe which
scalars live in which frame. Frames are stored by header/opcode/length; values
are decoded on demand and writes are coalesced into complete template frames.

Top-level schema::

    aldes_cb:
      frames:
        - id: report21
          header: report
          opcode: 0x21
          length: 90
      write_frames:
        - id: setpoint
          opcode: 0x10
          length: 88
          checksum: sum8_zero
          delimiter: 0xFE
          bytes: [ ... ]
      values:
        k1_setpoint:
          read:  {frame: report21, offset: 13, format: u16le, size: 2, scale: 0.01, invalid: 0xFFFF}
          write: {frame: setpoint, offset: 13, format: u16le, scale: 0.01, min: 16, max: 30, step: 0.5}

Platform entities reference a value by key with ``aldes_value: k1_setpoint``.
"""

import esphome.codegen as cg
from esphome.components import button, datetime, number, select
from esphome.components import esp32
from esphome.components.esp32 import (
    VARIANT_ESP32S3,
    add_idf_component,
    add_idf_sdkconfig_option,
)
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_MAX_VALUE, CONF_MIN_VALUE, CONF_STEP
from esphome.core import CORE
from esphome.helpers import cpp_string_escape

CODEOWNERS = ["@ma-ku"]
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["sensor", "text_sensor", "select", "number", "button", "binary_sensor", "datetime"]

CONF_ALDES_CB_ID = "aldes_cb_id"
CONF_ALDES_VALUE = "aldes_value"
CONF_ALDES_ACTION = "aldes_action"
CONF_REPORT_WINDOW = "report_window"
CONF_STATUS_PERIOD = "status_period"
CONF_WRITE_DELAY = "write_delay"
CONF_AUTO_WRITE = "auto_write"
CONF_FRAMES = "frames"
CONF_WRITE_FRAMES = "write_frames"
CONF_VALUES = "values"
CONF_FRAME = "frame"
CONF_HEADER = "header"
CONF_OPCODE = "opcode"
CONF_LENGTH = "length"
CONF_BYTES = "bytes"
CONF_CHECKSUM = "checksum"
CONF_CHECKSUM_OFFSET = "checksum_offset"
CONF_DELIMITER = "delimiter"
CONF_READ = "read"
CONF_WRITE = "write"
CONF_OFFSET = "offset"
CONF_FORMAT = "format"
CONF_SIZE = "size"
CONF_BIT = "bit"
CONF_SCALE = "scale"
CONF_ADD = "add"
CONF_MIN = "min"
CONF_MAX = "max"
CONF_MASK = "mask"
CONF_INVALID = "invalid"
CONF_NAME = "name"
CONF_TEMPLATE = "template"
CONF_OPTIONS = "options"
CONF_RAW_VALUES = "raw_values"
CONF_TIME_PROGRAM = "time_program"
CONF_REQUEST_TEMPLATE = "request_template"
CONF_POLL_INTERVAL = "poll_interval"

aldes_cb_ns = cg.esphome_ns.namespace("aldes_cb")
AldesCB = aldes_cb_ns.class_("AldesCB", cg.Component)
TextSink = aldes_cb_ns.class_("TextSink")
ValueSink = aldes_cb_ns.class_("ValueSink")
ControlSelect = aldes_cb_ns.class_("ControlSelect", select.Select)
ControlNumber = aldes_cb_ns.class_("ControlNumber", number.Number)
ControlButton = aldes_cb_ns.class_("ControlButton", button.Button)
ControlDatetime = aldes_cb_ns.class_("ControlDatetime", datetime.DateTimeEntity)

HEADERS = {
    "report": "ALDES_HEADER_FAFD",
    "confirmation": "ALDES_HEADER_FFFD",
    "any": "ALDES_HEADER_ANY",
}
FORMATS = {
    "u8": "ALDES_FMT_U8",
    "s8": "ALDES_FMT_S8",
    "u16le": "ALDES_FMT_U16LE",
    "s16le": "ALDES_FMT_S16LE",
    "u16be": "ALDES_FMT_U16BE",
    "s16be": "ALDES_FMT_S16BE",
    "u32le": "ALDES_FMT_U32LE",
    "s32le": "ALDES_FMT_S32LE",
    "u32be": "ALDES_FMT_U32BE",
    "s32be": "ALDES_FMT_S32BE",
    "bit": "ALDES_FMT_BIT",
    "bcd": "ALDES_FMT_BCD",
    "fat_clock": "ALDES_FMT_FAT_CLOCK",
}
CHECKSUMS = {"none": "ALDES_CHECKSUM_NONE", "sum8_zero": "ALDES_CHECKSUM_SUM8_ZERO"}
FORMAT_WIDTH = {
    "u8": 1,
    "s8": 1,
    "bit": 1,
    "u16le": 2,
    "s16le": 2,
    "u16be": 2,
    "s16be": 2,
    "u32le": 4,
    "s32le": 4,
    "u32be": 4,
    "s32be": 4,
    "fat_clock": 4,
}

# 0x23 data starts at offset 5: four programs x seven days x four bytes.
ALDES_TIME_PROGRAM_MIN_LENGTH = 5 + 7 * 4 * 4


def _width(fmt, size):
    if fmt == "bcd":
        if not size:
            raise cv.Invalid("bcd requires size")
        return size
    return FORMAT_WIDTH[fmt]


FRAME_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_ID): cv.string,
        cv.Required(CONF_HEADER): cv.one_of(*HEADERS, lower=True),
        cv.Required(CONF_OPCODE): cv.hex_uint8_t,
        cv.Required(CONF_LENGTH): cv.uint16_t,
    }
)


def _validate_write_frame(config):
    data = config[CONF_BYTES]
    if len(data) != config[CONF_LENGTH]:
        raise cv.Invalid("write_frames bytes length must match length")
    if len(data) < 6:
        raise cv.Invalid("write_frames bytes must contain a complete frame")
    if data[2] != config[CONF_LENGTH]:
        raise cv.Invalid("write_frames bytes[2] must equal length")
    if data[3] != 0xFF:
        raise cv.Invalid("write_frames bytes[3] must be 0xFF")
    if data[4] != config[CONF_OPCODE]:
        raise cv.Invalid("write_frames bytes[4] must equal opcode")
    if config[CONF_CHECKSUM] == "sum8_zero" and config[CONF_DELIMITER] and data[-2] != config[CONF_DELIMITER]:
        raise cv.Invalid("write_frames bytes[-2] must equal delimiter")
    return config


WRITE_FRAME_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Required(CONF_ID): cv.string,
            cv.Required(CONF_OPCODE): cv.hex_uint8_t,
            cv.Required(CONF_LENGTH): cv.uint16_t,
            cv.Required(CONF_BYTES): cv.ensure_list(cv.hex_uint8_t),
            cv.Optional(CONF_CHECKSUM, default="sum8_zero"): cv.one_of(*CHECKSUMS, lower=True),
            cv.Optional(CONF_CHECKSUM_OFFSET, default=0): cv.uint16_t,
            cv.Optional(CONF_DELIMITER, default=0xFE): cv.hex_uint8_t,
        }
    ),
    _validate_write_frame,
)

TIME_PROGRAM_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_FRAME): cv.string,
        cv.Optional(CONF_REQUEST_TEMPLATE): cv.string,
        cv.Optional(CONF_POLL_INTERVAL, default="0s"): cv.positive_time_period_milliseconds,
    }
)

READ_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_FRAME): cv.string,
        cv.Required(CONF_OFFSET): cv.uint16_t,
        cv.Required(CONF_FORMAT): cv.one_of(*FORMATS, lower=True),
        cv.Optional(CONF_SIZE, default=0): cv.uint8_t,
        cv.Optional(CONF_BIT, default=0): cv.int_range(min=0, max=7),
        cv.Optional(CONF_SCALE, default=1.0): cv.float_,
        cv.Optional(CONF_ADD, default=0.0): cv.float_,
        cv.Optional(CONF_INVALID): cv.hex_uint32_t,
    }
)

WRITE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_FRAME): cv.string,
        cv.Required(CONF_OFFSET): cv.uint16_t,
        cv.Required(CONF_FORMAT): cv.one_of(*FORMATS, lower=True),
        cv.Optional(CONF_SIZE, default=0): cv.uint8_t,
        cv.Optional(CONF_BIT, default=0): cv.int_range(min=0, max=7),
        cv.Optional(CONF_SCALE, default=1.0): cv.float_,
        cv.Optional(CONF_ADD, default=0.0): cv.float_,
        cv.Optional(CONF_MIN): cv.float_,
        cv.Optional(CONF_MAX): cv.float_,
        cv.Optional(CONF_STEP): cv.float_,
        cv.Optional(CONF_MASK): cv.hex_uint32_t,
        cv.Optional(CONF_OPTIONS): cv.Schema({cv.uint32_t: cv.string}),
    }
)


def _validate_value(config):
    if CONF_READ not in config and CONF_WRITE not in config:
        raise cv.Invalid("values entry needs read and/or write")
    return config


VALUE_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.Optional(CONF_NAME): cv.string,
            cv.Optional(CONF_READ): READ_SCHEMA,
            cv.Optional(CONF_WRITE): WRITE_SCHEMA,
        }
    ),
    _validate_value,
)

def _validate_references(config):
    frames = {f[CONF_ID]: f for f in config[CONF_FRAMES]}
    if len(frames) != len(config[CONF_FRAMES]):
        raise cv.Invalid("frames ids must be unique")
    write_frames = {f[CONF_ID]: f for f in config[CONF_WRITE_FRAMES]}
    if len(write_frames) != len(config[CONF_WRITE_FRAMES]):
        raise cv.Invalid("write_frames ids must be unique")

    time_program = config.get(CONF_TIME_PROGRAM)
    if time_program is not None:
        frame = frames.get(time_program[CONF_FRAME])
        if frame is None:
            raise cv.Invalid(f"time_program.frame: unknown frame {time_program[CONF_FRAME]!r}")
        if frame[CONF_LENGTH] < ALDES_TIME_PROGRAM_MIN_LENGTH:
            raise cv.Invalid(
                f"time_program.frame must be at least {ALDES_TIME_PROGRAM_MIN_LENGTH} bytes long"
            )
        template = time_program.get(CONF_REQUEST_TEMPLATE)
        if template is not None and template not in write_frames:
            raise cv.Invalid(f"time_program.request_template: unknown write frame {template!r}")
        if time_program[CONF_POLL_INTERVAL].total_milliseconds > 0 and template is None:
            raise cv.Invalid("time_program.poll_interval requires request_template")

    for key, value in config[CONF_VALUES].items():
        if CONF_READ in value:
            read = value[CONF_READ]
            frame = frames.get(read[CONF_FRAME])
            if frame is None:
                raise cv.Invalid(f"values.{key}.read.frame: unknown frame {read[CONF_FRAME]!r}")
            width = _width(read[CONF_FORMAT], read[CONF_SIZE])
            if read[CONF_OFFSET] + width > frame[CONF_LENGTH]:
                raise cv.Invalid(f"values.{key}.read exceeds frame length")
        if CONF_WRITE in value:
            write = value[CONF_WRITE]
            frame = write_frames.get(write[CONF_FRAME])
            if frame is None:
                raise cv.Invalid(f"values.{key}.write.frame: unknown write frame {write[CONF_FRAME]!r}")
            if (CONF_MIN in write) != (CONF_MAX in write):
                raise cv.Invalid(f"values.{key}.write: min and max must be given together")
            width = _width(write[CONF_FORMAT], write[CONF_SIZE])
            if write[CONF_OFFSET] + width > frame[CONF_LENGTH]:
                raise cv.Invalid(f"values.{key}.write exceeds frame length")
            if CONF_OPTIONS in write:
                max_raw = (1 << (8 * width)) - 1
                for raw, label in write[CONF_OPTIONS].items():
                    if raw > max_raw:
                        raise cv.Invalid(f"values.{key}.write.options: {raw} does not fit {width} byte(s)")
                    if not label:
                        raise cv.Invalid(f"values.{key}.write.options: empty label for {raw}")
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(AldesCB),
            cv.Optional(CONF_REPORT_WINDOW, default="25s"): cv.positive_time_period_seconds,
            cv.Optional(CONF_STATUS_PERIOD, default="10s"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_WRITE_DELAY, default="2s"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_AUTO_WRITE, default=True): cv.boolean,
            cv.Optional(CONF_FRAMES, default=[]): cv.ensure_list(FRAME_SCHEMA),
            cv.Optional(CONF_WRITE_FRAMES, default=[]): cv.ensure_list(WRITE_FRAME_SCHEMA),
            cv.Optional(CONF_VALUES, default={}): cv.Schema({cv.string: VALUE_SCHEMA}),
            cv.Optional(CONF_TIME_PROGRAM): TIME_PROGRAM_SCHEMA,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _validate_references,
    esp32.only_on_variant(
        supported=[VARIANT_ESP32S3],
        msg_prefix="The AldesConnect Box clone",
    ),
)


def _require_esp_idf(config):
    if CORE.using_arduino:
        raise cv.Invalid("aldes_cb needs esp_tinyusb and therefore framework-type: esp-idf")
    return config


FINAL_VALIDATE_SCHEMA = _require_esp_idf


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_report_window_seconds(int(config[CONF_REPORT_WINDOW].total_seconds)))
    cg.add(var.set_status_period_ms(int(config[CONF_STATUS_PERIOD].total_milliseconds)))
    cg.add(var.set_write_delay_ms(int(config[CONF_WRITE_DELAY].total_milliseconds)))
    cg.add(var.set_auto_write(config[CONF_AUTO_WRITE]))

    add_idf_component(name="espressif/esp_tinyusb", ref="2.2.1")
    add_idf_sdkconfig_option("CONFIG_TINYUSB_CDC_ENABLED", False)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_CDC_COUNT", 0)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_MSC_ENABLED", False)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_HID_COUNT", 0)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_MIDI_COUNT", 0)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_VENDOR_COUNT", 0)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_DFU_MODE_NONE", True)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_NET_MODE_NONE", True)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_SUSPEND_CALLBACK", False)
    add_idf_sdkconfig_option("CONFIG_TINYUSB_RESUME_CALLBACK", False)

    write_frames = config[CONF_WRITE_FRAMES]
    frame_index = {frame[CONF_ID]: i for i, frame in enumerate(write_frames)}
    for i, frame in enumerate(write_frames):
        byte_list = ", ".join(f"0x{b:02X}" for b in frame[CONF_BYTES])
        cg.add(cg.RawStatement(f"static const uint8_t aldes_wf_{i}[] = {{{byte_list}}};"))
        cg.add(
            cg.RawStatement(
                f"static const aldes_write_template_t aldes_wt_{i} = "
                f"{{{cpp_string_escape(frame[CONF_ID])}, {frame[CONF_OPCODE]}, {frame[CONF_LENGTH]}, "
                f"aldes_wf_{i}, {CHECKSUMS[frame[CONF_CHECKSUM]]}, {frame[CONF_CHECKSUM_OFFSET]}, "
                f"{frame[CONF_DELIMITER]}}};"
            )
        )
        cg.add(var.register_write_template(cg.RawExpression(f"aldes_wt_{i}")))

    frames = {frame[CONF_ID]: frame for frame in config[CONF_FRAMES]}

    if CONF_TIME_PROGRAM in config:
        time_program = config[CONF_TIME_PROGRAM]
        frame = frames[time_program[CONF_FRAME]]
        cg.add(
            var.set_time_program_frame(
                cg.RawExpression(HEADERS[frame[CONF_HEADER]]),
                frame[CONF_OPCODE],
                frame[CONF_LENGTH],
            )
        )
        if CONF_REQUEST_TEMPLATE in time_program:
            cg.add(
                var.set_time_program_request_template(
                    time_program[CONF_REQUEST_TEMPLATE]
                )
            )
        cg.add(
            var.set_time_program_poll_interval(
                int(time_program[CONF_POLL_INTERVAL].total_milliseconds)
            )
        )

    for key, value in config[CONF_VALUES].items():
        has_read = CONF_READ in value
        if has_read:
            read = value[CONF_READ]
            frame = frames[read[CONF_FRAME]]
            read_expr = cg.StructInitializer(
                "aldes_read_desc_t",
                ("header", cg.RawExpression(HEADERS[frame[CONF_HEADER]])),
                ("opcode", frame[CONF_OPCODE]),
                ("length", frame[CONF_LENGTH]),
                ("offset", read[CONF_OFFSET]),
                ("size", read[CONF_SIZE]),
                ("bit", read[CONF_BIT]),
                ("format", cg.RawExpression(FORMATS[read[CONF_FORMAT]])),
                ("scale", float(read[CONF_SCALE])),
                ("add", float(read[CONF_ADD])),
                ("has_invalid", CONF_INVALID in read),
                ("invalid_raw", int(read.get(CONF_INVALID, 0))),
            )
        else:
            read_expr = cg.RawExpression("aldes_read_desc_t{}")

        has_write = CONF_WRITE in value
        if has_write:
            write = value[CONF_WRITE]
            write_expr = cg.StructInitializer(
                "aldes_write_desc_t",
                ("template_index", frame_index[write[CONF_FRAME]]),
                ("offset", write[CONF_OFFSET]),
                ("size", write[CONF_SIZE]),
                ("bit", write[CONF_BIT]),
                ("format", cg.RawExpression(FORMATS[write[CONF_FORMAT]])),
                ("scale", float(write[CONF_SCALE])),
                ("add", float(write[CONF_ADD])),
                ("min_value", float(write.get(CONF_MIN, 0.0))),
                ("max_value", float(write.get(CONF_MAX, 0.0))),
                ("step", float(write.get(CONF_STEP, 0.0))),
                ("mask", int(write.get(CONF_MASK, 0))),
                ("has_range", CONF_MIN in write and CONF_MAX in write),
                ("has_step", CONF_STEP in write),
                ("has_mask", CONF_MASK in write),
            )
        else:
            write_expr = cg.RawExpression("aldes_write_desc_t{}")

        desc = cg.StructInitializer(
            "aldes_value_desc_t",
            ("name", cg.RawExpression(cpp_string_escape(key))),
            ("has_read", has_read),
            ("read", read_expr),
            ("has_write", has_write),
            ("write", write_expr),
        )
        cg.add(var.register_value(desc))


# Platform entities reference the component instead of nesting inside it.
PLATFORM_SCHEMA_BASE = cv.Schema(
    {cv.Required(CONF_ALDES_CB_ID): cv.use_id(AldesCB)}
)

CONF_SINK_ID = "sink_id"


async def new_sink(cls, parent, config):
    return cg.new_Pvariable(config[CONF_SINK_ID], parent)


def sink_schema(cls):
    return {cv.GenerateID(CONF_SINK_ID): cv.declare_id(cls)}


def get_value_config(name):
    """Return the ``values.<name>`` config for platform defaults."""
    cfg = CORE.config.get("aldes_cb", {}) if isinstance(CORE.config, dict) else {}
    return cfg.get(CONF_VALUES, {}).get(name, {})


def get_time_program_config():
    """Return the ``aldes_cb.time_program`` config for platform validation."""
    cfg = CORE.config.get("aldes_cb", {}) if isinstance(CORE.config, dict) else {}
    return cfg.get(CONF_TIME_PROGRAM, {})
