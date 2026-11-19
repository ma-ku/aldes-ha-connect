/* Generic value codec and write-template registry; see aldes_value.h. */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "aldes_value.h"

uint8_t aldes_format_width(aldes_format_t format, uint8_t size) {
  switch (format) {
    case ALDES_FMT_U8:
    case ALDES_FMT_S8:
    case ALDES_FMT_BIT:
      return 1;
    case ALDES_FMT_U16LE:
    case ALDES_FMT_S16LE:
    case ALDES_FMT_U16BE:
    case ALDES_FMT_S16BE:
      return 2;
    case ALDES_FMT_U32LE:
    case ALDES_FMT_S32LE:
    case ALDES_FMT_U32BE:
    case ALDES_FMT_S32BE:
    case ALDES_FMT_FAT_CLOCK:
      return 4;
    case ALDES_FMT_BCD:
      return size ? size : 2;
    default:
      return 0;
  }
}

static uint32_t read_le(const uint8_t *p, uint8_t n) {
  uint32_t v = 0;
  for (uint8_t i = 0; i < n; i++) v |= (uint32_t) p[i] << (8 * i);
  return v;
}

static uint32_t read_be(const uint8_t *p, uint8_t n) {
  uint32_t v = 0;
  for (uint8_t i = 0; i < n; i++) v = (v << 8) | p[i];
  return v;
}

static void write_le(uint8_t *p, uint8_t n, uint32_t v) {
  for (uint8_t i = 0; i < n; i++) p[i] = (uint8_t) (v >> (8 * i));
}

static void write_be(uint8_t *p, uint8_t n, uint32_t v) {
  for (uint8_t i = 0; i < n; i++) p[n - 1 - i] = (uint8_t) (v >> (8 * i));
}

static uint32_t read_bcd(const uint8_t *p, uint8_t n) {
  uint32_t v = 0;
  for (uint8_t i = 0; i < n; i++) {
    const uint8_t hi = p[i] >> 4;
    const uint8_t lo = p[i] & 0x0F;
    if (hi > 9 || lo > 9) return 0;
    v = v * 100u + (uint32_t) hi * 10u + lo;
  }
  return v;
}

static bool write_bcd(uint8_t *p, uint8_t n, uint32_t v) {
  for (uint8_t i = 0; i < n; i++) {
    const uint8_t lo = (uint8_t) (v % 10u);
    v /= 10u;
    const uint8_t hi = (uint8_t) (v % 10u);
    v /= 10u;
    p[n - 1 - i] = (uint8_t) ((hi << 4) | lo);
  }
  return v == 0;
}

float aldes_fat_clock_to_epoch(uint32_t value) {
  const int64_t y = 1980 + (int64_t) ((value >> 25) & 0x7F);
  const int64_t m = (int64_t) ((value >> 21) & 0x0F);
  const int64_t d = (int64_t) ((value >> 16) & 0x1F);
  const int64_t hh = (int64_t) ((value >> 11) & 0x1F);
  const int64_t mm = (int64_t) ((value >> 5) & 0x3F);
  const int64_t ss = (int64_t) ((value & 0x1F) * 2);
  if (m < 1 || m > 12 || d < 1 || hh > 23 || mm > 59) return NAN;

  /* Howard Hinnant's days_from_civil, same as pac_clock_to_epoch_. */
  const int64_t era_y = y - (m <= 2 ? 1 : 0);
  const int64_t era = (era_y >= 0 ? era_y : era_y - 399) / 400;
  const int64_t yoe = era_y - era * 400;
  const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = era * 146097 + doe - 719468;
  return (float) (days * 86400 + hh * 3600 + mm * 60 + ss);
}

static uint8_t fat_days_in_month(uint16_t year, uint8_t month) {
  static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) return 0;
  if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) return 29;
  return days[month - 1];
}

bool aldes_fat_clock_encode_fields(uint16_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute,
                                   uint8_t second, uint32_t *out) {
  if (out == NULL || year < 1980 || year > 2107 || month < 1 || month > 12 || day < 1 ||
      day > fat_days_in_month(year, month) || hour > 23 || minute > 59 || second > 59)
    return false;
  *out = ((uint32_t) (year - 1980) << 25) | ((uint32_t) month << 21) | ((uint32_t) day << 16) |
         ((uint32_t) hour << 11) | ((uint32_t) minute << 5) | ((uint32_t) (second / 2));
  return true;
}

