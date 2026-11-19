"""Action button for ``aldes_cb``.

``aldes_action`` selects the action: ``arm``, ``stop``, ``usb_on``, ``flush``,
``vacation_clear``, ``vacation_freeze``, ``request_time_program`` or
``template``. ``template`` requires ``template: <name>``.
"""

import esphome.codegen as cg
from esphome.components import button
import esphome.config_validation as cv
from esphome.helpers import cpp_string_escape

from . import (
    CONF_ALDES_ACTION,
    CONF_ALDES_CB_ID,
    CONF_TEMPLATE,
    PLATFORM_SCHEMA_BASE,
    ControlButton,
)

DEPENDENCIES = ["aldes_cb"]

ACTIONS = [
    "arm",
    "stop",
    "usb_on",
    "flush",
    "vacation_clear",
    "vacation_freeze",
    "request_time_program",
    "template",
]


def _validate_button(config):
    if config[CONF_ALDES_ACTION] == "template" and CONF_TEMPLATE not in config:
        raise cv.Invalid("aldes_action: template requires template")
    return config


CONFIG_SCHEMA = cv.All(
    button.button_schema(ControlButton)
    .extend(PLATFORM_SCHEMA_BASE)
    .extend(
        {
            cv.Required(CONF_ALDES_ACTION): cv.one_of(*ACTIONS, lower=True),
            cv.Optional(CONF_TEMPLATE): cv.string,
        }
    ),
    _validate_button,
)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_ALDES_CB_ID])
    var = await button.new_button(config)
    action = config[CONF_ALDES_ACTION]
    if action == "arm":
        body = f"{parent}->arm_from_ui();"
    elif action == "stop":
        body = f"{parent}->stop_from_ui();"
    elif action == "usb_on":
        body = f"{parent}->usb_on_from_ui();"
    elif action == "flush":
        body = f"{parent}->flush_writes();"
    elif action == "vacation_clear":
        body = f"{parent}->vacation_clear();"
    elif action == "vacation_freeze":
        body = f"{parent}->vacation_freeze();"
    elif action == "request_time_program":
        body = f"{parent}->request_time_program();"
    else:
        body = f"{parent}->submit_template({cpp_string_escape(config[CONF_TEMPLATE])});"
    cg.add(var.set_press_callback(cg.RawExpression(f"[]() {{ {body} }}")))
