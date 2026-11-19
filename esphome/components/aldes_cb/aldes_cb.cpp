/* AldesConnect Box clone — class driver, framer, decoding, and send/release
 * logic.
 *
 * Port of firmware/src/cb_cdc_driver.c. Deliberate differences, all justified
 * by the transport (ESP32-S31 = high-speed DWC2 instead of full-speed Sie805):
 *
 *  1. No built-in CDC driver (CFG_TUD_CDC=0); this driver is installed through
 *     usbd_app_driver_get_cb() so that GET_LINE_CODING is answered with 00 x7
 *     and EVERY control request is logged.
 *  2. On HS, a 64-byte EP no longer delivers a bulk OUT packet as a "short
 *     packet"; the framer closes only on the next transfer or after
 *     INACTIVITY_MS of silence. The text "FRAME truncated" remains.
 *  3. Because of DMA mode, the RX buffer is USB RAM; there is therefore a short
 *     window between reading the EP and re-arming it. The rx_rearm_failed
 *     counter (Pico 0) remains visible if it ever triggers.
 */

#include "aldes_cb.h"

#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "tinyusb.h"
#include "tusb.h"

#include "device/usbd_pvt.h"

#include "aldes_desc.h"

/* The CDC constants come from TinyUSB's class/cdc/cdc.h, which is not included
 * when CFG_TUD_CDC=0. Values from USB CDC 1.2 / PSTN 1.2 — the same ones the
 * box shows on the wire. */

#ifndef CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL
  #define CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL 0x02
#endif
#ifndef CDC_REQUEST_SET_LINE_CODING
  #define CDC_REQUEST_SET_LINE_CODING 0x20
#endif
#ifndef CDC_REQUEST_GET_LINE_CODING
  #define CDC_REQUEST_GET_LINE_CODING 0x21
#endif
#ifndef CDC_REQUEST_SET_CONTROL_LINE_STATE
  #define CDC_REQUEST_SET_CONTROL_LINE_STATE 0x22
#endif
#ifndef CDC_REQUEST_SEND_BREAK
  #define CDC_REQUEST_SEND_BREAK 0x23
#endif

#ifdef USE_API
  #include "esphome/components/api/api_server.h"
#endif
#ifdef USE_API_USER_DEFINED_ACTIONS
  #include "esphome/components/api/custom_api_device.h"
#endif

namespace esphome::aldes_cb {

std::string format_epoch_datetime(float epoch) {
  if (std::isnan(epoch) || epoch <= 0.0f) return {};
  const time_t seconds = (time_t) epoch;
  struct tm tm;
  if (gmtime_r(&seconds, &tm) == nullptr) return {};
  char buf[64];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec);
  return std::string(buf);
}

extern "C" esp_err_t aldes_usb_install(void);
extern "C" esp_err_t aldes_usb_uninstall(void);
extern "C" const char *aldes_variant_name(void);

/* TinyUSB 0.21 (Espressif fork) knows the ISR parameter; calls from the PM
 * callback run in the TinyUSB task, not in the interrupt. */
constexpr bool IS_ISR = false;

namespace {

  static const char *const TAG = "aldes_cb";

  /* cb_tx.h: 90 s until the single attempt is aborted. */
  constexpr uint32_t CB_TX_TIMEOUT_MS = ALDES_TX_TIMEOUT_MS;
  constexpr uint32_t TX_MAX = ALDES_TX_MAX;

  /* Silence between two OUT transfers; afterwards an open partial frame is
   * considered aborted. The PAC sends continuously; 20 ms is far above one SOF
   * (1 ms) and far below the report cadence (~20 s). */
  constexpr uint32_t INACTIVITY_MS = 20;
  constexpr size_t FRAME_MAX = 300;

  /* Variable from the first Pico experiment series: response to
  * GET_LINE_CODING.
  *   1 -> 00 00 00 00 00 00 00  (what the real ConnectBox returns)
  *   0 -> 00 C2 01 00 00 00 08  (115200 8N1, TinyUSB default = control branch) */
  #ifndef CB_LINE_CODING_ZERO
    #define CB_LINE_CODING_ZERO 1
  #endif

  #if CB_LINE_CODING_ZERO
    uint8_t s_line_coding[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const char *const s_variant = "B (GET_LINE_CODING = 00 x7, like the real CB)";
  #else
    uint8_t s_line_coding[7] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08};
    const char *const s_variant = "A (GET_LINE_CODING = 115200 8N1, TinyUSB reference)";
  #endif

  uint8_t s_set_lc_buf[8];

  uint8_t s_ep_out = 0;
  uint8_t s_ep_in = 0;
  uint8_t s_ep_notif = 0;

  /* DMA-capable buffer: in HS/DMA mode the destination must be in USB RAM. */
  CFG_TUSB_MEM_SECTION uint8_t s_out_buf[64] CFG_TUSB_MEM_ALIGN;

  /* Filled only by the main loop (tx_start), never from TCP/IRQ callbacks. */
  CFG_TUSB_MEM_SECTION uint8_t tx_buf[TX_MAX] CFG_TUSB_MEM_ALIGN;

  bool tx_busy = false;
  bool tx_zlp = false;
  uint32_t tx_started = 0;
  uint32_t tx_id = 0;
  uint16_t tx_len = 0;
  const char *tx_state = "IDLE";

  /* Diagnostics: counters and log lines only — no endpoint writes. */
  uint32_t lc_diag_queued = 0, lc_diag_failed = 0, lc_diag_data = 0, lc_diag_ack = 0, lc_diag_report_ms = 0;
  uint32_t diag_loops = 0, diag_usb_max_us = 0, diag_control_max_us = 0;
  uint32_t diag_last_report = 0, diag_last_loop = 0, diag_loop_gap_max_us = 0;

  /* Counters — periodically published in the STATUS line (main.c). */
  uint32_t cb_n_get_line_coding = 0;
  uint32_t cb_n_set_line_coding = 0;
  uint32_t cb_n_set_control_line_state = 0;
  uint32_t cb_n_send_break = 0;
  uint32_t cb_n_ctrl_other = 0;
  uint32_t cb_n_out_xfer = 0;
  uint32_t cb_n_out_bytes = 0;
  uint32_t cb_n_out_errors = 0;
  uint32_t cb_n_out_zlp = 0;
  uint32_t cb_n_out_rearm_failed = 0;
  uint32_t cb_n_frames = 0;
  uint32_t cb_n_frames_phase = 0; /* valid 0x22: phase change observed       */
  uint32_t cb_n_frames_live = 0;  /* valid 0x21 with live values             */
  uint32_t cb_n_frames_bad = 0;   /* invalid checksum or framing             */
  uint32_t cb_n_truncated = 0;

/* ---------------------------------------------------------------- State */

/* Everything shared by the TinyUSB task and the main loop lives here (the name
 * `Internals` is a friend of AldesCB). It is protected by the recursive mutex. */
struct Shared {
  Shared() { aldes_frame_store_init(&frames); }

  SemaphoreHandle_t lock{nullptr};
  AldesCB *owner{nullptr};

  /* Release/lockout (main loop, mutex) */
  aldes_gate_t gate{};
  bool have_done = false;
  uint32_t last_done_ms = 0;

  /* Receive side (TinyUSB task -> main loop) */
  aldes_frame_store_t frames{};
  uint32_t frame_generation = 0;
  std::string frame_line;
  bool frame_event_pending = false;
  std::string frame_event;

