# Configuration

This is the YAML reference for the `aldes_cb` ESPHome component. The component
is intended for an ESP32-S3 with the ESP-IDF framework. It installs TinyUSB
itself; do not add a `uart:` or `usb_cdc_acm:` block for the PAC connection.

The configuration has four layers:

1. `aldes_cb.frames` — received frame keys.
2. `aldes_cb.write_frames` — complete outgoing frame templates.
3. `aldes_cb.values` — read/write descriptors for individual fields.
4. Platform entities (`sensor`, `number`, …) — bind an entity to a value key.

## 1. Minimal example

```yaml
esphome:
  name: aldes-demo

esp32:
  board: esp32-s3-devkitc1-n16r8
  framework:
    type: esp-idf

external_components:
  - source: components
    components:
      - aldes_cb
      - aldes_cb_services

aldes_cb:
  id: cb
  frames:
    - id: report21
      header: any
      opcode: 0x21
      length: 90
  values:
    k1_temperature:
      read:
        frame: report21
        offset: 53
        format: u16le
        size: 2
        scale: 0.01
        invalid: 0xFFFF

sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_temperature
    name: "K1 temperature"
    unit_of_measurement: "°C"
    device_class: temperature
    state_class: measurement
    accuracy_decimals: 2
```

This example only reads a value. A writable value needs a `write_frames`
template and a `write` descriptor; see section 5.

## 2. Top-level options

```yaml
aldes_cb:
  id: cb
  report_window: 25s
  status_period: 10s
  write_delay: 2s
  auto_write: true
  frames: []
  write_frames: []
  values: {}
```

| Option | Type | Default | Meaning |
| --- | --- | --- | --- |
| `id` | ID | generated | Component ID used by entities and services. Set `id: cb` for the examples. |
| `report_window` | time period | `25s` | A stored frame is fresh for this long. Older frames publish invalid values. |
| `status_period` | time period | `10s` | Interval for the `status` text sensor. |
| `write_delay` | time period | `2s` | Coalescing delay after the last value change. |
| `auto_write` | bool | `true` | If true, send queued writes after `write_delay`. If false, wait for `flush` or `arm`. |
| `frames` | list | `[]` | Received frame keys. |
| `write_frames` | list | `[]` | Complete outgoing frame templates. |
| `values` | mapping | `{}` | Named read/write descriptors. |
| `time_program` | mapping | absent | Optional 0x23 schedule readout; see section 6.9. |

The component only supports ESP32-S3 and `framework: type: esp-idf`.

## 3. Received frames

A received frame is identified by three properties:

```yaml
frames:
  - id: report21
    header: any
    opcode: 0x21
    length: 90
```

| Field | Type | Meaning |
| --- | --- | --- |
| `id` | string | Name used by `values.<key>.read.frame`. Must be unique. |
| `header` | `report`, `confirmation`, or `any` | `report` = `FA FD`; `confirmation` = `FF FD`; `any` accepts both and uses the newest frame. |
| `opcode` | byte | Byte 4 of the frame, for example `0x21` or `0x24`. |
| `length` | integer | Total frame length including header, delimiter, and checksum. |

The parser accepts both `FA FD` and `FF FD`. The frame store keeps the latest
frame for each `(header, opcode, length)` key. Use `header: any` when the same
logical frame may arrive under either header; it registers both keys and
`aldes_frame_store_find()` returns the newest valid frame. Use explicit headers
only when both variants must be distinguished.

The T.ONE preset uses `header: any` for its `report21` frame because the 0x21
response has been observed under both headers. This keeps temperatures, the
heat-pump clock, and the number/select states available regardless of which
header the PAC uses.

### Adding a new report frame

For example, a synthetic 0x24 outdoor-temperature report:

```yaml
aldes_cb:
  frames:
    - id: report24
      header: report
      opcode: 0x24
      length: 64
  values:
    outdoor_temperature:
      read:
        frame: report24
        offset: 45
        format: s16le
        size: 2
        scale: 0.01
```

