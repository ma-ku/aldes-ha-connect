# Aldes HA.Connect Components

## Overview

`aldes_cb` is an ESPHome external component for an ESP32-S3 that presents a
byte-exact Aldes ConnectBox USB CDC device to the heat pump. `aldes_cb_services`
registers the matching ESPHome API actions.

The USB descriptors, frame reassembly, checksums, and the ARM/cooldown gate live
in C++. The protocol mapping is YAML-driven: `frames` describe received frames,
`write_frames` describe complete outgoing templates, and `values` describe how
fields are read from and written into those frames.

See [`../architecture.md`](../architecture.md) for the internal design and
[`../configuration.md`](../configuration.md) for the complete YAML reference.

## Component aldes_cb

Main files:

- `aldes_cb.h` / `aldes_cb.cpp` — TinyUSB class driver, frame parser, value
  registry, write queue, entity sinks, diagnostics, and services.
- `aldes_frame.h` / `aldes_frame.c` — header-aware latest-frame store.
- `aldes_value.h` / `aldes_value.c` — value formats, descriptors, decode/encode,
  checksum and template registry.
- `aldes_gate.h` / `aldes_gate.c` — ARM window, one attempt per arm, cooldown,
  TX timeout, and `SEND` parser.
- `aldes_desc.h` / `aldes_desc.c` — USB descriptors.
- `__init__.py` — central schema, validation, and code generation.
- `sensor.py`, `binary_sensor.py`, `number.py`, `select.py`, `datetime.py`,
  `button.py`, `text_sensor.py` — generic entity platforms.
- `presets/aldes_t_one_0x21.yaml` — T.ONE/AquaAir value and template preset.

### YAML model

```yaml
aldes_cb:
  id: cb
  write_delay: 2s
  auto_write: true
  frames:
    - {id: report21, header: any, opcode: 0x21, length: 90}
  write_frames:
    - id: setpoint
      opcode: 0x10
      length: 88
      checksum: sum8_zero
      delimiter: 0xFE
      bytes: [0xFD, 0xFA, 0x58, 0xFF, 0x10, ...]
  values:
    k1_setpoint:
      read:  {frame: report21, offset: 13, format: u16le, size: 2, scale: 0.01, invalid: 0xFFFF}
      write: {frame: setpoint, offset: 13, format: u16le, size: 2, scale: 0.01, min: 16, max: 30, step: 0.5}
```

Supported formats: `u8`, `s8`, `u16le`, `s16le`, `u16be`, `s16be`, `u32le`,
`s32le`, `u32be`, `s32be`, `bit`, `bcd`, `fat_clock`. `fat_clock` supports both
read and write; raw `0` is the null value for vacation fields.

Entities reference a value by name:

```yaml
sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_temperature
    name: "K1 temperature"

number:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_setpoint
    name: "K1 setpoint"

select:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode"
    options: ["Off", "Comfort", "Eco"]
    raw_values: [0, 1, 2]

datetime:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: clock
    name: "PAC clock"
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: vacation_departure
    name: "Vacation start"
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: vacation_return
    name: "Vacation end"

button:
  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Send pending values"
    aldes_action: flush
  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Frost protection"
    aldes_action: vacation_freeze

text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode"
    format: label          # label | raw | hex | datetime
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: vacation_state
    name: "Vacation state"

binary_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: vacation_active
    name: "Vacation active"
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: freeze_protection
    name: "Frost protection active"
```

`format: label` uses `values.<key>.write.options`; `datetime` formats a
FAT-clock epoch as ISO-8601 UTC.

### Time programming

The preset defines the 0x23 scheduling report and the request frame. The
component exposes the weekly programs as four computed text sensors:

```yaml
text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: time_program
    program: A
    name: "Time program A"
```

`program` is `A`..`D`. Each state contains seven day groups, Monday first.
Every group is a 24-character bitmap for hours 0..23 (`1` = Comfort,
`0` = Eco):

```text
Mo 000000011000000001111110; Tu ...; Su ...
```

Request the report manually:

```yaml
button:
  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Request time program"
    aldes_action: request_time_program
```

`aldes_cb.time_program.request_template` names the frame to send. Optional
automatic polling is configured with `poll_interval` (default `0s`, disabled):

```yaml
aldes_cb:
  time_program:
    frame: schedule23
    request_template: time_program_request
    poll_interval: 15min
```

Polling is subject to the normal 45 s cooldown.

The vacation fields follow the protocol meaning: both null is `none`, a start
and later end is `vacation` (active while the PAC clock is inside the period),
and a start with null end is `hors_gel` (active once the PAC clock reaches the
start). A null start with a non-null end, or an end not later than the start,
is reported as `invalid`.

Writes are coalesced per template. The component waits `write_delay` after the
last change, arms the gate, and sends one frame containing all pending fields of
that template. `flush` sends immediately; `arm` arms and flushes. The existing
30 s ARM window, one attempt per arm, 45 s cooldown, and 90 s TX timeout remain
unchanged.

### Preset

```yaml
packages:
  aldes_t_one_0x21: !include components/aldes_cb/presets/aldes_t_one_0x21.yaml
```

The preset defines `k1..k9_setpoint`, `k1..k9_temperature`, `air_mode`,
`ecs_mode`, `clock`, `vacation_departure`, and `vacation_return`. `clock` and
the vacation fields have write descriptors and use separate `clock` and
`vacation` templates. The preset also defines `schedule23`,
`time_program_request`, and the `time_program` block.

## Component aldes_cb_services

Registers the API actions for an `aldes_cb` instance:

- `write` — `{name, value}` for a scaled value.
- `write_raw` — `{name, value}` for a raw field value.
- `flush` — send pending writes.
- `arm` — arm the gate and flush.
- `stop` — abort and detach USB.
- `usb_on` — re-attach USB without replay.

The action names are prefixed with the ESPHome device name, for example
`esphome.aldes_ha_connect_travel_flush`.

## Validation

```sh
python3 -m compileall components
esphome config aldes-ha-connect.yaml
esphome compile aldes-ha-connect.yaml
sh tests/run_esphome.sh
```

The host test compiles the pure C layers and checks descriptors, 0x21 field
decoding through the generic descriptors, the gate, the frame store, value
codecs, and template encoding/sealing.