  /* Framer timestamp for the HS inactivity rule */
  uint32_t last_rx_ms = 0;
};

struct Internals : Shared {};

Internals s_shared;

inline void lock() {
  if (s_shared.lock != nullptr) xSemaphoreTakeRecursive(s_shared.lock, portMAX_DELAY);
}
inline void unlock() {
  if (s_shared.lock != nullptr) xSemaphoreGiveRecursive(s_shared.lock);
}

uint32_t now_ms() { return (uint32_t) (esp_timer_get_time() / 1000); }

void log_context(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_context(const char *fmt, ...) {
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  aldes_log_printf("%s", line);
  if (s_shared.owner != nullptr) s_shared.owner->log_sink()->publish_state(std::string(line));
}

/* Pico format of raw hex lines: prefix + " +NNN:" + 32 bytes per line. */
void log_hex(const char *prefix, const uint8_t *data, uint32_t len) {
  char line[480];
  uint32_t i = 0;
  while (i < len) {
    uint32_t chunk = len - i;
    if (chunk > 32) chunk = 32;
    int n = snprintf(line, sizeof(line), "%s +%03lu:", prefix, (unsigned long) i);
    for (uint32_t j = 0; j < chunk && n > 0 && (uint32_t) n < sizeof(line) - 4; j++) {
      n += snprintf(line + n, sizeof(line) - (uint32_t) n, " %02X", data[i + j]);
    }
    log_context("%s", line);
    i += chunk;
  }
}

void tx_diag(const char *event) {
  log_context(
      "TXDIAG %s id=%lu ep=%u pending=%u age_ms=%lu buf=%08lx loops=%lu usb_max_us=%lu ctl_max_us=%lu gap_max_us=%lu",
      event, (unsigned long) tx_id, s_ep_in, tx_busy ? 1u : 0u, (unsigned long) (now_ms() - tx_started), 0ul,
      (unsigned long) diag_loops, (unsigned long) diag_usb_max_us, (unsigned long) diag_control_max_us,
      (unsigned long) diag_loop_gap_max_us);
}

// Framing: FA FD [LEN] FF [opcode] ... FE [sum], LEN = total length
// (0x29=41 for Hello, 0x70=112, 0xAF=175). */

uint8_t s_frame[FRAME_MAX];
uint16_t s_frame_idx = 0;
uint16_t s_frame_len = 0;
uint8_t s_frame_state = 0;

void frame_reset() {
  s_frame_idx = 0;
  s_frame_len = 0;
  s_frame_state = 0;
}

/* Checksum. The folder named a CRC-8 DARC (init 0xB8, reflected 0x9C, xor
 * 0xFF over frame[4:-1]); it matches the 41-byte Hello but produces 0xDA
 * instead of 0x17 on the public 112-byte frame. The 8-bit sum matches both:
 * the last byte is the two's complement of the sum of the preceding bytes, so
 * sum(frame) == 0 mod 256. Both are logged per frame so every run decides the
 * question for free. */
uint8_t crc8_darc(const uint8_t *d, uint16_t n) {
  uint8_t crc = 0xB8;
  for (uint16_t i = 0; i < n; i++) {
    crc ^= d[i];
    for (uint8_t b = 0; b < 8; b++) crc = (crc & 1) ? (uint8_t) ((crc >> 1) ^ 0x9C) : (uint8_t) (crc >> 1);
  }
  return crc ^ 0xFF;
}

void frame_emit() {
  const uint8_t opcode = (s_frame_len >= 5) ? s_frame[4] : 0xFF;

  uint8_t sum = 0;
  for (uint16_t i = 0; i < s_frame_len; i++) sum = (uint8_t) (sum + s_frame[i]);
  const bool sum_ok = (sum == 0);
  const bool framing_ok = (s_frame[3] == 0xFF) && (s_frame[s_frame_len - 2] == 0xFE);
  const uint8_t crc = crc8_darc(&s_frame[4], (uint16_t) (s_frame_len - 5));
  const bool crc_ok = (crc == s_frame[s_frame_len - 1]);
  const bool valid = sum_ok && framing_ok;

  /* Two separate oracles, not one.
   *
   * The public 112-byte 0x22, read as LE16, yields 16.00 / 24.00 / 22.00 /
   * 31.00 degrees and then timings and thresholds: those are SETPOINT LIMITS,
   * not measurements. A 0x22 therefore proves a phase change, not a live
   * display.
   *
   * The live values are in 0x21: setpoints K1-K4 at D0 07 and measurements
   * BD 07 D0 07 E9 07 46 08, i.e. LE16 between 1000 and 3500 (10.00 to
   * 35.00 degrees).
   *
   * The zero header of the public T.ONE is NOT required: the versioned status
   * subrecord FF 21 25 81 08 lives in a 0x25 and never arrives here as its own
   * frame; requiring it protected against nothing and corrupted a real 0x21 in
   * the versioned dialect. The header is logged, not filtered. */
  const bool phase = valid && (opcode == 0x22);

  bool live = false;
  uint8_t plausibles = 0;
  if (valid && opcode == 0x21 && s_frame_len >= 24) {
    for (uint16_t i = 5; i + 1 < (uint16_t) (s_frame_len - 2); i += 2) {
      const uint16_t v = (uint16_t) (s_frame[i] | (s_frame[i + 1] << 8));
      if (v >= 1000 && v <= 3500) plausibles++;
    }
    live = (plausibles >= 4);
  }

  cb_n_frames++;
  if (!valid) cb_n_frames_bad++;
  if (phase) cb_n_frames_phase++;
  if (live) cb_n_frames_live++;

  char line[400];
  snprintf(line, sizeof(line), "FRAME #%lu opcode=0x%02X len=%u sum=%s framing=%s crc8darc=0x%02X(%s)%s%s",
           (unsigned long) cb_n_frames, opcode, s_frame_len, sum_ok ? "OK" : "KO", framing_ok ? "OK" : "KO", crc,
           crc_ok ? "OK" : "KO", phase ? "  <<<< 0x22 : PHASE CHANGE >>>>" : "",
           live ? "  <<<< 0x21 : LIVE VALUES >>>>" : "");
  log_context("%s", line);
  if (opcode == 0x21 && s_frame_len >= 9) {
    log_context("      header after FF 21: %02X %02X %02X %02X, LE16 in 1000-3500: %u", s_frame[5], s_frame[6],
                s_frame[7], s_frame[8], plausibles);
  }
  log_hex("      ", s_frame, s_frame_len);

  /* Home Assistant event: the same line with raw bytes so that analysis in HA
   * remains possible without USB access (replacement for the Pico raw log).
   * Only the newest frame is ever available. */
  {
    std::string event = "{\"line\":\"";
    event += line;
    event += "\",\"opcode\":\"";
    char op[8];
    snprintf(op, sizeof(op), "0x%02X", opcode);
    event += op;
    event += "\",\"hex\":\"";
    for (uint16_t i = 0; i < s_frame_len; i++) {
      char b[3];
      snprintf(b, sizeof(b), "%02X", s_frame[i]);
      event += b;
    }
    event += "\"}";
    lock();
    s_shared.frame_line = line;
    s_shared.frame_event = std::move(event);
    s_shared.frame_event_pending = true;
    unlock();
  }

  /* Store the raw frame for the value registry. */
  if (valid) {
    const aldes_header_t header = (s_frame[0] == 0xFA) ? ALDES_HEADER_FAFD : ALDES_HEADER_FFFD;
    lock();
    if (aldes_frame_store_put(&s_shared.frames, header, s_frame, s_frame_len, now_ms())) {
      s_shared.frame_generation++;
    }
    unlock();
  }
  frame_reset();
}

void frame_feed(const uint8_t *data, uint32_t len) {
  for (uint32_t i = 0; i < len; i++) {
    const uint8_t b = data[i];
    switch (s_frame_state) {
      case 0:
        if (b == 0xFA || b == 0xFF) {
          s_frame[0] = b;
          s_frame_idx = 1;
          s_frame_state = 1;
        }
        break;
      case 1:
        if (b == 0xFD) {
          s_frame[1] = b;
          s_frame_idx = 2;
          s_frame_state = 2;
        } else {
          frame_reset();
          if (b == 0xFA || b == 0xFF) { /* resync on a new header */
            s_frame[0] = b;
            s_frame_idx = 1;
            s_frame_state = 1;
          }
        }
        break;
      case 2:
        s_frame[2] = b;
        s_frame_len = b;
        s_frame_idx = 3;
        if (s_frame_len < 6 || s_frame_len > FRAME_MAX) {
          log_context("FRAME invalid length 0x%02X, resync", b);
          frame_reset();
        } else {
          s_frame_state = 3;
        }
        break;
      case 3:
        s_frame[s_frame_idx++] = b;
        if (s_frame_idx >= s_frame_len) frame_emit();
        break;
      default:
        frame_reset();
        break;
    }
  }
}

void frame_flush_inactivity() {
  if (s_frame_state == 0) return;
  cb_n_truncated++;
  log_context("FRAME truncated (silence of %u ms at %u/%u bytes) -> resync", (unsigned) INACTIVITY_MS, s_frame_idx,
              s_frame_len);
  frame_reset();
}

/* -------------------------------------------------- Sending (main loop) */

bool tx_start(const uint8_t *data, uint16_t len, uint32_t id) {
  if (!len || len > TX_MAX || tx_busy || !tud_inited() || !tud_mounted() || !s_ep_in) return false;
  if (!usbd_edpt_claim(0, s_ep_in)) {
    tx_diag("CLAIM_FAILED");
    return false;
  }
  memcpy(tx_buf, data, len);
  tx_len = len;
  tx_id = id;
  tx_zlp = false;
  tx_busy = true;
  tx_started = now_ms();
  tx_state = "PENDING";
  log_context("TX id=%lu SUBMIT len=%u (not proof of PAC action)", (unsigned long) id, len);
  log_hex("TX raw", tx_buf, len);
  tx_diag("BEFORE_ARM");
  if (!usbd_edpt_xfer(0, s_ep_in, tx_buf, len, IS_ISR)) {
    usbd_edpt_release(0, s_ep_in);
    tx_busy = false;
    tx_state = "SUBMIT_FAILED";
    tx_diag("ARM_FAILED");
    return false;
  }
  tx_diag("ARM_ACCEPTED");
  return true;
}

/* Called on timeout and on STOP: fully uninstalling the controller removes
 * pending DPRAM packets. Until an explicit USBON the device remains detached —
 * the aborted request is never retried. */
void tx_cancel(const char *why) {
  if (!tx_busy) return;
  aldes_usb_uninstall();
  tx_busy = false;
  tx_state = "ABORTED_USB_OFF";
  lock();
  aldes_gate_disarm(&s_shared.gate);
  unlock();
  log_context("TX id=%lu ABORTED_USB_OFF; partial delivery possible; no retry (%s)", (unsigned long) tx_id, why);
}

void tx_service() {
  if (tx_busy && (uint32_t) (now_ms() - tx_started) >= CB_TX_TIMEOUT_MS) tx_cancel("delai 90 s");
}

/* ------------------------------------------------------ class driver */

void cb_init() {
  s_ep_out = s_ep_in = s_ep_notif = 0;
  frame_reset();
}

bool cb_deinit() { return true; }

void cb_reset(uint8_t rhport) {
  if (tx_busy) {
    tx_busy = false;
    tx_state = "RESET_DELIVERY_UNKNOWN";
  }
  lock();
  aldes_gate_disarm(&s_shared.gate);
  unlock();
  (void) rhport;
  s_ep_out = s_ep_in = s_ep_notif = 0;
  frame_reset();
  log_context("USB bus reset");
}

/* usbd calls open() per interface. Without an IAD and with CFG_TUD_CDC=0 the
 * association (assoc_itf_count=2) is disabled; if we consumed both interfaces
 * at once, itf2drv[1] would remain unset and every request to interface 1
 * would go into a silent STALL — with no log. So handle each interface. */
uint16_t cb_open(uint8_t rhport, tusb_desc_interface_t const *itf_desc, uint16_t max_len) {
  uint8_t const *p_desc = (uint8_t const *) itf_desc;

  if (TUSB_CLASS_CDC_DATA == itf_desc->bInterfaceClass) {
    uint16_t drv_len = tu_desc_len(p_desc);
    p_desc = tu_desc_next(p_desc);
    TU_ASSERT(usbd_open_edpt_pair(rhport, p_desc, 2, TUSB_XFER_BULK, &s_ep_out, &s_ep_in), 0);
    drv_len = (uint16_t) (drv_len + 2 * sizeof(tusb_desc_endpoint_t));
    TU_VERIFY(drv_len <= max_len, 0);
    log_context("OPEN itf data : out=0x%02X in=0x%02X (drv_len=%u)", s_ep_out, s_ep_in, drv_len);
    /* Receive immediately; bulk IN stays silent without an explicit request. */
    if (s_ep_out) {
      TU_ASSERT(usbd_edpt_xfer(rhport, s_ep_out, s_out_buf, sizeof(s_out_buf), IS_ISR), 0);
    }
    return drv_len;
  }

  TU_VERIFY(TUSB_CLASS_CDC == itf_desc->bInterfaceClass &&
                CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL == itf_desc->bInterfaceSubClass,
            0);

  uint16_t drv_len = tu_desc_len(p_desc);
  p_desc = tu_desc_next(p_desc);
  while (TUSB_DESC_CS_INTERFACE == tu_desc_type(p_desc) && drv_len <= max_len) {
    drv_len = (uint16_t) (drv_len + tu_desc_len(p_desc));
    p_desc = tu_desc_next(p_desc);
  }
  if (TUSB_DESC_ENDPOINT == tu_desc_type(p_desc)) {
    tusb_desc_endpoint_t const *ep = (tusb_desc_endpoint_t const *) p_desc;
    TU_ASSERT(usbd_edpt_open(rhport, ep), 0);
    s_ep_notif = ep->bEndpointAddress;
    drv_len = (uint16_t) (drv_len + tu_desc_len(p_desc));
    p_desc = tu_desc_next(p_desc);
  }
  TU_VERIFY(drv_len <= max_len, 0);
  log_context("OPEN itf ctrl : notif=0x%02X (drv_len=%u)", s_ep_notif, drv_len);
  return drv_len;
}

bool cb_control_xfer(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  if (request->bRequest == CDC_REQUEST_GET_LINE_CODING && request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS &&
      stage != CONTROL_STAGE_SETUP) {
    if (stage == CONTROL_STAGE_DATA) lc_diag_data++;
    if (stage == CONTROL_STAGE_ACK) lc_diag_ack++;
    log_context("LCDIAG phase=%u", (unsigned) stage);
  }
  if (stage == CONTROL_STAGE_SETUP) {
    log_context("CTRL bmRequestType=0x%02X bRequest=0x%02X wValue=0x%04X wIndex=0x%04X wLength=%u",
                request->bmRequestType, request->bRequest, request->wValue, request->wIndex, request->wLength);
  }

  /* Class requests only; the standard material (GET/SET_INTERFACE) goes back
   * to usbd, which answers it itself. */
  if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) return false;

  switch (request->bRequest) {
    case CDC_REQUEST_GET_LINE_CODING:
      if (stage == CONTROL_STAGE_SETUP) {
        cb_n_get_line_coding++;
        log_context("  GET_LINE_CODING #%lu -> response %02X %02X %02X %02X %02X %02X %02X",
                    (unsigned long) cb_n_get_line_coding, s_line_coding[0], s_line_coding[1], s_line_coding[2],
                    s_line_coding[3], s_line_coding[4], s_line_coding[5], s_line_coding[6]);
        const bool queued = tud_control_xfer(rhport, request, s_line_coding, 7);
        if (queued) lc_diag_queued++;
        else lc_diag_failed++;
        log_context("LCDIAG queued=%u", (unsigned) queued);
      }
      break;

    case CDC_REQUEST_SET_LINE_CODING:
      if (stage == CONTROL_STAGE_SETUP) {
        cb_n_set_line_coding++;
        tud_control_xfer(rhport, request, s_set_lc_buf, 7);
      } else if (stage == CONTROL_STAGE_DATA) {
        log_context("  SET_LINE_CODING #%lu = %02X %02X %02X %02X %02X %02X %02X",
                    (unsigned long) cb_n_set_line_coding, s_set_lc_buf[0], s_set_lc_buf[1], s_set_lc_buf[2],
                    s_set_lc_buf[3], s_set_lc_buf[4], s_set_lc_buf[5], s_set_lc_buf[6]);
      }
      break;

    case CDC_REQUEST_SET_CONTROL_LINE_STATE:
      if (stage == CONTROL_STAGE_SETUP) {
        cb_n_set_control_line_state++;
        log_context("  SET_CONTROL_LINE_STATE #%lu DTR=%u RTS=%u", (unsigned long) cb_n_set_control_line_state,
                    request->wValue & 1u, (request->wValue >> 1) & 1u);
        tud_control_status(rhport, request);
      }
      break;

    case CDC_REQUEST_SEND_BREAK:
      if (stage == CONTROL_STAGE_SETUP) {
        cb_n_send_break++;
        log_context("  SEND_BREAK #%lu", (unsigned long) cb_n_send_break);
        tud_control_status(rhport, request);
      }
      break;

    default:
      if (stage == CONTROL_STAGE_SETUP) {
        cb_n_ctrl_other++;
        log_context("  unknown class request 0x%02X -> stall", request->bRequest);
      }
      return false;
  }
  return true;
}

bool cb_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  if (ep_addr == s_ep_out) {
    if (result != XFER_RESULT_SUCCESS) {
      cb_n_out_errors++;
      log_context("OUT ERROR result=%u bytes=%lu count=%lu", (unsigned) result, (unsigned long) xferred_bytes,
                  (unsigned long) cb_n_out_errors);
    } else if (!xferred_bytes) {
      cb_n_out_zlp++;
      log_context("OUT ZLP count=%lu", (unsigned long) cb_n_out_zlp);
    }
    if (result == XFER_RESULT_SUCCESS && xferred_bytes) {
      lock();
      s_shared.last_rx_ms = now_ms();
      unlock();
      cb_n_out_xfer++;
      cb_n_out_bytes += xferred_bytes;
      log_context("OUT xfer #%lu, %lu bytes", (unsigned long) cb_n_out_xfer, (unsigned long) xferred_bytes);
      log_hex("   raw", s_out_buf, xferred_bytes);
      frame_feed(s_out_buf, xferred_bytes);
      /* HS: a 64-byte packet is not a "short packet". The remaining frame is
       * closed by frame_flush_inactivity() in the main loop when silence occurs. */
    }
    /* Immediate re-arm: a longer NAK would shift the observed timing (PAC
     * packets would be lost). */
    if (!usbd_edpt_xfer(rhport, s_ep_out, s_out_buf, sizeof(s_out_buf), IS_ISR)) {
      cb_n_out_rearm_failed++;
      log_context("OUT REARM_FAILED count=%lu", (unsigned long) cb_n_out_rearm_failed);
    }
  } else if (ep_addr == s_ep_in) {
    tx_diag("CALLBACK");
    if (tx_busy) {
      if (result != XFER_RESULT_SUCCESS || xferred_bytes != (tx_zlp ? 0u : tx_len)) {
        tx_busy = false;
        tx_state = "TRANSFER_FAILED";
      } else if (!tx_zlp && tx_len % 64u == 0) {
        tx_zlp = true;
        if (!usbd_edpt_xfer(rhport, s_ep_in, NULL, 0, IS_ISR)) {
          tx_busy = false;
          tx_state = "ZLP_FAILED";
        }
      } else {
        tx_busy = false;
        tx_state = "USB_DONE";
      }
      if (!tx_busy) {
        lock();
        s_shared.last_done_ms = now_ms();
        s_shared.have_done = true;
        unlock();
      }
      log_context("TX id=%lu state=%s result=%u bytes=%lu (USB receipt only)", (unsigned long) tx_id, tx_state,
                  (unsigned) result, (unsigned long) xferred_bytes);
    }
  }
  return true;
}