The offset `45` is an example; verify it against a capture before relying on
it. No C++ change is needed.

## 4. Write frames

A write frame is a complete frame template, not a partial patch. The component
copies the template, applies the pending field values, recomputes the checksum,
and sends the whole frame.

```yaml
write_frames:
  - id: demo
    opcode: 0x10
    length: 8
    checksum: sum8_zero
    delimiter: 0xFE
    bytes: [0xFD, 0xFA, 0x08, 0xFF, 0x10, 0x00, 0xFE, 0x00]
```

This is a synthetic 8-byte example for illustration. Real Aldes templates are
usually 88 bytes; use the T.ONE preset for the real 0x58-length frame.

| Field | Type | Default | Meaning |
| --- | --- | --- | --- |
| `id` | string | required | Name used by `values.<key>.write.frame` and `button.template`. Must be unique. |
| `opcode` | byte | required | Byte 4 of the frame. For the 88-byte `0x58` frames this is `0x10`. |
| `length` | integer | required | Total frame length. Must equal `len(bytes)`. |
| `bytes` | list of bytes | required | Complete frame, including header, delimiter, and checksum placeholder. |
| `checksum` | `sum8_zero` or `none` | `sum8_zero` | Checksum algorithm. |
| `checksum_offset` | integer | `0` | Checksum byte offset. `0` means the last byte. |
| `delimiter` | byte | `0xFE` | Expected byte at `length - 2`. Set to `0` to disable the check. |

### Frame layout

For an Aldes frame:

```text
byte 0      byte 1      byte 2      byte 3      byte 4      ...   byte len-2   byte len-1
FD          FA          length      FF          opcode      ...   FE           checksum
```

The Python schema validates:

- `len(bytes) == length`
- `bytes[2] == length`
- `bytes[3] == 0xFF`
- `bytes[4] == opcode`
- `bytes[-2] == delimiter` when `checksum: sum8_zero`

The checksum byte in `bytes` is a placeholder. `aldes_template_seal()` replaces
it before transmission.

> **Naming note:** the protocol documentation often calls these “0x58 frames”
> because byte 2 (the length) is `0x58`. The actual opcode in byte 4 is `0x10`.
> Use `opcode: 0x10` in `write_frames`.

### Using the T.ONE templates

The preset already defines `setpoint`, `air`, `ecs`, `vacation`, and `clock`
templates. Include it instead of copying the 88-byte arrays:

```yaml
packages:
  aldes_t_one_0x21: !include components/aldes_cb/presets/aldes_t_one_0x21.yaml
```

## 5. Values

A value can have a read descriptor, a write descriptor, or both.

```yaml
values:
  k1_setpoint:
    read:
      frame: report21
      offset: 13
      format: u16le
      size: 2
      scale: 0.01
      invalid: 0xFFFF
    write:
      frame: setpoint
      offset: 13
      format: u16le
      size: 2
      scale: 0.01
      min: 16
      max: 30
      step: 0.5
```

### 5.1 Read descriptor

| Field | Type | Default | Meaning |
| --- | --- | --- | --- |
| `frame` | string | required | ID from `frames`. |
| `offset` | integer | required | Byte offset in the frame. |
| `format` | string | required | See the format table. |
| `size` | integer | `0` | `0` derives the width from `format`; required for `bcd`. |
| `bit` | integer | `0` | Bit index `0..7` for `format: bit`. |
| `scale` | float | `1.0` | `value = raw * scale + add`. |
| `add` | float | `0.0` | Offset added after scaling. |
| `invalid` | integer | absent | Raw value that means “unavailable”. Compared before signed conversion. |

The read offset plus the format width must not exceed the frame length.

### 5.2 Write descriptor