static bool fat_clock_from_epoch(float epoch, uint32_t *out) {
  if (out == NULL || isnan(epoch) || epoch < 0.0f || epoch > 4400000000.0f) return false;
  const int64_t total = (int64_t) floorf(epoch);
  int64_t days = total / 86400;
  int64_t sod = total % 86400;
  if (sod < 0) {
    sod += 86400;
    days--;
  }

  /* Howard Hinnant's civil_from_days, inverse of the decoder above. */
  const int64_t z = days + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = (unsigned) (z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t year_base = (int64_t) yoe + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned day = doy - (153 * mp + 2) / 5 + 1;
  const int month = (int) mp + (mp < 10 ? 3 : -9);
  const uint16_t year = (uint16_t) (year_base + (month <= 2 ? 1 : 0));
  const uint8_t hour = (uint8_t) (sod / 3600);
  const uint8_t minute = (uint8_t) ((sod % 3600) / 60);
  const uint8_t second = (uint8_t) (sod % 60);
  return aldes_fat_clock_encode_fields(year, (uint8_t) month, (uint8_t) day, hour, minute, second, out);
}

aldes_vacation_mode_t aldes_vacation_mode(uint32_t departure, uint32_t return_value) {
  if (departure == 0 && return_value == 0) return ALDES_VACATION_NONE;
  if (departure != 0 && return_value == 0) return ALDES_VACATION_HORS_GEL;
  if (departure != 0 && return_value > departure) return ALDES_VACATION_ACTIVE;
  return ALDES_VACATION_INVALID;
}

bool aldes_vacation_is_active(aldes_vacation_mode_t mode, uint32_t departure, uint32_t return_value, uint32_t clock,
                              bool clock_valid) {
  return mode == ALDES_VACATION_ACTIVE && clock_valid && departure != 0 && return_value > departure &&
         clock >= departure && clock <= return_value;
}

bool aldes_freeze_protection_is_active(aldes_vacation_mode_t mode, uint32_t departure, uint32_t clock,
                                       bool clock_valid) {
  return mode == ALDES_VACATION_HORS_GEL && clock_valid && departure != 0 && clock >= departure;
}

bool aldes_time_program_day(const uint8_t *frame, uint16_t frame_len, uint8_t program, uint8_t day, uint32_t *mask) {
  if (frame == NULL || mask == NULL || program >= ALDES_TIME_PROGRAM_COUNT || day >= ALDES_TIME_PROGRAM_DAYS)
    return false;
  const uint32_t offset = (uint32_t) ALDES_TIME_PROGRAM_OFFSET +
                          (uint32_t) program * ALDES_TIME_PROGRAM_BYTES +
                          (uint32_t) day * ALDES_TIME_PROGRAM_DAY_BYTES;
  if (offset + ALDES_TIME_PROGRAM_DAY_BYTES > frame_len) return false;
  *mask = read_le(frame + offset, ALDES_TIME_PROGRAM_DAY_BYTES);
  return true;
}

bool aldes_time_program_format(const uint8_t *frame, uint16_t frame_len, uint8_t program, char *out, size_t out_len) {
  static const char *const day_names[ALDES_TIME_PROGRAM_DAYS] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
  if (frame == NULL || out == NULL || out_len == 0 || program >= ALDES_TIME_PROGRAM_COUNT) return false;
  out[0] = '\0';
  size_t pos = 0;
  for (uint8_t day = 0; day < ALDES_TIME_PROGRAM_DAYS; day++) {
    uint32_t mask = 0;
    if (!aldes_time_program_day(frame, frame_len, program, day, &mask)) return false;
    if (day != 0) {
      if (pos + 2 >= out_len) return false;
      out[pos++] = ';';
      out[pos++] = ' ';
      out[pos] = '\0';
    }
    const size_t name_len = strlen(day_names[day]);
    if (pos + name_len + 1 + 24 >= out_len) return false;
    memcpy(out + pos, day_names[day], name_len);
    pos += name_len;
    out[pos++] = ' ';
    for (uint8_t hour = 0; hour < 24; hour++) out[pos++] = (mask & (1u << hour)) ? '1' : '0';
    out[pos] = '\0';
  }
  return true;
}

bool aldes_value_decode(const aldes_read_desc_t *desc, const uint8_t *frame, uint16_t frame_len, float *value,
                        uint32_t *raw, bool *valid) {
  if (desc == NULL || frame == NULL || value == NULL || raw == NULL || valid == NULL) return false;
  const uint8_t width = aldes_format_width(desc->format, desc->size);
  if (width == 0 || (uint32_t) desc->offset + width > frame_len) return false;

  const uint8_t *p = frame + desc->offset;
  uint32_t r = 0;
  switch (desc->format) {
    case ALDES_FMT_U8:
    case ALDES_FMT_S8:
      r = p[0];
      break;
    case ALDES_FMT_U16LE:
    case ALDES_FMT_S16LE:
      r = read_le(p, 2);
      break;
    case ALDES_FMT_U16BE:
    case ALDES_FMT_S16BE:
      r = read_be(p, 2);
      break;
    case ALDES_FMT_U32LE:
    case ALDES_FMT_S32LE:
    case ALDES_FMT_FAT_CLOCK:
      r = read_le(p, 4);
      break;
    case ALDES_FMT_U32BE:
    case ALDES_FMT_S32BE:
      r = read_be(p, 4);
      break;
    case ALDES_FMT_BIT:
      r = (p[0] >> desc->bit) & 1u;
      break;
    case ALDES_FMT_BCD:
      r = read_bcd(p, width);
      break;
    default:
      return false;
  }

  *raw = r;
  if (desc->has_invalid && r == desc->invalid_raw) {
    *value = NAN;
    *valid = false;
    return true;
  }

  double v = 0.0;
  switch (desc->format) {
    case ALDES_FMT_S8:
      v = (int8_t) (uint8_t) r;
      break;
    case ALDES_FMT_S16LE:
    case ALDES_FMT_S16BE:
      v = (int16_t) (uint16_t) r;
      break;
    case ALDES_FMT_S32LE:
    case ALDES_FMT_S32BE:
      v = (int32_t) r;
      break;
    case ALDES_FMT_BIT:
      v = (double) (r & 1u);
      break;
    case ALDES_FMT_FAT_CLOCK:
      v = aldes_fat_clock_to_epoch(r);
      break;
    default:
      v = (double) r;
      break;
  }

  *value = (float) (v * (double) desc->scale + (double) desc->add);
  *valid = true;
  return true;
}

bool aldes_value_validate(const aldes_write_desc_t *desc, float value) {
  if (desc == NULL || isnan(value)) return false;
  if (desc->format == ALDES_FMT_FAT_CLOCK) {
    if (value == 0.0f) return true;
    uint32_t raw = 0;
    return fat_clock_from_epoch(value, &raw);
  }
  if (desc->has_range && (value < desc->min_value || value > desc->max_value)) return false;
  if (desc->has_step && desc->step > 0.0f) {
    const double origin = desc->has_range ? (double) desc->min_value : (double) desc->add;
    const double steps = ((double) value - origin) / (double) desc->step;
    if (fabs(steps - round(steps)) > 1e-4) return false;
  }
  return true;
}

static bool raw_in_range(aldes_format_t format, int64_t raw) {
  switch (format) {
    case ALDES_FMT_U8:
      return raw >= 0 && raw <= 0xFF;
    case ALDES_FMT_S8:
      return raw >= -128 && raw <= 127;
    case ALDES_FMT_U16LE:
    case ALDES_FMT_U16BE:
      return raw >= 0 && raw <= 0xFFFF;
    case ALDES_FMT_S16LE:
    case ALDES_FMT_S16BE:
      return raw >= -32768 && raw <= 32767;
    case ALDES_FMT_U32LE:
    case ALDES_FMT_U32BE:
      return raw >= 0 && raw <= 0xFFFFFFFFll;
    case ALDES_FMT_S32LE:
    case ALDES_FMT_S32BE:
      return raw >= -2147483648ll && raw <= 2147483647ll;
    case ALDES_FMT_BIT:
      return raw >= 0 && raw <= 1;
    case ALDES_FMT_BCD:
      return raw >= 0;
    case ALDES_FMT_FAT_CLOCK:
      return raw >= 0 && raw <= 0xFFFFFFFFll;
    default:
      return false;
  }
}

bool aldes_value_encode_raw(const aldes_write_desc_t *desc, uint32_t raw, uint8_t *frame, uint16_t frame_len) {
  if (desc == NULL || frame == NULL) return false;
  const uint8_t width = aldes_format_width(desc->format, desc->size);
  if (width == 0 || (uint32_t) desc->offset + width > frame_len) return false;

  uint8_t *p = frame + desc->offset;
  switch (desc->format) {
    case ALDES_FMT_BIT: {
      const uint32_t mask = desc->has_mask ? desc->mask : (1u << desc->bit);
      const uint32_t bit_value = (raw & 1u) << desc->bit;
      p[0] = (uint8_t) ((p[0] & ~mask) | (bit_value & mask));
      return true;
    }
    case ALDES_FMT_BCD:
      return write_bcd(p, width, raw);
    case ALDES_FMT_U8:
    case ALDES_FMT_S8:
      p[0] = (uint8_t) raw;
      return true;
    case ALDES_FMT_U16LE:
    case ALDES_FMT_S16LE:
      write_le(p, 2, raw);
      return true;
    case ALDES_FMT_U16BE:
    case ALDES_FMT_S16BE:
      write_be(p, 2, raw);
      return true;
    case ALDES_FMT_U32LE:
    case ALDES_FMT_S32LE:
      write_le(p, 4, raw);
      return true;
    case ALDES_FMT_U32BE:
    case ALDES_FMT_S32BE:
      write_be(p, 4, raw);
      return true;
    case ALDES_FMT_FAT_CLOCK:
      write_le(p, 4, raw);
      return true;
    default:
      return false;
  }
}

bool aldes_value_encode(const aldes_write_desc_t *desc, float value, uint8_t *frame, uint16_t frame_len) {
  if (!aldes_value_validate(desc, value)) return false;
  if (desc->format == ALDES_FMT_FAT_CLOCK) {
    uint32_t raw = 0;
    if (value != 0.0f && !fat_clock_from_epoch(value, &raw)) return false;
    return aldes_value_encode_raw(desc, raw, frame, frame_len);
  }
  if (desc->scale == 0.0f) return false;
  const double raw_d = ((double) value - (double) desc->add) / (double) desc->scale;
  const int64_t raw = (int64_t) (raw_d >= 0.0 ? floor(raw_d + 0.5) : ceil(raw_d - 0.5));
  if (!raw_in_range(desc->format, raw)) return false;
  return aldes_value_encode_raw(desc, (uint32_t) (raw & 0xFFFFFFFFll), frame, frame_len);
}

void aldes_template_registry_init(aldes_template_registry_t *registry) {
  memset(registry, 0, sizeof(*registry));
}

int aldes_template_register(aldes_template_registry_t *registry, const aldes_write_template_t *tmpl) {
  if (registry == NULL || tmpl == NULL || tmpl->name == NULL || tmpl->bytes == NULL || tmpl->length == 0) return -1;
  for (size_t i = 0; i < registry->count; i++) {
    if (strcmp(registry->templates[i].name, tmpl->name) == 0) {
      registry->templates[i] = *tmpl;
      return (int) i;
    }
  }
  if (registry->count >= ALDES_VALUE_MAX_TEMPLATES) return -1;
  registry->templates[registry->count] = *tmpl;
  return (int) registry->count++;
}

const aldes_write_template_t *aldes_template_find(const aldes_template_registry_t *registry, const char *name) {
  if (registry == NULL || name == NULL) return NULL;
  for (size_t i = 0; i < registry->count; i++) {
    if (strcmp(registry->templates[i].name, name) == 0) return &registry->templates[i];
  }
  return NULL;
}

bool aldes_template_seal(const aldes_write_template_t *tmpl, uint8_t *frame, uint16_t len) {
  if (tmpl == NULL || frame == NULL || len != tmpl->length || len == 0) return false;
  if (tmpl->delimiter != 0 && len >= 2 && frame[len - 2] != tmpl->delimiter) return false;

  const uint16_t off = tmpl->checksum_offset ? tmpl->checksum_offset : (uint16_t) (len - 1);
  if (off >= len) return false;
  if (tmpl->checksum == ALDES_CHECKSUM_SUM8_ZERO) {
    uint8_t sum = 0;
    for (uint16_t i = 0; i < len; i++) {
      if (i != off) sum = (uint8_t) (sum + frame[i]);
    }
    frame[off] = (uint8_t) ((0u - sum) & 0xFFu);
  }
  return true;
}
