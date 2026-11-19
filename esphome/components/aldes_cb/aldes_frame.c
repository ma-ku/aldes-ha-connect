/* Header-aware frame store; see aldes_frame.h. */

#include <string.h>

#include "aldes_frame.h"

void aldes_frame_store_init(aldes_frame_store_t *store) {
  memset(store, 0, sizeof(*store));
}

int aldes_frame_store_register(aldes_frame_store_t *store, aldes_header_t header, uint8_t opcode, uint16_t length) {
  if (header == ALDES_HEADER_ANY) {
    const int report = aldes_frame_store_register(store, ALDES_HEADER_FAFD, opcode, length);
    const int confirmation = aldes_frame_store_register(store, ALDES_HEADER_FFFD, opcode, length);
    return (report >= 0 && confirmation >= 0) ? report : -1;
  }
  for (size_t i = 0; i < store->count; i++) {
    const aldes_frame_slot_t *slot = &store->slots[i];
    if (slot->header == header && slot->opcode == opcode && slot->length == length) return (int) i;
  }
  if (store->count >= ALDES_FRAME_SLOTS) return -1;
  aldes_frame_slot_t *slot = &store->slots[store->count];
  memset(slot, 0, sizeof(*slot));
  slot->header = header;
  slot->opcode = opcode;
  slot->length = length;
  return (int) store->count++;
}

bool aldes_frame_store_put(aldes_frame_store_t *store, aldes_header_t header, const uint8_t *data, uint16_t len,
                           uint32_t now_ms) {
  if (data == NULL || len < 6 || len > ALDES_FRAME_MAX) return false;
  for (size_t i = 0; i < store->count; i++) {
    aldes_frame_slot_t *slot = &store->slots[i];
    if (slot->header != header || slot->opcode != data[4] || slot->length != len) continue;
    memcpy(slot->data, data, len);
    slot->len = len;
    slot->received_ms = now_ms;
    slot->valid = true;
    return true;
  }
  return false;
}

const aldes_frame_slot_t *aldes_frame_store_find(const aldes_frame_store_t *store, aldes_header_t header,
                                                 uint8_t opcode, uint16_t length) {
  if (header == ALDES_HEADER_ANY) {
    const aldes_frame_slot_t *best = NULL;
    for (size_t i = 0; i < store->count; i++) {
      const aldes_frame_slot_t *slot = &store->slots[i];
      if (slot->opcode != opcode || slot->length != length || !slot->valid) continue;
      if (best == NULL || (int32_t) (slot->received_ms - best->received_ms) > 0) best = slot;
    }
    return best;
  }
  for (size_t i = 0; i < store->count; i++) {
    const aldes_frame_slot_t *slot = &store->slots[i];
    if (slot->header == header && slot->opcode == opcode && slot->length == length && slot->valid) return slot;
  }
  return NULL;
}

uint8_t aldes_frame_sum8(const uint8_t *data, uint16_t len) {
  uint8_t sum = 0;
  for (uint16_t i = 0; i < len; i++) sum = (uint8_t) (sum + data[i]);
  return sum;
}

void aldes_frame_seal(uint8_t *data, uint16_t len) {
  if (len == 0) return;
  uint8_t sum = 0;
  for (uint16_t i = 0; i + 1 < len; i++) sum = (uint8_t) (sum + data[i]);
  data[len - 1] = (uint8_t) ((0u - sum) & 0xFFu);
}
