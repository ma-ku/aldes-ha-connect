/* AldesConnect Box clone — USB descriptors (port of the Pico firmware).
 *
 * This header is the only interface between the descriptor module and the rest
 * of the component. The bytes themselves live in aldes_desc.c and are copied
 * there verbatim from the public capture.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tusb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Counters as on the Pico (there, from the netlog perspective, "ENUM
 * GET_DESCRIPTOR ..."). esp_tinyusb 2.2.1 provides device/configuration
 * descriptors from its own callback layer without a hook; we count the events
 * that exist: mount, string descriptors, vendor requests. */
extern uint32_t aldes_desc_count_device;
extern uint32_t aldes_desc_count_config;
extern uint32_t aldes_desc_count_string;
extern uint32_t aldes_desc_count_vendor;

/* Central log function of the component — the same line formats as on the
 * Pico ("[%8lu] ..."), but through the ESPHome logger instead of the TCP ring. */
void aldes_log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Raw tables (reference and host-test basis). */
uint8_t const *aldes_desc_device_bytes(size_t *len);
void aldes_desc_device_struct_bytes(uint8_t *out /* 18 bytes */);
size_t aldes_desc_configuration_len(void);
uint8_t const *aldes_desc_configuration(void);
uint8_t const *aldes_desc_hs_configuration(void);
uint8_t const *aldes_desc_fs_configuration(void);
size_t aldes_desc_qualifier_len(void);
uint8_t const *aldes_desc_qualifier(void);
const char *const *aldes_desc_strings(size_t *count);

/* Filled esp_tinyusb descriptor configuration (device, qualifier, strings,
 * full_speed_config, high_speed_config). The buffers are static, and the
 * pointers remain valid for the lifetime of the stack. */
void aldes_desc_get_tinyusb_config(const tusb_desc_device_t **device, const tusb_desc_device_qualifier_t **qualifier,
                                   const char ***strings, int *string_count);

/* String descriptor in Pico format (including the line "ENUM GET_DESCRIPTOR
 * string index=…"). The stack uses the esp_tinyusb variant; this callback is
 * for the host test and is ready if a later esp_tinyusb offers a hook. */
uint16_t const *aldes_desc_string_cb(uint8_t index, uint16_t langid);

/* Called by tud_mount_cb(): counts mounts and writes the Pico line
 * "ENUM SET_CONFIGURATION : device mounted". */
void aldes_desc_note_mount(void);

/* ------------------------------------------------------------------ events */
/* These callbacks are provided by the component itself (strong symbols):
 *  - tud_mount_cb / tud_umount_cb belong to esp_tinyusb 2.2.1 (strong symbols).
 *    aldes_desc_mount_event()/aldes_desc_umount_event() write the same lines
 *    and are called from the component's esp_tinyusb event callback
 *    (TINYUSB_EVENT_ATTACHED/DETACHED).
 *  - tud_suspend_cb / tud_resume_cb: weak in TinyUSB, strong here while
 *    CONFIG_TINYUSB_SUSPEND_CALLBACK/RESUME_CALLBACK stay off.
 *  - tud_vendor_control_xfer_cb: log vendor requests and stall them. */
void aldes_desc_mount_event(void);
void aldes_desc_umount_event(void);

#ifdef __cplusplus
}
#endif
