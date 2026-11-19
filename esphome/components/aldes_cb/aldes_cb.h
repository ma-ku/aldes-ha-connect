/* AldesConnect-Box clone: component interface.
 *
 * The USB class driver, frame reassembly and aldes_gate messaging stay in C++.
 * Protocol values are described by aldes_value descriptors supplied from YAML;
 * the component stores the latest frames, decodes registered values, and
 * coalesces writes into complete template frames.
 */
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#ifdef USE_BUTTON
  #include "esphome/components/button/button.h"
#endif
#ifdef USE_NUMBER
  #include "esphome/components/number/number.h"
#endif
#ifdef USE_SELECT
  #include "esphome/components/select/select.h"
#endif
#ifdef USE_BINARY_SENSOR
  #include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_DATETIME_DATETIME
  #include "esphome/components/datetime/datetime_entity.h"
#endif

#include "aldes_frame.h"
#include "aldes_gate.h"
#include "aldes_value.h"

namespace esphome {
namespace aldes_cb {

constexpr float ALDES_NAN = NAN;

/* Format a Unix epoch as an ISO-8601 UTC timestamp (empty on invalid input). */
std::string format_epoch_datetime(float epoch);

class AldesCB;
class AldesCBServices;

/* Buffered text sink for diagnostics (log/status/frame). */
class TextSink {
 public:
  explicit TextSink(AldesCB *parent) : parent_(parent) {}
  void publish_state(const std::string &msg) {
    line_ = msg;
    pending_ = true;
  }
  void publish_state_if_changed(const std::string &msg) {
    if (line_ == msg) return;
    this->publish_state(msg);
  }
  void add_on_state_callback(std::function<void(const std::string &)> &&cb) { callbacks_.push_back(std::move(cb)); }
  void flush();
  size_t count() const { return callbacks_.size(); }

 protected:
  AldesCB *parent_{nullptr};
  std::string line_;
  bool pending_{false};
  std::vector<std::function<void(const std::string &)>> callbacks_;
};

/* Buffered value sink shared by sensor, binary_sensor, number, select and
 * text_sensor. It carries both the scaled value and the raw bits. */
class ValueSink {
 public:
  explicit ValueSink(AldesCB *parent) : parent_(parent) {}
  void publish(float value, uint32_t raw, bool valid);
  void add_on_value_callback(std::function<void(float, uint32_t, bool)> &&cb) { callbacks_.push_back(std::move(cb)); }
  void flush();
  size_t count() const { return callbacks_.size(); }

 protected:
  AldesCB *parent_{nullptr};
  float value_{ALDES_NAN};
  uint32_t raw_{0};
  bool valid_{false};
  bool has_value_{false};
  bool pending_{false};
  std::vector<std::function<void(float, uint32_t, bool)>> callbacks_;
};

#ifdef USE_SELECT
/* Select whose option index is mapped to a raw protocol value. */
class ControlSelect : public select::Select {
 public:
  void set_sink_index_callback(std::function<void(size_t)> &&cb) { sink_cb_ = std::move(cb); }
  void set_raw_values(const std::vector<uint32_t> &values) { raw_values_ = values; }
  void publish_raw(float raw);
  uint32_t raw_value(size_t index) const {
    return index < raw_values_.size() ? raw_values_[index] : (uint32_t) index;
  }

 protected:
  void control(size_t index) override {
    if (sink_cb_) sink_cb_(index);
  }

  std::function<void(size_t)> sink_cb_;
  std::vector<uint32_t> raw_values_;
};
#endif

#ifdef USE_NUMBER
/* Number whose HA control call is forwarded to the value registry. */
class ControlNumber : public number::Number {
 public:
  void set_number_control_callback(std::function<void(float)> &&cb) { control_cb_ = std::move(cb); }

 protected:
  void control(float value) override {
    if (control_cb_) control_cb_(value);
  }

  std::function<void(float)> control_cb_;
};
#endif

#ifdef USE_BUTTON
/* Button whose press action is supplied by the platform code. */
class ControlButton : public button::Button {
 public:
  void set_press_callback(std::function<void()> &&cb) { press_cb_ = std::move(cb); }

 protected:
  void press_action() override {
    if (press_cb_) press_cb_();
  }

  std::function<void()> press_cb_;
};
#endif

#ifdef USE_DATETIME_DATETIME
/* Datetime whose value is a FAT/DOS clock raw value. */
class ControlDatetime : public datetime::DateTimeEntity {
 public:
  void set_datetime_control_callback(
      std::function<void(uint16_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t)> &&cb) {
    control_cb_ = std::move(cb);
  }
  void publish_raw(uint32_t raw);

 protected:
  void control(const datetime::DateTimeCall &call) override;

  std::function<void(uint16_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t)> control_cb_;
};
#endif

class AldesCB : public Component {
 public:
  AldesCB() { aldes_template_registry_init(&templates_); }

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;
  void on_shutdown() override;

  bool is_ready() const;
  void init_usb();
  void install_usb();