usbd_class_driver_t const s_cb_driver[] = {{
    "CBCLONE", cb_init, cb_deinit, cb_reset, cb_open, cb_control_xfer, cb_xfer_cb, nullptr, nullptr,
}};

/* esp_tinyusb event hooks: mount/unmount extend the Pico log. */
void tinyusb_event(tinyusb_event_t *event, void *arg) {
  (void) arg;
  if (event->id == TINYUSB_EVENT_ATTACHED) {
    aldes_desc_mount_event();
  } else if (event->id == TINYUSB_EVENT_DETACHED) {
    if (tx_busy) {
      tx_busy = false;
      tx_state = "RESET_DELIVERY_UNKNOWN";
    }
    aldes_desc_umount_event();
  }
}

/* One-time installation. After an abort (STOP/timeout/reset) the component
 * calls the same procedure again through USBON; esp_tinyusb requires the
 * previous uninstall for that. */
esp_err_t install_tinyusb() {
  const tusb_desc_device_t *device = nullptr;
  const tusb_desc_device_qualifier_t *qualifier = nullptr;
  const char **strings = nullptr;
  int string_count = 0;
  aldes_desc_get_tinyusb_config(&device, &qualifier, &strings, &string_count);

  tinyusb_config_t config = {};
#if SOC_USB_OTG_PERIPH_NUM > 1
  config.port = TINYUSB_PORT_HIGH_SPEED_0;
#else
  config.port = TINYUSB_PORT_FULL_SPEED_0; /* the only port on the S31 is HS */
#endif
  config.phy = {
      .skip_setup = false,
      .self_powered = true,
      /* Permanently tied to GND, see esphome/README.md: no VBUS GPIO is wired
       * on the CoreBoard; without a configured monitor, however, esp_tinyusb
       * 2.2.1 never reports the high-speed port as attached. A constant LOW is
       * treated as "not unplugged" (interrupt on falling edge only). */
      .vbus_monitor_io = 0,
  };
  config.task = {
      .size = 4096,
      .priority = 5,
      .xCoreID = 1,
  };
  config.descriptor = {
      .device = device,
      .qualifier = qualifier,
      .string = strings,
      .string_count = string_count,
      .full_speed_config = aldes_desc_fs_configuration(),
      .high_speed_config = aldes_desc_hs_configuration(),
  };
  config.event_cb = tinyusb_event;
  config.event_arg = nullptr;

  const esp_err_t err = tinyusb_driver_install(&config);
  aldes_log_printf("USB install port=%d -> %s", (int) config.port, err == ESP_OK ? "OK" : "FAILED");
  return err;
}

}  // namespace