| Field | Type | Default | Meaning |
| --- | --- | --- | --- |
| `frame` | string | required | ID from `write_frames`. |
| `offset` | integer | required | Byte offset in the template. |
| `format` | string | required | See the format table. |
| `size` | integer | `0` | `0` derives the width; required for `bcd`. |
| `bit` | integer | `0` | Bit index `0..7` for `format: bit`. |
| `scale` | float | `1.0` | `raw = round((value - add) / scale)`. |
| `add` | float | `0.0` | Offset subtracted before scaling. |
| `min` | float | absent | Minimum value. Must be given with `max`. |
| `max` | float | absent | Maximum value. Must be given with `min`. |
| `step` | float | absent | Allowed value step. Must be greater than zero. |
| `mask` | integer | absent | Bit/partial-write mask for `format: bit`. |
| `options` | mapping | absent | Raw value to label mapping, used by `text_sensor format: label`. |

`fat_clock` supports both read and write. A write descriptor converts a Unix
epoch to the PAC's DOS/FAT clock representation; `request_write_raw()` can
write a pre-encoded FAT value directly. A raw value of `0` is the null value
used by the vacation fields.

`request_write_raw()` bypasses `min`/`max`/`step` validation. Use it only for
fields whose raw values are already known.

### 5.3 Formats

| Format | Width | Meaning |
| --- | --- | --- |
| `u8` | 1 | unsigned 8-bit |
| `s8` | 1 | signed 8-bit |
| `u16le` | 2 | unsigned 16-bit little-endian |
| `s16le` | 2 | signed 16-bit little-endian |
| `u16be` | 2 | unsigned 16-bit big-endian |
| `s16be` | 2 | signed 16-bit big-endian |
| `u32le` | 4 | unsigned 32-bit little-endian |
| `s32le` | 4 | signed 32-bit little-endian |
| `u32be` | 4 | unsigned 32-bit big-endian |
| `s32be` | 4 | signed 32-bit big-endian |
| `bit` | 1 | one bit at `bit` |
| `bcd` | `size` (default 2) | packed binary-coded decimal |
| `fat_clock` | 4 | DOS/FAT date-time; decoded to a Unix epoch, encoded from an epoch or raw value |

Examples:

```yaml
# 20.00 °C stored as 2000 (0x07D0) little-endian.
k1_temperature:
  read: {frame: report21, offset: 53, format: u16le, size: 2, scale: 0.01, invalid: 0xFFFF}

# A signed value with an offset: value = raw * 0.1 - 40.
outdoor_temperature:
  read: {frame: report24, offset: 45, format: s16le, size: 2, scale: 0.1, add: -40}

# One bit, for example a fault flag.
pump_fault:
  read: {frame: report21, offset: 70, format: bit, bit: 2}

# A packed decimal field with an explicit width.
serial_number:
  read: {frame: report24, offset: 20, format: bcd, size: 4}

# A FAT clock field, published as a Unix epoch and writable through
# a matching write template.
clock:
  read: {frame: report21, offset: 77, format: fat_clock}
  write: {frame: clock, offset: 77, format: fat_clock}

# Vacation fields use the same format. A zero raw value means null.
vacation_departure:
  read: {frame: report21, offset: 5, format: fat_clock}
  write: {frame: vacation, offset: 5, format: fat_clock}
vacation_return:
  read: {frame: report21, offset: 9, format: fat_clock}
  write: {frame: vacation, offset: 9, format: fat_clock}
```

### 5.4 Invalid markers

```yaml
k1_temperature:
  read:
    frame: report21
    offset: 53
    format: u16le
    size: 2
    scale: 0.01
    invalid: 0xFFFF
```

When the raw field is `0xFFFF`, the value becomes `NAN` and `valid` is false.
The marker is compared against the unsigned raw bits, so it works for signed
formats too.

## 6. Entities

All entity platforms accept the standard ESPHome entity fields (`name`, `id`,
`internal`, `entity_category`, `icon`, …) in addition to the fields below.

### 6.1 `sensor`

Read-only numeric value.

```yaml
sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_temperature
    name: "K1 temperature"
    unit_of_measurement: "°C"
    device_class: temperature
    state_class: measurement
    accuracy_decimals: 2
```

The sensor publishes `NAN` when the frame is missing, stale, or invalid.