  /* Diagnostic sinks. */
  void set_log_sink(TextSink *sink) { log_sink_ = sink; }
  TextSink *log_sink() const { return log_sink_; }
  void set_status_text(TextSink *t) { status_text_ = t; }
  void set_frame_text(TextSink *t) { frame_text_ = t; }
  void set_frame_event_text(TextSink *t) { frame_event_text_ = t; }
  void set_vacation_state_text(TextSink *t) { vacation_state_text_ = t; }
  void set_time_program_frame(aldes_header_t header, uint8_t opcode, uint16_t length);
  void set_time_program_request_template(const char *name);
  void set_time_program_poll_interval(uint32_t ms) { time_program_poll_ms_ = ms; }
  void set_time_program_text(uint8_t program, TextSink *sink) {
    if (program < ALDES_TIME_PROGRAM_COUNT) time_program_text_[program] = sink;
  }
#ifdef USE_BINARY_SENSOR
  void set_vacation_active_sensor(binary_sensor::BinarySensor *s) { vacation_active_ = s; }
  void set_freeze_protection_sensor(binary_sensor::BinarySensor *s) { freeze_protection_ = s; }
#endif

  /* Timing. */
  void set_report_window_seconds(uint32_t seconds) { report_window_s_ = seconds; }
  void set_status_period_ms(uint32_t ms) { status_period_ms_ = ms; }
  void set_write_delay_ms(uint32_t ms) { write_delay_ms_ = ms; }
  void set_auto_write(bool value) { auto_write_ = value; }

  /* Value/template registration from generated code. */
  void register_value(const aldes_value_desc_t &desc);
  bool add_value_sink(const std::string &name, ValueSink *sink);
  bool register_write_template(const aldes_write_template_t &tmpl);

  /* Write path. */
  bool request_write(const std::string &name, float value);
  bool request_write_raw(const std::string &name, uint32_t raw);
  void flush_writes();
  bool submit_template(const char *name);
  void vacation_clear();
  bool vacation_freeze();
  bool request_time_program();

  /* Actions. */
  void arm_from_ui();
  void stop_from_ui();
  void usb_on_from_ui();
  void enable_services() { services_enabled_ = true; }

  /* Diagnostics. */
  std::string exec_workbench_line(const std::string &line);
  std::string status_line();
  void log_line_(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

 protected:
  struct ValueEntry {
    std::string name;
    bool has_read{false};
    aldes_read_desc_t read{};
    bool has_write{false};
    aldes_write_desc_t write{};
    std::vector<ValueSink *> sinks;
  };

  struct PendingWrite {
    std::string name;
    float value{ALDES_NAN};
    uint32_t raw{0};
    bool raw_mode{false};
    uint32_t changed_ms{0};
  };

  ValueEntry *find_value_(const std::string &name);
  bool read_raw_value_(const std::string &name, uint32_t now, float *value, uint32_t *raw, bool *valid);
  void queue_write_(ValueEntry *entry, float value, uint32_t raw, bool raw_mode);
  void publish_(uint32_t now);
  void service_writes_(uint32_t now);
  void service_time_program_(uint32_t now);
  bool flush_writes_();
  bool send_allowed_(std::string *why);
  bool submit_frame_(const uint8_t *frame, size_t len, const char *action);

  TextSink *log_sink_{nullptr};
  TextSink *status_text_{nullptr};
  TextSink *frame_text_{nullptr};
  TextSink *frame_event_text_{nullptr};
  TextSink *vacation_state_text_{nullptr};
  TextSink *time_program_text_[ALDES_TIME_PROGRAM_COUNT]{};
  bool has_time_program_{false};
  aldes_header_t time_program_header_{ALDES_HEADER_ANY};
  uint8_t time_program_opcode_{0x23};
  uint16_t time_program_length_{119};
  std::string time_program_request_template_;
  uint32_t time_program_poll_ms_{0};
  uint32_t last_time_program_poll_ms_{0};
  bool time_program_poll_due_{true};
#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *vacation_active_{nullptr};
  binary_sensor::BinarySensor *freeze_protection_{nullptr};
#endif

  std::vector<ValueEntry> values_;
  aldes_template_registry_t templates_{};
  std::vector<PendingWrite> pending_writes_;
  uint32_t write_delay_ms_{2000};
  bool auto_write_{true};
  uint32_t pending_since_ms_{0};

  bool published_good_{false};
  bool services_enabled_{false};
  AldesCBServices *services_{nullptr};

  friend class AldesCBServices;

  uint32_t report_window_s_{25};
  uint32_t status_period_ms_{10000};
  uint32_t last_status_ms_{0};
  bool first_status_{true};
};

class AldesCBServices {
 public:
  explicit AldesCBServices(AldesCB *parent) : parent_(parent) {}
  void setup();

  void on_write(std::string name, float value);
  void on_write_raw(std::string name, int32_t raw);
  void on_flush();
  void on_arm();
  void on_stop();
  void on_usb_on();

 protected:
  AldesCB *parent_{nullptr};
};

}  // namespace aldes_cb
}  // namespace esphome
