/* Header-aware store for the latest Aldes frames.
 *
 * Pure C without ESP dependencies: the same code runs on the device and in
 * tests/aldes_host_tests.c. A frame is identified by its header (FA FD report
 * or FF FD confirmation), opcode and total length. The store keeps only the
 * latest frame per registered key; value descriptors decode from it on demand.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ALDES_FRAME_MAX 300
#define ALDES_FRAME_SLOTS 16
#define ALDES_TX_MAX 512

typedef enum {
  ALDES_HEADER_FAFD = 0, /* heat pump report: FA FD ... */
  ALDES_HEADER_FFFD = 1, /* direct response/confirmation: FF FD ... */
  ALDES_HEADER_ANY = 2,  /* match either header, newest frame wins */
} aldes_header_t;

typedef struct {
  aldes_header_t header;
  uint8_t opcode;   /* byte after the FF marker */
  uint16_t length;  /* expected total frame length */
  uint16_t len;     /* received length */
  uint32_t received_ms;
  bool valid;
  uint8_t data[ALDES_FRAME_MAX];
} aldes_frame_slot_t;

typedef struct {
  aldes_frame_slot_t slots[ALDES_FRAME_SLOTS];
  size_t count;
} aldes_frame_store_t;

void aldes_frame_store_init(aldes_frame_store_t *store);

/* Idempotent. Returns the slot index, or -1 when the store is full.
 * ALDES_HEADER_ANY registers both concrete headers. */
int aldes_frame_store_register(aldes_frame_store_t *store, aldes_header_t header, uint8_t opcode, uint16_t length);

/* Copies a complete, checksum-validated frame into the matching slot. */
bool aldes_frame_store_put(aldes_frame_store_t *store, aldes_header_t header, const uint8_t *data, uint16_t len,
                           uint32_t now_ms);

/* Returns the latest matching slot, or NULL. ALDES_HEADER_ANY returns the
 * newest valid frame across both concrete headers. */
const aldes_frame_slot_t *aldes_frame_store_find(const aldes_frame_store_t *store, aldes_header_t header,
                                                 uint8_t opcode, uint16_t length);

uint8_t aldes_frame_sum8(const uint8_t *data, uint16_t len);

/* frame[len-1] = -(sum(frame[0..len-2])) & 0xFF. */
void aldes_frame_seal(uint8_t *data, uint16_t len);

#ifdef __cplusplus
}
#endif
