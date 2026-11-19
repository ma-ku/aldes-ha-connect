# Architecture

This document describes the internal structure of the `aldes_cb` ESPHome
component. It is intended for maintainers who need to change the USB transport,
the frame/value engine, or the generated entity code.

The central design rule is:

> The C++ layer owns the byte-exact USB transport, frame validation, storage,
> timing, and gate semantics. The YAML layer owns the protocol map: which bytes
> are read, how they are scaled, and which template frames are written.

That separation is what allows a new value such as an outdoor temperature to be
added without touching C++.

## 1. Component map

| File | Responsibility |
| --- | --- |
| `components/aldes_cb/aldes_desc.c/.h` | Byte-exact USB device, configuration, and string descriptors. |
| `components/aldes_cb/aldes_cb.cpp/.h` | TinyUSB class driver, control requests, frame parser, runtime, value registry, write queue, time-program request/polling, entity sinks, diagnostics, services. |
| `components/aldes_cb/aldes_frame.c/.h` | Pure C header-aware store for the latest received frames. |
| `components/aldes_cb/aldes_value.c/.h` | Pure C value codecs, descriptors, checksum sealing, write-template registry, and 0x23 time-program bitmaps. |
| `components/aldes_cb/aldes_gate.c/.h` | Pure C ARM window, one-attempt gate, cooldown, TX timeout helpers, and `SEND` parser. |
| `components/aldes_cb/__init__.py` | ESPHome schema, validation, static descriptor/template code generation, and platform helpers. |
| `components/aldes_cb/sensor.py` | Generic read-only float sensor. |
| `components/aldes_cb/binary_sensor.py` | Generic read-only boolean sensor (`value >= 0.5`) and computed vacation flags. |
| `components/aldes_cb/number.py` | Generic read/write numeric control. |
| `components/aldes_cb/select.py` | Generic enumerated control with an index-to-raw mapping. |
| `components/aldes_cb/datetime.py` | Writable FAT-clock entity with exact raw publication. |
| `components/aldes_cb/button.py` | Action button (`arm`, `stop`, `usb_on`, `flush`, `vacation_clear`, `vacation_freeze`, `request_time_program`, `template`). |
| `components/aldes_cb/text_sensor.py` | Diagnostic text sensors, value-backed `label`/`raw`/`hex`/`datetime` text, and computed vacation/time-program state. |
| `components/aldes_cb/presets/aldes_t_one_0x21.yaml` | T.ONE/AquaAir preset: frames, write templates, and values. |
| `components/aldes_cb_services/__init__.py` | Registers `write`, `write_raw`, `flush`, `arm`, `stop`, and `usb_on` on the native API. |

## 2. Data flow

```text
                         PAC heat pump
                              |
                    USB CDC (bulk OUT/IN, interrupt)
                              |
                              v
                 TinyUSB custom class driver
                 (aldes_cb.cpp, aldes_desc.c)
                              |
                              | byte stream
                              v
                       frame_feed()
                              |
                              v
                       frame_emit()
                    /          |           \
          diagnostics     frame store     frame_event
       log/status/frame   (header,         (JSON text
                          opcode, length)   sensor)
                              |
                              | publish_() every loop
                              v
                    aldes_value_decode()
                    (read descriptor)
                              |
                              v
                         ValueSink
                    /      |      |      \
               sensor  binary  number  select/text
                              ^
                              |
   HA entity or API service -> request_write()/request_write_raw()
                              |
                              v
                       pending_writes_
                              |
                 write_delay / auto_write / flush / arm
                              |
                              v
                       flush_writes_()
                              |
              copy template -> encode fields -> seal
                              |
                              v
                       submit_frame_()
                              |
                              v
                    aldes_tx_start_public()
                              |
                              v
                         USB bulk IN
```

## 3. USB transport

The component does not use ESPHome's `uart:` or `usb_cdc_acm:` components.
`aldes_cb` installs TinyUSB itself through `usbd_app_driver_get_cb()` so the
device enumerates exactly like an Aldes ConnectBox:

- VID/PID `0x0483` / `0x5740`
- device class `0x02`, interface class `0x02`, subclass `0x00`
- interrupt endpoint `0x82` (8 bytes), bulk OUT `0x01` (64 bytes), bulk IN
  `0x81` (64 bytes)
- the same strings, line-coding response, and control-request behavior as the
  original box