### 6.2 `binary_sensor`

Read-only boolean value. The value is true when it is valid and `>= 0.5`.

```yaml
binary_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: pump_fault
    name: "Pump fault"
    device_class: problem
```

For a bit field, combine `format: bit` with `binary_sensor`:

```yaml
values:
  pump_fault:
    read: {frame: report21, offset: 70, format: bit, bit: 2}
```

The platform also exposes computed vacation states:

```yaml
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

`computed` and `aldes_value` are mutually exclusive.

### 6.3 `number`

Read/write numeric value. The entity requires the value to have a write
descriptor for control to work.

```yaml
number:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_setpoint
    name: "K1 setpoint"
    unit_of_measurement: "°C"
    device_class: temperature
    min_value: 16
    max_value: 30
    step: 0.5
```

`min_value`, `max_value`, and `step` are optional. If omitted, they come from
`values.<key>.write.min/max/step`. If those are absent too, the defaults are
`0`, `100`, and `1`.

A number change queues a write. It is sent after `write_delay` when
`auto_write: true`, or on `flush`/`arm` when `auto_write: false`.

### 6.4 `select`

Enumerated value. The entity maps an option index to a protocol raw value.

```yaml
select:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode"
    options:
      - "Off"
      - "Heating comfort"
      - "Heating eco"
      - "Heating program A"
      - "Heating program B"
      - "Cooling comfort"
      - "Cooling boost"
      - "Cooling program C"
      - "Cooling program D"
    raw_values: [0, 1, 2, 3, 4, 5, 6, 7, 8]
```

`raw_values` is optional; without it, the raw values are `0, 1, 2, …`.
`len(raw_values)` must equal `len(options)`.

The value must have a write descriptor for control to work. `select` uses
`request_write_raw`, so it sends the raw value directly.

### 6.5 `text_sensor`

There are two forms: diagnostic text sensors and value-backed text sensors.

#### Diagnostic text sensors

```yaml
text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    log:
      name: "Log"
      entity_category: diagnostic
    status:
      name: "Status"
      entity_category: diagnostic
    frame:
      name: "Last frame"
      entity_category: diagnostic
    frame_event:
      name: "Frame event"
      on_value:
        - homeassistant.event:
            event: esphome.aldes_frame
            data:
              value: !lambda "return x;"
```

`frame_event` publishes a JSON object with `line`, `opcode`, and `hex`. The
`homeassistant.event` action requires the API and is commonly enabled with:

```yaml
api:
  homeassistant_services: true
```

#### Value-backed text sensors

```yaml
text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode text"
    format: label
```

| `format` | Output |
| --- | --- |
| `label` | Label from `values.<key>.write.options`; falls back to the raw number. |
| `raw` | Decimal raw value. |
| `hex` | `0x`-prefixed hexadecimal raw value. |
| `datetime` | ISO-8601 UTC string for a `fat_clock` value. |

For `label`, define the mapping under the value’s write descriptor:

```yaml
values:
  air_mode:
    read:
      frame: report21
      offset: 81
      format: u8
      invalid: 0xFF
    write:
      frame: air
      offset: 81
      format: u8
      min: 0
      max: 2
      step: 1
      options:
        0: "Off"
        1: "Heating"
        2: "Cooling"
```

`select` still uses its entity-level `options` and `raw_values`; the
`values.<key>.write.options` mapping is used by `text_sensor format: label`.

The component also provides computed text sensors:

```yaml
text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: vacation_state
    name: "Vacation state"
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: time_program
    program: A
    name: "Time program A"
```

`vacation_state` publishes `none`, `vacation`, `hors_gel`, or `invalid`.
`time_program` publishes the weekly bitmap described in section 6.9.

### 6.6 `button`

```yaml
button:
  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Send pending values"
    aldes_action: flush

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Arm"
    aldes_action: arm

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Stop"
    aldes_action: stop

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "USB on"
    aldes_action: usb_on

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Clear vacation"
    aldes_action: vacation_clear

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Frost protection"
    aldes_action: vacation_freeze

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Send setpoint template"
    aldes_action: template
    template: setpoint