/* ------------------------------------------------------------------ C-API */

extern "C" {

/* Called by TinyUSB at tud_init(): application drivers come BEFORE the
 * built-in ones (TinyUSB 0.21, usbd.c:get_driver). */
usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count) {
  *driver_count = 1;
  return s_cb_driver;
}

const char *aldes_variant_name(void) { return s_variant; }

bool aldes_usb_ready() { return tud_inited() && tud_mounted(); }
bool aldes_usb_initialized() { return tud_inited(); }
bool aldes_usb_mounted() { return tud_mounted(); }
bool aldes_tx_busy() { return tx_busy; }
const char *aldes_tx_state() { return tx_state; }
uint32_t aldes_tx_id() { return tx_id; }

esp_err_t aldes_usb_install() { return install_tinyusb(); }
esp_err_t aldes_usb_uninstall() { return tinyusb_driver_uninstall(); }

void aldes_tx_service() { tx_service(); }

void aldes_frames_flush_inactivity() {
  if (s_frame_state == 0) return;
  uint32_t idle = 0;
  lock();
  idle = now_ms() - s_shared.last_rx_ms;
  unlock();
  if (idle >= INACTIVITY_MS) frame_flush_inactivity();
}

bool aldes_tx_start_public(const uint8_t *data, uint16_t len, uint32_t id) { return tx_start(data, len, id); }