`aldes_desc.c` supplies the descriptor bytes. `aldes_cb.cpp` implements the
class requests (GET/SET_LINE_CODING, SET_CONTROL_LINE_STATE, SEND_BREAK, vendor
requests) and forwards received bulk data to `frame_feed()`.

The TX path is intentionally conservative:

- `aldes_tx_start_public()` copies a complete frame into the USB-RAM TX buffer.
- `aldes_tx_service()` handles completion, ZLP behavior, timeout, and state.
- `ALDES_TX_TIMEOUT_MS` is 90 seconds.
- `ALDES_TX_MAX` is 512 bytes.
- A frame is only submitted when USB is ready, no transfer is busy, and the
  cooldown has expired.

## 4. Receive path

### 4.1 Frame assembly

`frame_feed()` is a four-state byte parser:

| State | Meaning |
| --- | --- |
| 0 | Wait for `0xFA` or `0xFF`. |
| 1 | Expect `0xFD`; anything else resynchronizes. |
| 2 | Read the length byte (`frame[2]`). |
| 3 | Copy bytes until `frame_idx >= frame_len`, then call `frame_emit()`. |

Accepted wire headers:

- `FA FD` — unsolicited monitoring/report frame.
- `FF FD` — direct response/confirmation frame.

A read descriptor may also use `header: any`. This is not a wire header: it
registers both `FA FD` and `FF FD` for the same opcode/length and returns the
newest valid frame. Use it when the PAC may send the same logical response under
either header.

The length byte is the total frame length including header, delimiter, and
checksum. Frames shorter than 6 bytes or longer than `ALDES_FRAME_MAX` (300)
are rejected.

A partially received frame is discarded after 20 ms of USB silence. This is
necessary because the ESP32-S3 USB-OTG path does not provide a transfer boundary.

### 4.2 Validation

`frame_emit()` computes:

- `sum8`: the sum of every byte in the frame; valid frames sum to zero.
- framing: `frame[3] == 0xFF` and `frame[len - 2] == 0xFE`.
- an optional CRC-8/DARC value, logged as a diagnostic oracle.

A frame is accepted into the store only when `sum8` is zero and the framing
bytes match. The CRC is logged but does not gate acceptance; the 8-bit sum is
the authoritative check.

The opcode is byte 4 (`frame[4]`), for example `0x21` for a 0x21 report and
`0x10` for the 0x58-length write frame.

### 4.3 Frame store

`aldes_frame_store_t` holds up to 16 registered slots. Each slot is keyed by:

```text
(header, opcode, length)
```

A slot stores only the latest complete frame plus `received_ms` and `valid`.
`aldes_frame_store_register()` is idempotent; `ALDES_HEADER_ANY` registers both
wire headers. `aldes_frame_store_put()` copies a frame only into an already
registered matching slot. `aldes_frame_store_find()` returns the latest valid
slot, or the newest matching slot across both headers for `ALDES_HEADER_ANY`.

Registration happens during code generation: every `values.<key>.read`
descriptor registers its frame key. A frame that no value references is still
stored if a frame slot was registered, but no entity will publish it.

### 4.4 Publication

`publish_()` runs in the main loop. For each value with a read descriptor it:

1. Finds the latest frame slot.
2. Checks freshness against `report_window` (default 25 s).
3. Calls `aldes_value_decode()`.
4. Calls `ValueSink::publish()` for every sink attached to that value.

If the slot is missing or stale, the sink receives `NAN`/`valid=false`. A
`ValueSink` suppresses repeated identical values, so a stale frame does not
spam Home Assistant every loop.

## 5. Value model

### 5.1 Read descriptor

`aldes_read_desc_t` locates a scalar inside a received frame:

```c
typedef struct {
  aldes_header_t header;
  uint8_t opcode;
  uint16_t length;
  uint16_t offset;
  uint8_t size;   /* 0 = derive from format; required for BCD */
  uint8_t bit;    /* 0..7 for ALDES_FMT_BIT */
  aldes_format_t format;
  float scale;    /* value = raw * scale + add */
  float add;
  bool has_invalid;
  uint32_t invalid_raw;
} aldes_read_desc_t;
```

The decoder reads the unsigned raw bits, compares them with `invalid_raw`
before any signed conversion, then converts signed formats and applies
`scale`/`add`. This means an invalid marker such as `0xFFFF` works for both
`u16le` and `s16le`.

### 5.2 Write descriptor

`aldes_write_desc_t` locates the same scalar inside a write template:

```c
typedef struct {
  uint8_t template_index;
  uint16_t offset;
  uint8_t size;
  uint8_t bit;
  aldes_format_t format;
  float scale;    /* raw = round((value - add) / scale) */
  float add;
  float min_value;
  float max_value;
  float step;
  uint32_t mask;  /* optional bit/partial-write mask */
  bool has_range;
  bool has_step;
  bool has_mask;
} aldes_write_desc_t;
```

Validation is applied before encoding:

- `min_value <= value <= max_value` when a range is configured.
- `(value - origin) / step` is an integer (epsilon `1e-4`) when a step is
  configured. The origin is `min_value` when a range exists, otherwise `add`.
- The resulting raw value must fit the selected format.

`request_write_raw()` bypasses the scaled validation and writes the supplied
raw value directly. It is intended for enumerations and diagnostics where the
caller already knows the protocol value.

### 5.3 Formats

| Format | Width | Semantics |
| --- | --- | --- |
| `u8` | 1 | unsigned 8-bit |
| `s8` | 1 | signed 8-bit |
| `u16le` | 2 | unsigned little-endian |
| `s16le` | 2 | signed little-endian |
| `u16be` | 2 | unsigned big-endian |
| `s16be` | 2 | signed big-endian |
| `u32le` | 4 | unsigned little-endian |
| `s32le` | 4 | signed little-endian |
| `u32be` | 4 | unsigned big-endian |
| `s32be` | 4 | signed big-endian |
| `bit` | 1 | one bit at `bit` (0..7) |
| `bcd` | `size` (default 2) | packed binary-coded decimal |
| `fat_clock` | 4 | DOS/FAT date-time, decoded to a Unix epoch float and encoded from an epoch or raw value |

`fat_clock` supports read and write. Decoding converts the packed value to Unix
seconds using the same civil-date math as the legacy decoder. The result is a
`float`, so a `timestamp` sensor has limited precision; the `datetime` platform
uses the raw FAT value directly and is exact. Encoding validates the
1980–2107 FAT range and writes the packed little-endian value. Raw `0` is the
null value used by the vacation fields.

### 5.4 Invalid handling

When the raw bits equal `invalid_raw`:

- `aldes_value_decode()` returns `true` (the frame was structurally valid),
- `valid` is set to `false`,
- `value` is set to `NAN`.

Platform behavior:

| Platform | Invalid value |
| --- | --- |
| `sensor` | publishes `NAN` |
| `binary_sensor` | publishes `false` |
| `number` | publishes `NAN` |
| `select` | publishes an empty state |
| `text_sensor` | publishes an empty string |

### 5.5 Vacation interpretation

The vacation fields are raw FAT-clock values. `aldes_vacation_mode()` classifies
them:

| Departure | Return | Mode |
| --- | --- | --- |
| `0` | `0` | `ALDES_VACATION_NONE` |
| non-zero | `0` | `ALDES_VACATION_HORS_GEL` |
| non-zero | later than departure | `ALDES_VACATION_ACTIVE` |
| `0` | non-zero | `ALDES_VACATION_INVALID` |
| non-zero | not later than departure | `ALDES_VACATION_INVALID` |

`aldes_vacation_is_active()` requires `ALDES_VACATION_ACTIVE` and a valid PAC
clock between departure and return, inclusive. `aldes_freeze_protection_is_active()`
requires `ALDES_VACATION_HORS_GEL` and a valid PAC clock at or after departure.
The C++ publish loop maps the mode to `none`, `vacation`, `hors_gel`, or
`invalid` and updates the computed text and binary sensors.

### 5.6 Time programming

The 0x23 report is not a scalar. `aldes_time_program_day()` reads one day
bitmap from `5 + program * 28 + day * 4`; `aldes_time_program_format()` renders
one program as seven 24-character hour bitmaps (`Mo 000...; Tu ...`). The
component registers the configured schedule frame at setup, keeps the last
received frame regardless of the normal report window, and publishes four
`TextSink`s. `request_time_program()` submits the configured request template
through the normal gate. An optional `poll_interval` calls the same method from
the main loop; `0` disables polling. Requests are subject to the existing USB
and cooldown checks.

## 6. Write templates

A write template is a complete frame, not a patch. It is stored in
`aldes_write_template_t`:

```c
typedef struct {
  const char *name;
  uint8_t opcode;
  uint16_t length;
  const uint8_t *bytes;
  aldes_checksum_t checksum;
  uint16_t checksum_offset; /* 0 = length-1 */
  uint8_t delimiter;        /* 0xFE expected at len-2; 0 = no check */
} aldes_write_template_t;
```