```

| Action | Behavior |
| --- | --- |
| `flush` | Send pending writes immediately, subject to USB/cooldown checks. |
| `arm` | Arm the gate and flush pending writes. |
| `stop` | Disarm the gate and cancel a busy transfer. |
| `usb_on` | Reattach USB without replaying a frame. |
| `vacation_clear` | Queue both vacation fields as null and flush. |
| `vacation_freeze` | Queue the current departure plus a null return date, then flush. Requires a stored or pending departure. |
| `request_time_program` | Submit the configured `time_program.request_template`. |
| `template` | Submit the named template. Requires `template: <name>`. |

### 6.7 `datetime`

Writable FAT-clock value. The entity requires a value with
`read.format: fat_clock` and a `write` descriptor.

```yaml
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
```

The entity publishes the exact FAT value without a float-epoch round trip. A
null field (`0`) is shown as unavailable. Setting a departure date without a
return date enables frost protection mode; set both dates for a vacation period.

### 6.8 Vacation semantics

The component interprets the two vacation fields as follows:

| Departure | Return | State | Active when |
| --- | --- | --- | --- |
| null | null | `none` | never |
| set | set, later than departure | `vacation` | PAC clock is between departure and return, inclusive |
| set | null | `hors_gel` | PAC clock is at or after departure |
| null | set | `invalid` | never |
| set | set, not later than departure | `invalid` | never |

The derived text sensor publishes `none`, `vacation`, `hors_gel`, or `invalid`.
The two binary sensors publish the active flags. If the PAC clock is missing or
stale, the mode is still reported but the active flags remain false.

### 6.9 Time programming

The 0x23 report carries four weekly programs: A/B for heating, C/D for cooling.
Each program has seven days from Monday, four little-endian bytes per day,
starting at offset 5. Bit 0 is 0 h, one bit per hour, `1` = Comfort,
`0` = Eco. The upper eight bits of each day word are ignored.

Expose the programs as four computed text sensors:

```yaml
text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    computed: time_program
    program: A
    name: "Time program A"
  # ... B, C, D
```

Each state contains seven day groups, Monday first. Every group is a
24-character bitmap for hours 0..23:

```text
Mo 000000011000000001111110; Tu ...; Su ...
```

Configure the report frame and request template in the component:

```yaml
aldes_cb:
  time_program:
    frame: schedule23
    request_template: time_program_request
    poll_interval: 0s
```

`frame` must reference a `frames` entry of at least 117 bytes. The preset
provides `schedule23` (opcode `0x23`, length `119`) and
`time_program_request` (`FD FA 08 FF 42 22 FE A0`). Request the report with a
button:

```yaml
button:
  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Request time program"
    aldes_action: request_time_program
```

`poll_interval` is disabled by default (`0s`). When set, the component sends
the request at that interval; the normal 45 s cooldown still applies. The
latest received schedule stays visible until a new 0x23 frame arrives.

## 7. Preset package

The T.ONE/AquaAir preset is a YAML package:

```yaml
packages:
  aldes_t_one_0x21: !include components/aldes_cb/presets/aldes_t_one_0x21.yaml
```

It defines:

- `report21` (`any`, opcode `0x21`, length `90`)
- `schedule23` (`any`, opcode `0x23`, length `119`)
- `setpoint`, `air`, `ecs`, `vacation`, `clock` write templates (`0x58` length, opcode `0x10`)
- `time_program_request` write template (opcode `0x42`, length `8`)
- `k1..k9_setpoint`
- `k1..k9_temperature`
- `air_mode`, `ecs_mode`
- `clock`
- `vacation_departure`, `vacation_return`
- `time_program` block (`frame`, `request_template`, `poll_interval`)

`clock`, `vacation_departure`, and `vacation_return` have both read and write
descriptors. The `clock` template leaves vacation, setpoint, air, and ECS fields
at `0xFF`; the `vacation` template leaves the clock and the other fields at
`0xFF`.

The package is merged with the device’s own `aldes_cb` block. The preset owns
the lists (`frames`, `write_frames`, `values`); the device block usually owns
`id` and timing:

```yaml
packages:
  aldes_t_one_0x21: !include components/aldes_cb/presets/aldes_t_one_0x21.yaml

