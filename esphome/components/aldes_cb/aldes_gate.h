/* AldesConnect Box clone — control filter.
 *
 * Translation of firmware/src/control_protocol.c and the release logic from
 * pico.Pilot.send(): one release (ARM) authorizes exactly one attempt within
 * 30 s; the ID must be strictly greater than the last accepted one; the 45 s
 * observation guard (observation window after the last confirmed change) lives
 * in the component because that is where the clock lives.
 *
 * Pure logic, checked in the host test with the same vectors as
 * firmware/tests/test_protocol.c.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Firmware constant: one attempt, 30 s window. */
#define ALDES_ARM_WINDOW_MS 30000u
/* From pico.Pilot(cooldown=45): the next change may start only after 45 s
 * without a confirmed change (observation time of the 0x21 report). */
#define ALDES_COOLDOWN_MS 45000u
/* From pico.Workbench(timeout=90). */
#define ALDES_TX_TIMEOUT_MS 90000u

typedef struct {
  bool armed;
  uint32_t armed_at;
  uint32_t last_id;
} aldes_gate_t;

void aldes_gate_disarm(aldes_gate_t *gate); 
void aldes_gate_arm(aldes_gate_t *gate, uint32_t now_ms);
/* Always consumes the release; accepts only when armed, inside the window,
 * and id > last_id. Corresponds to gate_take() in the firmware. */
bool aldes_gate_take(aldes_gate_t *gate, uint32_t now_ms, uint32_t id);

/* Calls int(s['last']) + 1 from pico.Workbench, but never uses 0 as an ID. */
uint32_t aldes_gate_next_id(const aldes_gate_t *gate);

/* 45 s lockout; applies equally to ARM and SEND. */
uint32_t aldes_cooldown_remaining(uint32_t now_ms, uint32_t last_done_ms);

/* A status snapshot as exposed by the component (Pico STATUS lines and
 * pico.Workbench.state() use the same field names). */
typedef struct {
  bool usb_initialized;
  bool mounted;
  bool armed;        /* release is currently armed (window still open)      */
  bool tx_busy;
  uint32_t last_id;
  uint32_t tx_id;
  const char *tx_state;
} aldes_gate_status_t;

/* SEND command in Pico format "SEND <id> <hex>" (control_protocol.parse_send). */
bool aldes_parse_send(const char *line, uint32_t *id, uint8_t *out, uint16_t *len, uint16_t capacity);
/* Hex decoding for raw commands ("FDFA..." without SEND), e.g. from an HA lambda. */
bool aldes_parse_hex(const char *text, uint8_t *out, uint16_t *len, uint16_t capacity);
/* Convert a binary frame to hex ("FDFA..." uppercase, like frame.hex() in Python). */
void aldes_hex_encode(const uint8_t *data, uint16_t len, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
