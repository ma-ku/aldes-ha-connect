// AldesConnect Box clone — byte-exact USB descriptors.
//
// Byte source: public HACF-#505 capture (January 1, 2026), reproduced in
// FABLE_FRESH_USB_REVIEW.md. The tables below are copied verbatim from that
// capture — do not "clean them up" and do not regenerate them with the
// TUD_CDC_DESCRIPTOR macros: the TinyUSB macro inserts an IAD and a device
// class 0xEF, which the real ConnectBox does not do.
//
// The only difference from the Pico firmware is the transport, never the bytes:
//  - esp_tinyusb 2.2.1 takes `device` as a pointer to `const tusb_desc_device_t`
//    and forwards it to tud_descriptor_device_cb(). The byte-exact table is
//    therefore mirrored as a C structure (same values, same little-endian
//    layout); the host test compares both serializations.
//  - The S31 is HS-only; the HS configuration is literally the same 64/8-byte
//    table (no 512-byte bump as in the Espressif default).


#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "aldes_desc.h"

static const char *const TAG = "aldes_cb";

uint32_t aldes_desc_count_device;
uint32_t aldes_desc_count_config;
uint32_t aldes_desc_count_string;
uint32_t aldes_desc_count_vendor;

void aldes_log_printf(const char *fmt, ...) {
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  // Original format of each line: "[%8lu] " = boot time in milliseconds.
  ESP_LOGI(TAG, "[%8llu] %s", (unsigned long long) esp_log_timestamp(), line);
}

// 12 01 00 02 02 02 00 40 83 04 40 57 00 02 01 02 03 01
static uint8_t const desc_device_bytes[18] = {
    0x12,       // bLength
    0x01,       // bDescriptorType = DEVICE
    0x00, 0x02, // bcdUSB 2.00
    0x02,       // bDeviceClass    = CDC
    0x02,       // bDeviceSubClass = ACM
    0x00,       // bDeviceProtocol
    0x40,       // bMaxPacketSize0 = 64
    0x83, 0x04, // idVendor  0x0483 STMicroelectronics
    0x40, 0x57, // idProduct 0x5740 STM32 Virtual ComPort
    0x00, 0x02, // bcdDevice 2.00
    0x01,       // iManufacturer
    0x02,       // iProduct
    0x03,       // iSerialNumber
    0x01        // bNumConfigurations
};