aldes_cb:
  id: cb
  report_window: 25s
  status_period: 10s
  write_delay: 2s
  auto_write: true
```

To override one preset value, define it again in the device’s `values:`
mapping with the same key. To add a value, add a new key.

## 8. Services

Enable the native API services:

```yaml
api:
  custom_services: true

aldes_cb_services:
  aldes_cb_id: cb
```

The services are registered with the device name as prefix. For a device named
`aldes-ha-connect-travel`, the actions are:

```yaml
# Scaled write; min/max/step are validated.
- action: esphome.aldes_ha_connect_travel_write
  data:
    name: k1_setpoint
    value: 21.5

# Raw write; no min/max/step validation.
- action: esphome.aldes_ha_connect_travel_write_raw
  data:
    name: air_mode
    value: 3

# Send pending writes now.
- action: esphome.aldes_ha_connect_travel_flush

# Arm the gate and flush pending writes.
- action: esphome.aldes_ha_connect_travel_arm

# Disarm and cancel.
- action: esphome.aldes_ha_connect_travel_stop

# Reattach USB without replay.
- action: esphome.aldes_ha_connect_travel_usb_on
```

`write` queues a value and then follows the normal `write_delay`/`auto_write`
path. Call `flush` if you need an immediate transmission. `write_raw` is useful
for enumerations and fields whose raw value is already known.

## 9. Complete example

This example uses the preset for the protocol map and only defines entities and
timing in the device config.

```yaml
esphome:
  name: aldes-demo
  friendly_name: "Aldes demo"

esp32:
  board: esp32-s3-devkitc1-n16r8
  framework:
    type: esp-idf

external_components:
  - source: components
    components:
      - aldes_cb
      - aldes_cb_services

packages:
  aldes_t_one_0x21: !include components/aldes_cb/presets/aldes_t_one_0x21.yaml

api:
  custom_services: true
  homeassistant_services: true

aldes_cb:
  id: cb
  report_window: 25s
  status_period: 10s
  write_delay: 2s
  auto_write: true

aldes_cb_services:
  aldes_cb_id: cb

sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_temperature
    name: "K1 temperature"
    unit_of_measurement: "°C"
    device_class: temperature
    state_class: measurement
    accuracy_decimals: 2

  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: clock
    name: "PAC clock"
    device_class: timestamp
    entity_category: diagnostic

number:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: k1_setpoint
    name: "K1 setpoint"
    unit_of_measurement: "°C"
    device_class: temperature
    min_value: 16
    max_value: 30
    step: 0.5

select:
  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode"
    options:
      - "Off"
      - "Heating comfort"
      - "Heating eco"
      - "Heating program A"
      - "Heating program B"
      - "Cooling comfort"
      - "Cooling boost"
      - "Cooling program C"
      - "Cooling program D"
    raw_values: [0, 1, 2, 3, 4, 5, 6, 7, 8]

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
    name: "Arm"
    aldes_action: arm

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Clear vacation"
    aldes_action: vacation_clear

  - platform: aldes_cb
    aldes_cb_id: cb
    name: "Frost protection"
    aldes_action: vacation_freeze

text_sensor:
  - platform: aldes_cb
    aldes_cb_id: cb
    log:
      name: "Log"
      entity_category: diagnostic
    status:
      name: "Status"
      entity_category: diagnostic
    frame:
      name: "Last frame"
      entity_category: diagnostic
    frame_event:
      name: "Frame event"
      on_value:
        - homeassistant.event:
            event: esphome.aldes_frame
            data:
              value: !lambda "return x;"

  - platform: aldes_cb
    aldes_cb_id: cb
    aldes_value: air_mode
    name: "Air mode text"
    format: label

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