void aldes_diag_loop(uint32_t usb_us, uint32_t control_us) {
  const uint32_t now = now_ms();
  if (diag_last_loop && now - diag_last_loop > diag_loop_gap_max_us) diag_loop_gap_max_us = now - diag_last_loop;
  diag_last_loop = now;
  diag_loops++;
  if (usb_us > diag_usb_max_us) diag_usb_max_us = usb_us;
  if (control_us > diag_control_max_us) diag_control_max_us = control_us;
  if (now - lc_diag_report_ms >= 10000u) {
    lc_diag_report_ms = now;
    log_context("LCDIAG cumulative queued=%lu failed=%lu data=%lu ack=%lu", (unsigned long) lc_diag_queued,
                (unsigned long) lc_diag_failed, (unsigned long) lc_diag_data, (unsigned long) lc_diag_ack);
  }
  if (tx_busy && now - diag_last_report >= 1000u) {
    diag_last_report = now;
    tx_diag("PENDING");
  }
}

/* Test hook: feed the channel without USB (host test; also usable from HA
 * lambdas for diagnostics with known frames — read-only, no sending). */
void aldes_test_feed(const uint8_t *data, uint32_t len) {
  lock();
  s_shared.last_rx_ms = now_ms();
  unlock();
  cb_n_out_xfer++;
  cb_n_out_bytes += len;
  frame_feed(data, len);
}

/* Test hook: get the latest frame for header/opcode/len. */
bool aldes_test_get_frame(aldes_header_t header, uint8_t opcode, uint16_t length, uint8_t *out, uint16_t capacity,
                          uint16_t *len, uint32_t *age_ms) {
  lock();
  const aldes_frame_slot_t *slot = aldes_frame_store_find(&s_shared.frames, header, opcode, length);
  bool ok = slot != nullptr && slot->len <= capacity;
  if (ok) {
    memcpy(out, slot->data, slot->len);
    if (len != nullptr) *len = slot->len;
    if (age_ms != nullptr) *age_ms = now_ms() - slot->received_ms;
  }
  unlock();
  return ok;
}

}  // extern "C"

/* ------------------------------------------------------ AldesCB implementation */

bool AldesCB::is_ready() const { return aldes_usb_ready(); }

/* ------------------------------------------------------------------ Sinks */

void TextSink::flush() {
  if (!pending_ || line_.empty()) return;
  pending_ = false;
  for (auto &cb : callbacks_) cb(line_);
  /* Without a connected text sensor the line remains visible in the Pico log. */
  if (parent_ != nullptr && callbacks_.empty()) parent_->log_line_("%s", line_.c_str());
}

void ValueSink::publish(float value, uint32_t raw, bool valid) {
  const bool same_value = (std::isnan(value_) && std::isnan(value)) || (value_ == value);
  if (has_value_ && valid_ == valid && raw_ == raw && same_value) return;
  value_ = value;
  raw_ = raw;
  valid_ = valid;
  has_value_ = true;
  pending_ = true;
}

#ifdef USE_DATETIME_DATETIME
void ControlDatetime::publish_raw(uint32_t raw) {
  if (raw == 0) {
    year_ = 0;
    month_ = 0;
    day_ = 0;
    hour_ = 0;
    minute_ = 0;
    second_ = 0;
    publish_state();
    return;
  }
  year_ = (uint16_t) (1980 + ((raw >> 25) & 0x7F));
  month_ = (uint8_t) ((raw >> 21) & 0x0F);
  day_ = (uint8_t) ((raw >> 16) & 0x1F);
  hour_ = (uint8_t) ((raw >> 11) & 0x1F);
  minute_ = (uint8_t) ((raw >> 5) & 0x3F);
  second_ = (uint8_t) ((raw & 0x1F) * 2);
  publish_state();
}

void ControlDatetime::control(const datetime::DateTimeCall &call) {
  if (!control_cb_) return;
  auto year = call.get_year();
  auto month = call.get_month();
  auto day = call.get_day();
  auto hour = call.get_hour();
  auto minute = call.get_minute();
  auto second = call.get_second();
  if (!year.has_value() || !month.has_value() || !day.has_value() || !hour.has_value() || !minute.has_value() ||
      !second.has_value())
    return;
  control_cb_(*year, *month, *day, *hour, *minute, *second);
}
#endif

void ValueSink::flush() {
  if (!pending_) return;
  pending_ = false;
  for (auto &cb : callbacks_) cb(value_, raw_, valid_);
}

#ifdef USE_SELECT
void ControlSelect::publish_raw(float raw) {
  if (std::isnan(raw) || raw < 0) {
    this->publish_state(std::string());
    return;
  }
  const uint32_t value = (uint32_t) raw;
  for (size_t i = 0; i < raw_values_.size(); i++) {
    if (raw_values_[i] == value) {
      this->publish_state(this->option_at(i));
      return;
    }
  }
  if (raw_values_.empty() && value < this->size()) {
    this->publish_state(this->option_at(value));
    return;
  }
  this->publish_state(std::string());
}
#endif

/* ------------------------------------------------------------------ USB */

void AldesCB::init_usb() {
  s_shared.owner = this;
  if (s_shared.lock == nullptr) s_shared.lock = xSemaphoreCreateRecursiveMutex();
  if (install_tinyusb() != ESP_OK) this->mark_failed();
}

void AldesCB::install_usb() {
  if (tud_inited()) return;
  if (install_tinyusb() != ESP_OK) ESP_LOGE(TAG, "USBON: Installation fehlgeschlagen");
}

float AldesCB::get_setup_priority() const { return setup_priority::LATE; }

void AldesCB::setup() {
  s_shared.owner = this;
  if (s_shared.lock == nullptr) s_shared.lock = xSemaphoreCreateRecursiveMutex();
  if (log_sink_ == nullptr) log_sink_ = new TextSink(this);

  if (services_enabled_) {
    services_ = new AldesCBServices(this);
    services_->setup();
  }

  /* Set up USB once, like setup() in main.c. */
  this->init_usb();
}

void AldesCB::on_shutdown() {
  /* The TinyUSB task no longer holds an endpoint before the chip restarts. */
  if (tud_inited()) tinyusb_driver_uninstall();
}

void AldesCB::loop() {
  const uint32_t now = now_ms();
  aldes_tx_service();
  aldes_frames_flush_inactivity();
  aldes_diag_loop(0, 0);
  publish_(now);
  service_writes_(now);
  service_time_program_(now);

  if (status_text_ != nullptr && (first_status_ || (uint32_t) (now - last_status_ms_) >= status_period_ms_)) {
    first_status_ = false;
    last_status_ms_ = now;
    status_text_->publish_state(status_line());
  }

  std::string frame_line;
  std::string frame_event;
  bool have_frame = false;
  lock();
  if (s_shared.frame_event_pending) {
    s_shared.frame_event_pending = false;
    frame_line = std::move(s_shared.frame_line);
    frame_event = std::move(s_shared.frame_event);
    have_frame = true;
  }
  unlock();
  if (have_frame) {
    if (frame_text_ != nullptr) frame_text_->publish_state(frame_line);
    /* The event carries line, opcode, and raw hex. The API call itself is in
     * the YAML (on_value lambda on a text_sensor with
     * fire_homeassistant_event), because only the generated API layer knows
     * whether events are enabled. */
    if (frame_event_text_ != nullptr) frame_event_text_->publish_state(frame_event);
  }

  /* Flush all intermediate classes at the end of the pass: sensors may only
   * be published here (main loop). */
  if (log_sink_ != nullptr) log_sink_->flush();
  for (auto &value : values_) {
    for (auto *sink : value.sinks) {
      if (sink != nullptr) sink->flush();
    }
  }
  if (status_text_ != nullptr) status_text_->flush();
  if (frame_text_ != nullptr) frame_text_->flush();
  if (frame_event_text_ != nullptr) frame_event_text_->flush();
  if (vacation_state_text_ != nullptr) vacation_state_text_->flush();
  for (auto *sink : time_program_text_) {
    if (sink != nullptr) sink->flush();
  }
}