// Structure mirror of the table: the little-endian fields decode to
// 0x0200 / 0x0200 / 0x0483 / 0x5740 and serialize back to the bytes above
// (verified by aldes_test_run, test "descriptors").
static tusb_desc_device_t const desc_device = {
    .bLength = 18,
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0x02,
    .bDeviceSubClass = 0x02,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = 64,
    .idVendor = 0x0483,
    .idProduct = 0x5740,
    .bcdDevice = 0x0200,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

// 67 bytes, no IAD, self-powered 0xC0, 100 mA
static uint8_t const desc_configuration[67] = {
    // Configuration, 2 interfaces, total 0x0043 = 67
    0x09, 0x02, 0x43, 0x00, 0x02, 0x01, 0x00, 0xC0, 0x32,
    // Interface 0: CDC control, 1 EP, class 02 / sub 02 / proto 01
    0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x02, 0x01, 0x00,
    // CDC header, bcdCDC 1.10
    0x05, 0x24, 0x00, 0x10, 0x01,
    // CDC call management, capabilities 0x00, data interface 1
    0x05, 0x24, 0x01, 0x00, 0x01,
    // CDC ACM, capabilities 0x02
    0x04, 0x24, 0x02, 0x02,
    // CDC union, master 0, slave 1
    0x05, 0x24, 0x06, 0x00, 0x01,
    // EP 0x82 IN interrupt, 8 bytes, bInterval 0x10
    0x07, 0x05, 0x82, 0x03, 0x08, 0x00, 0x10,
    // Interface 1: CDC data, 2 EP, class 0x0A
    0x09, 0x04, 0x01, 0x00, 0x02, 0x0A, 0x00, 0x00, 0x00,
    // EP 0x01 OUT bulk 64
    0x07, 0x05, 0x01, 0x02, 0x40, 0x00, 0x00,
    // EP 0x81 IN bulk 64
    0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00};

// Device qualifier (10 bytes, USB 2.0 §9.6.2): a high-speed-capable device
// must answer it. The ConnectBox (full-speed-only STM32 CDC) does not provide
// it on the FS bus — on the S31's HS bus the host always asks for it. Class
// fields and bMaxPacketSize0 follow the device descriptor.
static tusb_desc_device_qualifier_t const desc_qualifier = {
    .bLength = 10,
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0x02,
    .bDeviceSubClass = 0x02,
    .bDeviceProtocol = 0x00,
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 0x01,
    .bReserved = 0x00,
};

// Host test only: serialize the qualifier as it is sent over EP0.
static void qualifier_bytes(uint8_t *out) {
  const tusb_desc_device_qualifier_t *q = &desc_qualifier;
  out[0] = q->bLength;
  out[1] = q->bDescriptorType;
  out[2] = (uint8_t) (q->bcdUSB & 0xFF);
  out[3] = (uint8_t) (q->bcdUSB >> 8);
  out[4] = q->bDeviceClass;
  out[5] = q->bDeviceSubClass;
  out[6] = q->bDeviceProtocol;
  out[7] = q->bMaxPacketSize0;
  out[8] = q->bNumConfigurations;
  out[9] = q->bReserved;
}

static char const *const string_desc_arr[] = {
    NULL,                    // 0: langid, treated separately
    "STMicroelectronics",    // 1: iManufacturer
    "STM32 Virtual ComPort", // 2: iProduct
    "00000000001A",          // 3: iSerialNumber
};

#define ALDES_STRING_COUNT (sizeof(string_desc_arr) / sizeof(string_desc_arr[0]))

// esp_tinyusb and TinyUSB 0.21 read string[0] as a pointer to
// {LANGID_LO, LANGID_HI} and copy the two bytes verbatim; 0x0409 = English
// (United States), as on the ConnectBox.
static const char langid_desc[2] = {(char) 0x09, (char) 0x04};

static char const *const tinyusb_string_desc_arr[] = {
    langid_desc,
    string_desc_arr[1],
    string_desc_arr[2],
    string_desc_arr[3],
};

#define ALDES_TINYUSB_STRING_COUNT (sizeof(tinyusb_string_desc_arr) / sizeof(tinyusb_string_desc_arr[0]))

static uint16_t _desc_str[32];

uint16_t const *aldes_desc_string_cb(uint8_t index, uint16_t langid) {
  uint8_t chr_count;

  aldes_desc_count_string++;
  aldes_log_printf("ENUM GET_DESCRIPTOR string index=%u langid=0x%04X", index, langid);

  if (index == 0) {
    _desc_str[1] = 0x0409; // English (United States)
    chr_count = 1;
  } 
  else {
    if (index >= ALDES_STRING_COUNT) {
      return NULL;
    }

    char const *str = string_desc_arr[index];
    chr_count = (uint8_t) strlen(str);
    if (chr_count > 31) chr_count = 31;

    for (uint8_t i = 0; i < chr_count; i++) {
      _desc_str[1 + i] = (uint16_t) str[i];
    }
  }

  _desc_str[0] = (uint16_t) ((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
  return _desc_str;
}

void aldes_desc_get_tinyusb_config(const tusb_desc_device_t **device, const tusb_desc_device_qualifier_t **qualifier,
                                   const char ***strings, int *string_count) {
  *device = &desc_device;
  *qualifier = &desc_qualifier;
  *strings = (const char **) tinyusb_string_desc_arr;
  *string_count = (int) ALDES_TINYUSB_STRING_COUNT;
}

// Journaling at the enumeration level. esp_tinyusb 2.2.1 provides the device
// and configuration descriptors from its own callback layer, without a hook;
// the only queryable counter there is POST-ENUMERATION (tud_mount_cb() =
// "ENUM SET_CONFIGURATION : device mounted"), the same line as on the Pico.
// GET_DESCRIPTOR device/config is therefore not logged individually in the
// ESPHome variant — the difference is documented in esphome/README.md.
void aldes_desc_note_mount(void) {
  aldes_desc_count_device++;
  aldes_desc_count_config++;
}

// ------------------------------------------------------ Debug/test hooks
const uint8_t *aldes_desc_device_bytes(size_t *len) {
  *len = sizeof(desc_device_bytes);
  return desc_device_bytes;
}

size_t aldes_desc_configuration_len(void) { return sizeof(desc_configuration); }

uint8_t const *aldes_desc_configuration(void) { return desc_configuration; }

uint8_t const *aldes_desc_hs_configuration(void) { return desc_configuration; }

uint8_t const *aldes_desc_fs_configuration(void) { return desc_configuration; }

size_t aldes_desc_qualifier_len(void) { return 10; }

uint8_t const *aldes_desc_qualifier(void) {
  static uint8_t serialized[10];
  qualifier_bytes(serialized);
  return serialized;
}

// Serializes the structure as TinyUSB sends it over EP0 (18 bytes,
// little-endian), so the host test can compare both forms.
void aldes_desc_device_struct_bytes(uint8_t *out) {
  const tusb_desc_device_t *d = &desc_device;
  out[0] = d->bLength;
  out[1] = d->bDescriptorType;
  out[2] = (uint8_t) (d->bcdUSB & 0xFF);
  out[3] = (uint8_t) (d->bcdUSB >> 8);
  out[4] = d->bDeviceClass;
  out[5] = d->bDeviceSubClass;
  out[6] = d->bDeviceProtocol;
  out[7] = d->bMaxPacketSize0;
  out[8] = (uint8_t) (d->idVendor & 0xFF);
  out[9] = (uint8_t) (d->idVendor >> 8);
  out[10] = (uint8_t) (d->idProduct & 0xFF);
  out[11] = (uint8_t) (d->idProduct >> 8);
  out[12] = (uint8_t) (d->bcdDevice & 0xFF);
  out[13] = (uint8_t) (d->bcdDevice >> 8);
  out[14] = d->iManufacturer;
  out[15] = d->iProduct;
  out[16] = d->iSerialNumber;
  out[17] = d->bNumConfigurations;
}

const char *const *aldes_desc_strings(size_t *count) {
  *count = ALDES_STRING_COUNT;
  return string_desc_arr;
}

// esp_tinyusb 2.2.1 owns tud_mount_cb()/tud_umount_cb() itself. Defining our
// own strong symbols would break the link; the descriptor module therefore
// provides these hooks, which the component calls from its esp_tinyusb event
// callback (TINYUSB_EVENT_ATTACHED/DETACHED).
void aldes_desc_mount_event(void) {
  aldes_desc_note_mount();
  aldes_log_printf("ENUM SET_CONFIGURATION : device mounted");
}

void aldes_desc_umount_event(void) { aldes_log_printf("ENUM device unmounted"); }

// esp_tinyusb replaces tud_suspend_cb()/tud_resume_cb() only when
// CONFIG_TINYUSB_SUSPEND_CALLBACK/RESUME_CALLBACK is set. We leave the Kconfigs
// off so these strong definitions take effect and we see BUS suspend/resume
// exactly as on the Pico.
void tud_suspend_cb(bool remote_wakeup_en) {
  aldes_log_printf("BUS suspend (remote_wakeup_en=%d)", remote_wakeup_en ? 1 : 0);
}

void tud_resume_cb(void) { aldes_log_printf("BUS resume"); }

// In June, no vendor requests had been seen — but the instrumentation at the
// time could not see them either. Here we log them before stalling them.
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  (void) rhport;
  if (stage == CONTROL_STAGE_SETUP) {
    aldes_desc_count_vendor++;
    aldes_log_printf(
        "CTRL VENDOR bmRequestType=0x%02X bRequest=0x%02X wValue=0x%04X wIndex=0x%04X wLength=%u "
        "-> stall",
        request->bmRequestType, request->bRequest, request->wValue, request->wIndex, request->wLength);
  }
  return false;
}