The registry holds up to 8 templates. Registering a duplicate name replaces the
existing entry; the Python schema requires unique template IDs in the final
configuration.

`aldes_template_seal()`:

1. Verifies the frame length matches the template.
2. Verifies `frame[len - 2] == delimiter` when a delimiter is configured.
3. Computes the checksum at `checksum_offset` (or the last byte when the offset
   is 0) using `sum8_zero`.

For `sum8_zero`, the checksum byte is chosen so that the sum of all bytes in
the frame is zero modulo 256.

The Python schema validates the template envelope before code generation:

- `len(bytes) == length`
- `bytes[2] == length`
- `bytes[3] == 0xFF`
- `bytes[4] == opcode`
- `bytes[-2] == delimiter` for `sum8_zero`

The `opcode` field is metadata and validation; the actual transmitted bytes are
the `bytes` array.

## 7. Write path

### 7.1 Queueing

`request_write(name, value)`:

1. Finds the value entry.
2. Rejects the request if the value has no write descriptor.
3. Validates the value against min/max/step.
4. Inserts or updates a `PendingWrite` keyed by value name.
5. Resets `pending_since_ms_`.

`request_write_raw(name, raw)` does the same without scaled validation.

A newer write for the same value replaces the older pending value. This is what
allows a number slider to be dragged without queuing intermediate values.

### 7.2 Coalescing

`service_writes_()` runs in `loop()`:

- If there are no pending writes, or `auto_write` is false, it returns.
- If `write_delay` has not elapsed since the last change, it returns.
- If `send_allowed_()` is false (USB not ready, TX busy, cooldown), it returns
  and retries on a later loop.
- Otherwise it calls `flush_writes_()`.

`flush_writes_()`:

1. Picks the first pending value's template.
2. Copies the template bytes into a local frame.
3. Applies every pending value that targets the same template.
4. Seals the frame.
5. Calls `submit_frame_()`.
6. On success, removes all pending values for that template.
7. Returns after one frame.

If submission fails, the pending values remain queued for a later attempt.
Values for other templates remain queued for later loop iterations.

### 7.3 Explicit flush and arm

- `flush` calls `flush_writes()` immediately. It ignores `write_delay` but still
  requires USB ready, no busy transfer, and no cooldown.
- `arm` calls `arm_from_ui()`, which arms the gate and immediately flushes
  pending writes.
- `vacation_clear` cancels pending vacation-field writes, queues both fields as
  null, and flushes.
- `vacation_freeze` copies the current or pending departure value into the
  `vacation` frame, queues a null `vacation_return`, and flushes. Without a
  departure it logs and does nothing.
- A `template` button submits the named template directly.

`submit_frame_()` is the single TX entry point. It allocates the next gate ID,
arms the gate, consumes the one attempt, logs `ACTION`, and starts the USB
transfer. This means queued value writes do not require a separate `arm` step;
the gate is armed and consumed inside `submit_frame_()`. The explicit `arm`
action remains useful for the legacy `SEND` path and for forcing an immediate
flush.

## 8. Gate and safety semantics

The gate is implemented in `aldes_gate.c` and mirrored in `AldesCB`:

- `ALDES_ARM_WINDOW_MS` = 30,000 ms.
- One attempt per explicit ARM for the `SEND` path.
- `ALDES_COOLDOWN_MS` = 45,000 ms after a completed transmission.
- `ALDES_TX_TIMEOUT_MS` = 90,000 ms.
- IDs are strictly increasing; `0` is never used.

`send_allowed_()` checks:

1. USB initialized and mounted.
2. No TX transfer in progress.
3. Cooldown expired.

`stop` disarms the gate and cancels a busy transfer. `usb_on` reattaches the
controller without replaying a frame.

## 9. Runtime and concurrency

`setup()`:

- creates the recursive mutex,
- creates the default log sink if none is configured,
- creates and starts `AldesCBServices` when `aldes_cb_services` is present,
- installs TinyUSB.

`loop()` order:

1. `aldes_tx_service()`
2. `aldes_frames_flush_inactivity()`
3. `aldes_diag_loop()`
4. `publish_()`
5. `service_writes_()`
6. status/frame text sensor publication
7. sink flush

The USB task writes into the shared frame store and frame-event buffers under
`s_shared.lock`. `publish_()` reads the store under the same recursive mutex.
Entity callbacks are not invoked from the USB task; sinks are flushed from the
main loop. This keeps ESPHome entity publication on the expected task.