void AldesCB::publish_(uint32_t now) {
  lock();
  for (auto &entry : values_) {
    if (!entry.has_read) continue;
    const aldes_frame_slot_t *slot =
        aldes_frame_store_find(&s_shared.frames, entry.read.header, entry.read.opcode, entry.read.length);
    const bool fresh = slot != nullptr && (uint32_t) (now - slot->received_ms) <= report_window_s_ * 1000u;
    float value = ALDES_NAN;
    uint32_t raw = 0;
    bool valid = false;
    if (fresh) aldes_value_decode(&entry.read, slot->data, slot->len, &value, &raw, &valid);
    for (auto *sink : entry.sinks) {
      if (sink != nullptr) sink->publish(value, raw, valid);
    }
  }

  float clock_value = ALDES_NAN;
  float departure_value = ALDES_NAN;
  float return_value = ALDES_NAN;
  uint32_t clock_raw = 0;
  uint32_t departure_raw = 0;
  uint32_t return_raw = 0;
  bool clock_valid = false;
  bool departure_valid = false;
  bool return_valid = false;
  const bool have_clock = read_raw_value_("clock", now, &clock_value, &clock_raw, &clock_valid);
  const bool have_departure =
      read_raw_value_("vacation_departure", now, &departure_value, &departure_raw, &departure_valid);
  const bool have_return = read_raw_value_("vacation_return", now, &return_value, &return_raw, &return_valid);
  if (have_departure && have_return) {
    const bool departure_ok = departure_valid && (departure_raw == 0 || !std::isnan(departure_value));
    const bool return_ok = return_valid && (return_raw == 0 || !std::isnan(return_value));
    const bool clock_ok = have_clock && clock_valid && clock_raw != 0 && !std::isnan(clock_value);
    const aldes_vacation_mode_t mode =
        (!departure_ok || !return_ok) ? ALDES_VACATION_INVALID : aldes_vacation_mode(departure_raw, return_raw);

    const char *state = "invalid";
    switch (mode) {
      case ALDES_VACATION_NONE:
        state = "none";
        break;
      case ALDES_VACATION_ACTIVE:
        state = "vacation";
        break;
      case ALDES_VACATION_HORS_GEL:
        state = "hors_gel";
        break;
      case ALDES_VACATION_INVALID:
      default:
        state = "invalid";
        break;
    }
    const bool vacation_active =
        aldes_vacation_is_active(mode, departure_raw, return_raw, clock_raw, clock_ok);
    const bool freeze_protection = aldes_freeze_protection_is_active(mode, departure_raw, clock_raw, clock_ok);

    if (vacation_state_text_ != nullptr) vacation_state_text_->publish_state_if_changed(state);
#ifdef USE_BINARY_SENSOR
    if (vacation_active_ != nullptr) vacation_active_->publish_state(vacation_active);
    if (freeze_protection_ != nullptr) freeze_protection_->publish_state(freeze_protection);
#endif
  }

  if (has_time_program_) {
    const aldes_frame_slot_t *slot = aldes_frame_store_find(
        &s_shared.frames, time_program_header_, time_program_opcode_, time_program_length_);
    for (uint8_t program = 0; program < ALDES_TIME_PROGRAM_COUNT; program++) {
      if (time_program_text_[program] == nullptr) continue;
      std::string state;
      if (slot != nullptr) {
        char buf[256];
        if (aldes_time_program_format(slot->data, slot->len, program, buf, sizeof(buf))) state = buf;
      }
      time_program_text_[program]->publish_state_if_changed(state);
    }
  }
  unlock();
}

/* ---------------------------------------------------------- Commands */

void AldesCB::log_line_(const char *fmt, ...) {
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  aldes_log_printf("%s", line);
  if (log_sink_ != nullptr) log_sink_->publish_state(std::string(line));
}

std::string AldesCB::status_line() {
  char line[400];
  snprintf(
      line, sizeof(line),
      "STATUS mounted=%d | GET_LC=%lu SET_LC=%lu SET_CLS=%lu BREAK=%lu other=%lu | OUT "
      "xfer=%lu bytes=%lu | frames=%lu of which phase(0x22)=%lu live(0x21)=%lu invalid=%lu truncated=%lu "
      "| lost logs=0 | rx_errors=%lu rx_zlp=%lu rx_rearm_failed=%lu | values=%u pending=%u templates=%u",
      aldes_usb_mounted() ? 1 : 0, (unsigned long) cb_n_get_line_coding, (unsigned long) cb_n_set_line_coding,
      (unsigned long) cb_n_set_control_line_state, (unsigned long) cb_n_send_break, (unsigned long) cb_n_ctrl_other,
      (unsigned long) cb_n_out_xfer, (unsigned long) cb_n_out_bytes, (unsigned long) cb_n_frames,
      (unsigned long) cb_n_frames_phase, (unsigned long) cb_n_frames_live, (unsigned long) cb_n_frames_bad,
      (unsigned long) cb_n_truncated, (unsigned long) cb_n_out_errors, (unsigned long) cb_n_out_zlp,
      (unsigned long) cb_n_out_rearm_failed, (unsigned) values_.size(), (unsigned) pending_writes_.size(),
      (unsigned) templates_.count);
  return std::string(line);
}

bool AldesCB::send_allowed_(std::string *why) {
  const uint32_t now = now_ms();
  if (!aldes_usb_ready()) {
    if (why != nullptr) *why = "USB_NOT_READY";
    return false;
  }
  if (aldes_tx_busy()) {
    if (why != nullptr) *why = "BUSY";
    return false;
  }
  lock();
  const bool have_done = s_shared.have_done;
  const uint32_t last_done = s_shared.last_done_ms;
  unlock();
  if (have_done && aldes_cooldown_remaining(now, last_done) > 0) {
    if (why != nullptr) *why = "COOLDOWN";
    return false;
  }
  return true;
}

bool AldesCB::submit_frame_(const uint8_t *frame, size_t len, const char *action) {
  const uint32_t now = now_ms();
  std::string why;
  if (!send_allowed_(&why)) {
    this->log_line_("SEND %s refused (%s)", action, why.c_str());
    return false;
  }
  uint32_t id = 0;
  lock();
  id = aldes_gate_next_id(&s_shared.gate);
  aldes_gate_arm(&s_shared.gate, now);
  /* Consume the release immediately: exactly one attempt. */
  aldes_gate_take(&s_shared.gate, now, id);
  unlock();
  char hex[ALDES_FRAME_MAX * 2 + 1];
  aldes_hex_encode(frame, (uint16_t) len, hex, sizeof(hex));
  this->log_line_("ACTION %s id=%lu frame=%s", action, (unsigned long) id, hex);
  if (!aldes_tx_start_public(frame, (uint16_t) len, id)) {
    this->log_line_("ACTION %s id=%lu ERR NOT_SUBMITTED ID_CONSUMED", action, (unsigned long) id);
    return false;
  }
  return true;
}

AldesCB::ValueEntry *AldesCB::find_value_(const std::string &name) {
  for (auto &entry : values_) {
    if (entry.name == name) return &entry;
  }
  return nullptr;
}

bool AldesCB::read_raw_value_(const std::string &name, uint32_t now, float *value, uint32_t *raw, bool *valid) {
  for (auto &entry : values_) {
    if (entry.name != name || !entry.has_read) continue;
    const aldes_frame_slot_t *slot =
        aldes_frame_store_find(&s_shared.frames, entry.read.header, entry.read.opcode, entry.read.length);
    if (slot == nullptr || (uint32_t) (now - slot->received_ms) > report_window_s_ * 1000u) return false;
    return aldes_value_decode(&entry.read, slot->data, slot->len, value, raw, valid);
  }
  return false;
}

void AldesCB::register_value(const aldes_value_desc_t &desc) {
  if (desc.name == nullptr) return;
  ValueEntry *entry = find_value_(desc.name);
  if (entry == nullptr) {
    values_.emplace_back();
    entry = &values_.back();
    entry->name = desc.name;
  }
  entry->has_read = desc.has_read;
  if (desc.has_read) {
    entry->read = desc.read;
    lock();
    const int index =
        aldes_frame_store_register(&s_shared.frames, desc.read.header, desc.read.opcode, desc.read.length);
    unlock();
    if (index < 0) this->log_line_("VALUE %s: frame store full", desc.name);
  }
  entry->has_write = desc.has_write;
  if (desc.has_write) entry->write = desc.write;
}

