/* Generic value descriptors for Aldes frames.
 *
 * Pure C without ESP dependencies. A read descriptor locates a scalar in a
 * stored frame; a write descriptor locates the same scalar in a write
 * template. Formats cover the protocol's integer, bit, BCD and FAT-clock
 * fields. The template registry owns the complete write frames.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "aldes_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALDES_VALUE_MAX_TEMPLATES 8

/* 0x23 time programming: four programs (A/B heating, C/D cooling), seven days
 * from Monday, four little-endian bytes per day. Bit 0 is 0 h, one bit per
 * hour, 1 = Comfort. The upper eight bits of each day word are not used. */
#define ALDES_TIME_PROGRAM_OFFSET 5
#define ALDES_TIME_PROGRAM_DAYS 7
#define ALDES_TIME_PROGRAM_DAY_BYTES 4
#define ALDES_TIME_PROGRAM_BYTES (ALDES_TIME_PROGRAM_DAYS * ALDES_TIME_PROGRAM_DAY_BYTES)
#define ALDES_TIME_PROGRAM_COUNT 4

typedef enum {
  ALDES_FMT_U8,
  ALDES_FMT_S8,
  ALDES_FMT_U16LE,
  ALDES_FMT_S16LE,
  ALDES_FMT_U16BE,
  ALDES_FMT_S16BE,
  ALDES_FMT_U32LE,
  ALDES_FMT_S32LE,
  ALDES_FMT_U32BE,
  ALDES_FMT_S32BE,
  ALDES_FMT_BIT,
  ALDES_FMT_BCD,
  ALDES_FMT_FAT_CLOCK,
} aldes_format_t;

typedef enum {
  ALDES_CHECKSUM_NONE,
  ALDES_CHECKSUM_SUM8_ZERO,
} aldes_checksum_t;

typedef struct {
  aldes_header_t header;
  uint8_t opcode;
  uint16_t length;
  uint16_t offset;
  uint8_t size; /* 0 = derive from format; required for BCD */
  uint8_t bit;  /* 0..7 for ALDES_FMT_BIT */
  aldes_format_t format;
  float scale; /* raw -> value: value = raw * scale + add */
  float add;
  bool has_invalid;
  uint32_t invalid_raw; /* compared against the unsigned raw bits */
} aldes_read_desc_t;

typedef struct {
  uint8_t template_index;
  uint16_t offset;
  uint8_t size;
  uint8_t bit;
  aldes_format_t format;
  float scale; /* value -> raw: raw = round((value - add) / scale) */
  float add;
  float min_value;
  float max_value;
  float step;
  uint32_t mask;
  bool has_range;
  bool has_step;
  bool has_mask;
} aldes_write_desc_t;

typedef struct {
  const char *name;
  bool has_read;
  aldes_read_desc_t read;
  bool has_write;
  aldes_write_desc_t write;
} aldes_value_desc_t;

typedef struct {
  const char *name;
  uint8_t opcode;
  uint16_t length;
  const uint8_t *bytes;
  aldes_checksum_t checksum;
  uint16_t checksum_offset; /* 0 = length-1 */
  uint8_t delimiter;        /* 0xFE expected before checksum; 0 = no check */
} aldes_write_template_t;

typedef struct {
  aldes_write_template_t templates[ALDES_VALUE_MAX_TEMPLATES];
  size_t count;
} aldes_template_registry_t;

uint8_t aldes_format_width(aldes_format_t format, uint8_t size);

/* Decodes a scalar. Returns false on bounds/format errors. `valid` is false
 * when the raw bits match the invalid marker; value is NAN in that case. */
bool aldes_value_decode(const aldes_read_desc_t *desc, const uint8_t *frame, uint16_t frame_len, float *value,
                        uint32_t *raw, bool *valid);

bool aldes_value_validate(const aldes_write_desc_t *desc, float value);
bool aldes_value_encode(const aldes_write_desc_t *desc, float value, uint8_t *frame, uint16_t frame_len);
bool aldes_value_encode_raw(const aldes_write_desc_t *desc, uint32_t raw, uint8_t *frame, uint16_t frame_len);

void aldes_template_registry_init(aldes_template_registry_t *registry);
int aldes_template_register(aldes_template_registry_t *registry, const aldes_write_template_t *tmpl);
const aldes_write_template_t *aldes_template_find(const aldes_template_registry_t *registry, const char *name);
bool aldes_template_seal(const aldes_write_template_t *tmpl, uint8_t *frame, uint16_t len);

float aldes_fat_clock_to_epoch(uint32_t value);

/* Encodes date/time fields into a FAT/DOS clock value. Returns false for
 * out-of-range fields (valid years are 1980..2107). */
bool aldes_fat_clock_encode_fields(uint16_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute,
                                   uint8_t second, uint32_t *out);

typedef enum {
  ALDES_VACATION_NONE,     /* departure and return are both null */
  ALDES_VACATION_ACTIVE,   /* departure < return, vacation period */
  ALDES_VACATION_HORS_GEL, /* departure set, return null */
  ALDES_VACATION_INVALID,  /* only return set, or return <= departure */
} aldes_vacation_mode_t;

aldes_vacation_mode_t aldes_vacation_mode(uint32_t departure, uint32_t return_value);
bool aldes_vacation_is_active(aldes_vacation_mode_t mode, uint32_t departure, uint32_t return_value, uint32_t clock,
                              bool clock_valid);
bool aldes_freeze_protection_is_active(aldes_vacation_mode_t mode, uint32_t departure, uint32_t clock,
                                       bool clock_valid);

/* Reads one day bitmap from a 0x23 frame. program is 0..3 (A..D), day is 0..6
 * (Monday..Sunday). Returns false when the frame is too short. */
bool aldes_time_program_day(const uint8_t *frame, uint16_t frame_len, uint8_t program, uint8_t day, uint32_t *mask);

/* Formats one program as seven 24-character hour bitmaps:
 *   Mo 000000011000000001111110; Tu ...; Su ...
 * The first character is 0 h, the last is 23 h. The upper eight bits of each
 * day word are ignored. Returns false on invalid input or a short buffer. */
bool aldes_time_program_format(const uint8_t *frame, uint16_t frame_len, uint8_t program, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