`frame_generation` increments whenever a valid frame is stored. It is available
for diagnostics and future change-driven publication.

## 10. Python code generation

`components/aldes_cb/__init__.py` is the central schema and code generator.

At validation time it:

- validates frame IDs and write-frame IDs are unique,
- validates every read/write offset against its frame length,
- validates write ranges, steps, options, and template references,
- validates the write-frame envelope,
- restricts the component to ESP32-S3 and ESP-IDF.

At code-generation time it:

- emits `static const uint8_t aldes_wf_N[]` arrays for write templates,
- emits `static const aldes_write_template_t aldes_wt_N` descriptors,
- calls `register_write_template()` for each template,
- emits `aldes_read_desc_t`, `aldes_write_desc_t`, and
  `aldes_value_desc_t` initializers,
- calls `register_value()` for each value.

Platform files use `PLATFORM_SCHEMA_BASE`, `sink_schema()`, and `new_sink()` to
create a sink object and attach a generated callback to the entity.

`get_value_config()` reads the final `aldes_cb` config so platform defaults can
come from the value descriptor:

- `number` uses `write.min`, `write.max`, and `write.step` unless overridden.
- `text_sensor` with `format: label` uses `write.options`.
- `select` uses its entity-level `options` and `raw_values`.

Presets are ordinary YAML package files. They are included with `packages:`,
not with a Python preset registry. This keeps the preset data in YAML; the
device config can override individual values by key.

## 11. Diagnostics

The component exposes:

- `text_sensor.log` — every Pico-style log line.
- `text_sensor.status` — periodic status line with USB, counters, values,
  pending writes, and template count.
- `text_sensor.frame` — the latest frame summary.
- `text_sensor.frame_event` — JSON with `line`, `opcode`, and raw `hex`.
- `aldes_test_get_frame(header, opcode, length, ...)` — host-test hook for
  retrieving a stored frame.

The status line includes:

```text
values=<n> pending=<n> templates=<n>
```

and the existing USB/control/frame counters.

## 12. Extension recipes

### Add a read-only value

1. Add a frame entry if the opcode/length is not registered yet.
2. Add a `values.<name>.read` descriptor with frame, offset, format, scale,
   and optional invalid marker.
3. Add a `sensor` or `text_sensor` entity with `aldes_value: <name>`.

No C++ change is required.

### Add a writable value

1. Add or reuse a `write_frames` template.
2. Add `values.<name>.write` with template, offset, format, scale, and range.
3. Add a `number` or `select` entity with `aldes_value: <name>`.

### Add a write template

1. Capture a complete outgoing frame.
2. Put the full byte array in `write_frames`.
3. Set `opcode` to byte 4, `length` to the total length, and keep the
   `0xFF`/`0xFE` framing bytes.
4. Reference it from one or more `values.<name>.write` descriptors.

### Add a new frame header/opcode

1. Add a `frames` entry with `header: report`, `header: confirmation`, or
   `header: any`.
2. Point the read descriptor at that frame ID.
3. Use `header: any` when the same opcode may appear under both headers; the
   newest matching frame wins. Use explicit headers only when both variants
   must be distinguished.

### Add a preset

1. Create a YAML package with `aldes_cb.frames`, `write_frames`, and `values`.
2. Include it from the device config with `packages:`.
3. Override individual keys in the device's own `aldes_cb` block if needed.

## 13. Limits and known constraints

- Frame store: 16 slots.
- Write-template registry: 8 templates.
- Maximum stored frame: 300 bytes.
- Maximum TX frame: 512 bytes.
- One `aldes_cb` instance per device is assumed by `get_value_config()`.
- `bit` handles a single bit; multi-bit bitmaps and arrays are not modeled.
- `fat_clock` write values must be in the FAT range 1980–2107; raw `0` means
  null.
- `write_frames` are complete frames; there is no partial-frame patching.
- The protocol map is authoritative in YAML. Verify new offsets against a
  capture before relying on them.
- `auto_write: false` means queued writes wait for `flush` or `arm`.

## 14. Verification

The architecture is exercised by:

```sh
sh tests/run_esphome.sh
python3 -m compileall -q components
esphome config aldes-ha-connect.yaml
esphome compile aldes-ha-connect.yaml
```

The host test covers the pure C frame store, value codecs, FAT-clock encoding,
vacation interpretation, template registry, checksum sealing, gate vectors, and
0x21 field decoding through the generic descriptors. The firmware build covers
the C++ integration, datetime binding, computed status, and generated entity
code.