bool AldesCB::add_value_sink(const std::string &name, ValueSink *sink) {
  ValueEntry *entry = find_value_(name);
  if (entry == nullptr) {
    this->log_line_("VALUE %s: unbekannt", name.c_str());
    return false;
  }
  entry->sinks.push_back(sink);
  return true;
}

bool AldesCB::register_write_template(const aldes_write_template_t &tmpl) {
  return aldes_template_register(&templates_, &tmpl) >= 0;
}

void AldesCB::queue_write_(ValueEntry *entry, float value, uint32_t raw, bool raw_mode) {
  const uint32_t now = now_ms();
  for (auto &pending : pending_writes_) {
    if (pending.name == entry->name) {
      pending.value = value;
      pending.raw = raw;
      pending.raw_mode = raw_mode;
      pending.changed_ms = now;
      pending_since_ms_ = now;
      return;
    }
  }
  pending_writes_.push_back({entry->name, value, raw, raw_mode, now});
  pending_since_ms_ = now;
}

bool AldesCB::request_write(const std::string &name, float value) {
  ValueEntry *entry = find_value_(name);
  if (entry == nullptr || !entry->has_write) {
    this->log_line_("WRITE %s: no write field", name.c_str());
    return false;
  }
  if (!aldes_value_validate(&entry->write, value)) {
    this->log_line_("WRITE %s=%.3f: out of range", name.c_str(), value);
    return false;
  }
  queue_write_(entry, value, 0, false);
  return true;
}

bool AldesCB::request_write_raw(const std::string &name, uint32_t raw) {
  ValueEntry *entry = find_value_(name);
  if (entry == nullptr || !entry->has_write) {
    this->log_line_("WRITE %s: no write field", name.c_str());
    return false;
  }
  queue_write_(entry, ALDES_NAN, raw, true);
  return true;
}

void AldesCB::service_writes_(uint32_t now) {
  if (pending_writes_.empty() || !auto_write_) return;
  if ((uint32_t) (now - pending_since_ms_) < write_delay_ms_) return;
  std::string why;
  if (!send_allowed_(&why)) return;
  this->flush_writes_();
}

bool AldesCB::flush_writes_() {
  if (pending_writes_.empty()) return true;
  for (size_t i = 0; i < pending_writes_.size();) {
    const std::string name = pending_writes_[i].name;
    ValueEntry *entry = find_value_(name);
    if (entry == nullptr || !entry->has_write) {
      pending_writes_.erase(pending_writes_.begin() + i);
      continue;
    }
    const uint8_t template_index = entry->write.template_index;
    if (template_index >= templates_.count) {
      this->log_line_("WRITE %s: template %u missing", name.c_str(), (unsigned) template_index);
      pending_writes_.erase(pending_writes_.begin() + i);
      continue;
    }
    const aldes_write_template_t *tmpl = &templates_.templates[template_index];
    if (tmpl->bytes == nullptr || tmpl->length > ALDES_FRAME_MAX) {
      this->log_line_("WRITE %s: invalid template", name.c_str());
      pending_writes_.erase(pending_writes_.begin() + i);
      continue;
    }
    uint8_t frame[ALDES_FRAME_MAX];
    memcpy(frame, tmpl->bytes, tmpl->length);
    for (const auto &pending : pending_writes_) {
      ValueEntry *pending_entry = find_value_(pending.name);
      if (pending_entry == nullptr || !pending_entry->has_write ||
          pending_entry->write.template_index != template_index) {
        continue;
      }
      const bool ok = pending.raw_mode
                          ? aldes_value_encode_raw(&pending_entry->write, pending.raw, frame, tmpl->length)
                          : aldes_value_encode(&pending_entry->write, pending.value, frame, tmpl->length);
      if (!ok) this->log_line_("WRITE %s: value cannot be encoded", pending.name.c_str());
    }
    if (!aldes_template_seal(tmpl, frame, tmpl->length)) {
      this->log_line_("WRITE template %s: seal failed", tmpl->name);
      pending_writes_.erase(pending_writes_.begin() + i);
      continue;
    }
    if (!this->submit_frame_(frame, tmpl->length, tmpl->name)) return false;
    for (size_t j = 0; j < pending_writes_.size();) {
      ValueEntry *pending_entry = find_value_(pending_writes_[j].name);
      if (pending_entry != nullptr && pending_entry->has_write &&
          pending_entry->write.template_index == template_index) {
        pending_writes_.erase(pending_writes_.begin() + j);
      } else {
        j++;
      }
    }
    return true;
  }
  return true;
}

void AldesCB::flush_writes() {
  std::string why;
  if (!send_allowed_(&why)) {
    this->log_line_("FLUSH refused (%s)", why.c_str());
    return;
  }
  this->flush_writes_();
}

void AldesCB::vacation_clear() {
  for (auto it = pending_writes_.begin(); it != pending_writes_.end();) {
    if (it->name == "vacation_departure" || it->name == "vacation_return") {
      it = pending_writes_.erase(it);
    } else {
      ++it;
    }
  }
  if (this->request_write_raw("vacation_departure", 0) && this->request_write_raw("vacation_return", 0)) {
    this->flush_writes();
  }
}

bool AldesCB::vacation_freeze() {
  uint32_t departure_raw = 0;
  bool have_departure = false;
  for (auto &pending : pending_writes_) {
    if (pending.name != "vacation_departure") continue;
    if (pending.raw_mode) {
      departure_raw = pending.raw;
      have_departure = departure_raw != 0;
    } else {
      ValueEntry *entry = this->find_value_("vacation_departure");
      uint8_t encoded[ALDES_FRAME_MAX] = {};
      if (entry != nullptr && entry->has_write && entry->write.offset + 4 <= sizeof(encoded) &&
          aldes_value_encode(&entry->write, pending.value, encoded, sizeof(encoded))) {
        const uint8_t *field = encoded + entry->write.offset;
        departure_raw = (uint32_t) field[0] | ((uint32_t) field[1] << 8) | ((uint32_t) field[2] << 16) |
                        ((uint32_t) field[3] << 24);
        have_departure = departure_raw != 0;
      }
    }
    break;
  }
  if (!have_departure) {
    float departure_value = ALDES_NAN;
    bool departure_valid = false;
    lock();
    have_departure = read_raw_value_("vacation_departure", now_ms(), &departure_value, &departure_raw,
                                     &departure_valid) &&
                     departure_valid && departure_raw != 0;
    unlock();
  }
  if (!have_departure) {
    this->log_line_("FROST PROTECTION: no departure date");
    return false;
  }
  if (!this->request_write_raw("vacation_departure", departure_raw)) return false;
  if (!this->request_write_raw("vacation_return", 0)) return false;
  this->flush_writes();
  return true;
}

bool AldesCB::submit_template(const char *name) {
  const aldes_write_template_t *tmpl = aldes_template_find(&templates_, name);
  if (tmpl == nullptr) {
    this->log_line_("TEMPLATE %s: unknown", name != nullptr ? name : "(null)");
    return false;
  }
  uint8_t frame[ALDES_FRAME_MAX];
  if (tmpl->length > sizeof(frame)) return false;
  memcpy(frame, tmpl->bytes, tmpl->length);
  if (!aldes_template_seal(tmpl, frame, tmpl->length)) {
    this->log_line_("TEMPLATE %s: seal failed", name);
    return false;
  }
  return this->submit_frame_(frame, tmpl->length, name);
}

void AldesCB::set_time_program_frame(aldes_header_t header, uint8_t opcode, uint16_t length) {
  has_time_program_ = true;
  time_program_header_ = header;
  time_program_opcode_ = opcode;
  time_program_length_ = length;
  lock();
  const int index = aldes_frame_store_register(&s_shared.frames, header, opcode, length);
  unlock();
  if (index < 0) this->log_line_("TIME PROGRAM: frame store full");
}