## 10. Write timing and coalescing

With the default settings:

1. A number or select change queues a pending write.
2. Each new change restarts the `write_delay` timer.
3. After `write_delay` (default `2s`), the component sends one frame containing
   all pending fields for the same template.
4. The 45-second cooldown, USB readiness, and busy state still apply.
5. If transmission is not allowed, the pending values stay queued.

If `auto_write: false`, step 3 does not happen automatically. Use the `flush`
button/action or the `arm` button/action.

`flush_writes_()` sends one template per call. If values for multiple templates
are pending, the first template is sent and the others remain queued for later
loop iterations.

`arm` and `flush` are subject to the same USB/cooldown checks. The log line
`SEND ... refus (USB_NOT_READY)`, `BUSY`, or `COOLDOWN` explains a rejected
attempt.

## 11. Validation rules

The Python schema rejects these configurations before code generation:

- Duplicate `frames` IDs or `write_frames` IDs.
- A `read.frame` or `write.frame` that does not exist.
- A read/write offset that exceeds the target frame length.
- A write frame whose `bytes` length does not match `length`.
- A write frame with `bytes[2] != length`.
- A write frame with `bytes[3] != 0xFF`.
- A write frame with `bytes[4] != opcode`.
- A `sum8_zero` frame whose `bytes[-2]` does not match `delimiter`.
- `write.min` without `write.max`, or vice versa.
- `write.step <= 0`.
- `write.options` keys that do not fit the format width.
- Empty `write.options` labels.
- A `datetime` entity whose value has no `read.format: fat_clock` or no `write`
  descriptor.
- A component on a non-ESP32-S3 variant or with Arduino framework.

Platform-level behavior is not fully schema-enforced. In particular:

- A `sensor`, `binary_sensor`, or `text_sensor` bound to a value without a
  `read` descriptor will not publish useful data.
- A `number` or `select` bound to a value without a `write` descriptor will
  log a rejected write at runtime.
- A `select` without `options` is rejected by its platform schema.

Bind each entity to a value that has the matching descriptor.

## 12. Troubleshooting

| Symptom | Likely cause |
| --- | --- |
| `unknown frame` during config validation | The `read.frame` or `write.frame` name does not exist in `frames`/`write_frames`. |
| `read exceeds frame length` | `offset + format width > frame length`. |
| `write exceeds frame length` | `offset + format width > template length`. |
| `bytes[4] must equal opcode` | The template’s byte 4 is not the declared `opcode`. For the 88-byte frames, use `opcode: 0x10`. |
| `bytes[-2] must equal delimiter` | The template’s penultimate byte is not `0xFE`, or the delimiter is misconfigured. |
| `values.<key>.write.options: ... does not fit` | An option raw value is too large for the selected format width. |
| Sensor is `unavailable`/`NAN` | No matching frame has arrived, the frame is older than `report_window`, or the raw field matches `invalid`. |
| Number/select changes do nothing | The value has no write descriptor, the value is outside min/max/step, or `auto_write` is false and no `flush`/`arm` was triggered. |
| `SEND ... refus (USB_NOT_READY)` | USB is not initialized or mounted. |
| `SEND ... refus (BUSY)` | A transfer is still in progress. |
| `SEND ... refus (COOLDOWN)` | The 45-second post-transmission cooldown is active. |
| `VALUE ... frame store full` | More than 16 distinct `(header, opcode, length)` read keys are registered. |
| `Template ... fehlt` or registry full | More than 8 templates are defined, or a value references a missing template. |

## 13. Verification

```sh
python3 -m compileall -q components
esphome config aldes-ha-connect.yaml
esphome compile aldes-ha-connect.yaml
sh tests/run_esphome.sh
```

Expected results:

- `compileall` produces no output.
- `esphome config` prints `Configuration is valid!`.
- `esphome compile` ends with `Successfully compiled program.`
- The host test prints `653 checks, 0 failures`.