void AldesCB::set_time_program_request_template(const char *name) {
  time_program_request_template_ = name != nullptr ? name : "";
}

bool AldesCB::request_time_program() {
  if (time_program_request_template_.empty()) {
    this->log_line_("TIME PROGRAM: request template not configured");
    return false;
  }
  return this->submit_template(time_program_request_template_.c_str());
}

void AldesCB::service_time_program_(uint32_t now) {
  if (time_program_poll_ms_ == 0 || time_program_request_template_.empty()) return;
  if (!time_program_poll_due_ && (uint32_t) (now - last_time_program_poll_ms_) < time_program_poll_ms_) return;
  std::string why;
  if (!send_allowed_(&why)) return;
  if (this->request_time_program()) {
    time_program_poll_due_ = false;
    last_time_program_poll_ms_ = now;
  }
}

void AldesCB::arm_from_ui() {
  std::string why;
  if (!send_allowed_(&why)) {
    this->log_line_("ARM refus (%s)", why.c_str());
    return;
  }
  lock();
  aldes_gate_arm(&s_shared.gate, now_ms());
  unlock();
  this->log_line_("ARM OK ONE_ATTEMPT 30000ms");
  if (!pending_writes_.empty()) {
    pending_since_ms_ = now_ms() - write_delay_ms_;
    this->flush_writes_();
  }
}

void AldesCB::stop_from_ui() {
  lock();
  aldes_gate_disarm(&s_shared.gate);
  unlock();
  if (aldes_tx_busy()) {
    tx_cancel("STOP");
  } else {
    this->log_line_("STOP OK (aucune emission)");
  }
}

void AldesCB::usb_on_from_ui() {
  lock();
  aldes_gate_disarm(&s_shared.gate);
  unlock();
  if (aldes_tx_busy()) {
    this->log_line_("USBON ERR BUSY");
    return;
  }
  if (!aldes_usb_initialized()) this->install_usb();
  this->log_line_("USBON %s NO_REPLAY", aldes_usb_initialized() ? "OK" : "ERR USB_INIT");
}

/* ------------------------------------------------- WORKBENCH-1-Kommandos */

std::string AldesCB::exec_workbench_line(const std::string &line) {
  char buf[96];
  if (line == "STATUS") {
    const uint32_t now = now_ms();
    bool armed = false;
    uint32_t last = 0;
    lock();
    armed = s_shared.gate.armed && (uint32_t) (now - s_shared.gate.armed_at) < ALDES_ARM_WINDOW_MS;
    last = s_shared.gate.last_id;
    unlock();
    snprintf(buf, sizeof(buf), "STATUS mounted=%u usb=%u armed=%u last=%lu txid=%lu tx=%s max=%u tx_timeout_ms=%u\n",
             aldes_usb_mounted() ? 1u : 0u, aldes_usb_initialized() ? 1u : 0u, armed ? 1u : 0u, (unsigned long) last,
             (unsigned long) aldes_tx_id(), aldes_tx_state(), (unsigned) TX_MAX, (unsigned) CB_TX_TIMEOUT_MS);
    return std::string(buf);
  }
  if (line == "ARM") {
    lock();
    aldes_gate_arm(&s_shared.gate, now_ms());
    unlock();
    if (!pending_writes_.empty()) {
      pending_since_ms_ = now_ms() - write_delay_ms_;
      this->flush_writes_();
    }
    return "OK ARM ONE_ATTEMPT 30000ms\n";
  }
  if (line == "STOP") {
    this->stop_from_ui();
    return "OK STOP\n";
  }
  if (line == "USBON") {
    lock();
    aldes_gate_disarm(&s_shared.gate);
    unlock();
    if (aldes_tx_busy()) return "ERR BUSY\n";
    if (!aldes_usb_initialized()) this->install_usb();
    return aldes_usb_initialized() ? "OK USBON NO_REPLAY\n" : "ERR USB_INIT\n";
  }

  uint32_t id = 0;
  uint16_t len = 0;
  static uint8_t bytes[TX_MAX];
  if (!aldes_parse_send(line.c_str(), &id, bytes, &len, sizeof(bytes))) {
    lock();
    aldes_gate_disarm(&s_shared.gate);
    unlock();
    return "ERR COMMAND_OR_HEX\n";
  }
  lock();
  const bool taken = aldes_gate_take(&s_shared.gate, now_ms(), id);
  unlock();
  if (!taken) return "ERR NOT_ARMED_EXPIRED_OR_ID\n";
  if (!aldes_tx_start_public(bytes, len, id)) return "ERR NOT_SUBMITTED ID_CONSUMED\n";
  return "OK SUBMITTED\n";
}

/* ------------------------------------------------------------ HA services */

void AldesCBServices::setup() {
#ifdef USE_API_USER_DEFINED_ACTIONS
  using WriteService = api::CustomAPIDeviceService<AldesCBServices, std::string, float>;
  using WriteRawService = api::CustomAPIDeviceService<AldesCBServices, std::string, int32_t>;
  using SimpleService = api::CustomAPIDeviceService<AldesCBServices>;
  api::global_api_server->register_user_service(
      new WriteService("write", std::array<std::string, 2>{"name", "value"}, this, &AldesCBServices::on_write));
  api::global_api_server->register_user_service(
      new WriteRawService("write_raw", std::array<std::string, 2>{"name", "value"}, this,
                          &AldesCBServices::on_write_raw));
  api::global_api_server->register_user_service(
      new SimpleService("flush", std::array<std::string, 0>{}, this, &AldesCBServices::on_flush));
  api::global_api_server->register_user_service(
      new SimpleService("arm", std::array<std::string, 0>{}, this, &AldesCBServices::on_arm));
  api::global_api_server->register_user_service(
      new SimpleService("stop", std::array<std::string, 0>{}, this, &AldesCBServices::on_stop));
  api::global_api_server->register_user_service(
      new SimpleService("usb_on", std::array<std::string, 0>{}, this, &AldesCBServices::on_usb_on));
#endif
}

void AldesCBServices::on_write(std::string name, float value) {
  if (parent_ != nullptr) parent_->request_write(name, value);
}

void AldesCBServices::on_write_raw(std::string name, int32_t raw) {
  if (parent_ != nullptr) parent_->request_write_raw(name, (uint32_t) raw);
}

void AldesCBServices::on_flush() {
  if (parent_ != nullptr) parent_->flush_writes();
}

void AldesCBServices::on_arm() {
  if (parent_ != nullptr) parent_->arm_from_ui();
}

void AldesCBServices::on_stop() {
  if (parent_ != nullptr) parent_->stop_from_ui();
}

void AldesCBServices::on_usb_on() {
  if (parent_ != nullptr) parent_->usb_on_from_ui();
}

void AldesCB::dump_config() {
  ESP_LOGCONFIG(TAG, "AldesConnect Box clone (ESP32-S31, HS):");
  ESP_LOGCONFIG(TAG, "  Variant: %s", aldes_variant_name());
  ESP_LOGCONFIG(TAG, "  0x21 window: %u s, STATUS cadence: %u ms", (unsigned) report_window_s_,
                (unsigned) status_period_ms_);
  ESP_LOGCONFIG(TAG, "  45 s lockout: %u ms, ARM window: %u ms, TX timeout: %u ms", (unsigned) ALDES_COOLDOWN_MS,
                (unsigned) ALDES_ARM_WINDOW_MS, (unsigned) ALDES_TX_TIMEOUT_MS);
  ESP_LOGCONFIG(TAG, "  Values: %u, Templates: %u, Pending: %u", (unsigned) values_.size(),
                (unsigned) templates_.count, (unsigned) pending_writes_.size());
  ESP_LOGCONFIG(TAG, "  write_delay=%u ms, auto_write=%d", (unsigned) write_delay_ms_, auto_write_ ? 1 : 0);
}

}  // namespace esphome::aldes_cb
