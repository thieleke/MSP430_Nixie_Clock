#pragma once

// Nixie clock driver for the "MSP430 Nixie v5" board, with an ESP32 in place of the MSP430.
//
// Hardware summary (from the schematic):
//   * 4 tubes, cathodes shared by all tubes.  A CD4017 decade counter (IC2) selects ONE cathode
//     (Q0..Q9 -> T1..T10 -> digit 0..9); all cathode emitters share R6 (560R), which makes the
//     cathode drive a ~4 mA current sink.
//   * One anode driver per tube (A1B..A4B -> MPSA42 -> MPSA92 high side), active high.
//   * The display is multiplexed one tube at a time: blank all anodes, reset the 4017, clock it
//     to the wanted digit, then enable that tube's anode.  This runs from a hardware timer ISR so
//     WiFi and web traffic cannot cause visible flicker.
//   * COL drives the two INS-1 neon separator lamps (active high).
//   * LED_PWM drives a PNP high-side switch for the 4 backlight LEDs (active LOW, so configure
//     the PWM output as inverted in YAML).

#include <cmath>
#include <string>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"
#include "esphome/core/time.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/number/number.h"
#include "esphome/components/output/float_output.h"
#include "esphome/components/select/select.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/time/real_time_clock.h"

#ifdef USE_TIME_TIMEZONE
#include "esphome/components/time/posix_tz.h"
#endif
#ifdef USE_NIXIE_CONDITIONING
#include "esphome/components/datetime/time_entity.h"
#include "esphome/components/sensor/sensor.h"
#endif

#include <driver/gptimer.h>

namespace esphome::nixie_clock {

/// Value written to a tube slot to leave that tube dark.
static constexpr uint8_t BLANK = 0xFF;
static constexpr uint8_t NUM_TUBES = 4;

/// The setting pages of the original user guide.  The number is shown on tube 1.
enum Mode : uint8_t {
  MODE_TIME = 0,       ///< Normal operation
  MODE_HOUR = 1,       ///< Hour set (1-12 with separator = PM, or 0-23)
  MODE_MINUTE = 2,     ///< Minute set (0-59), also zeroes the seconds
  MODE_CLOCK = 3,      ///< 12 / 24 hour mode
  MODE_LED = 4,        ///< LED brightness 0-9
  MODE_EFFECT = 5,     ///< Cathode poisoning prevention effect 0-2
  MODE_SEPARATOR = 6,  ///< Separator mode 0-3
  MODE_COUNT = 7,
};

enum Effect : uint8_t {
  EFFECT_NONE = 0,
  EFFECT_SLOT_MACHINE = 1,
  EFFECT_PULSE = 2,  ///< Display time for 2 s, off for 8 s
};

enum SeparatorMode : uint8_t {
  SEPARATOR_OFF = 0,
  SEPARATOR_PM = 1,
  SEPARATOR_BLINK = 2,
  SEPARATOR_BLINK_PM = 3,
};

/// Blink modes of the diagnostics / custom digit display (order = select options).
enum DiagBlink : uint8_t {
  DIAG_BLINK_STEADY = 0,
  DIAG_BLINK_1HZ = 1,
  DIAG_BLINK_2HZ = 2,
  DIAG_BLINK_DOUBLE = 3,
};

/// Separator modes of the diagnostics / custom digit display (order = select options).
enum DiagSeparator : uint8_t {
  DIAG_SEPARATOR_OFF = 0,
  DIAG_SEPARATOR_ON = 1,
  DIAG_SEPARATOR_BLINK = 2,
};

class NixieClock;

/// A select whose value is owned by the clock (settings pages, diagnostics options).
class NixieSelect : public select::Select {
 public:
  using select::Select::control;
  void set_parent(NixieClock *parent) { this->parent_ = parent; }
  void set_initial_index(uint32_t index) { this->initial_index_ = index; }
  /// false: the value is not stored in flash (starts at the initial option after every boot).
  void set_persist(bool persist) { this->persist_ = persist; }
  /// Load the persisted value (or the initial one) and publish it.
  void restore();
  /// Change the value from the clock's own UI (buttons); publishes and persists it.
  void set_index_and_save(size_t index) { this->control(index); }
  size_t index_or(size_t fallback) const {
    auto idx = this->active_index();
    return idx.has_value() ? *idx : fallback;
  }

 protected:
  void control(size_t index) override;

  NixieClock *parent_{nullptr};
  ESPPreferenceObject pref_;
  uint32_t initial_index_{0};
  bool persist_{true};
};

/// A number whose value is owned by the clock (LED brightness, diagnostic digits).
class NixieNumber : public number::Number {
 public:
  void set_parent(NixieClock *parent) { this->parent_ = parent; }
  void set_initial_value(float value) { this->initial_value_ = value; }
  /// false: the value is not stored in flash (starts at initial_value after every boot).
  void set_persist(bool persist) { this->persist_ = persist; }
  void restore();
  void set_and_save(float value) { this->control(value); }
  /// Diagnostic digits: 0-9, or BLANK when the state is -1 (tube off) or NaN.
  uint8_t digit_or_blank() const {
    if (!this->has_state() || std::isnan(this->state) || this->state < 0.0f)
      return BLANK;
    return static_cast<uint8_t>(clamp(this->state, 0.0f, 9.0f) + 0.5f);
  }

 protected:
  void control(float value) override;

  NixieClock *parent_{nullptr};
  ESPPreferenceObject pref_;
  float initial_value_{0};
  bool persist_{true};
};

/// A switch to turn the tubes on/off (e.g. for the night).
class NixieSwitch : public switch_::Switch {
 public:
  void set_parent(NixieClock *parent) { this->parent_ = parent; }

 protected:
  void write_state(bool state) override;

  NixieClock *parent_{nullptr};
};

/// Precomputed GPIO register masks for a pin, so the ISR can drive it with single register writes.
struct PinMask {
  uint32_t on_set{0};  ///< bits to set in GPIO_OUT_W1TS to turn the pin "on"
  uint32_t on_clr{0};  ///< bits to set in GPIO_OUT_W1TC to turn the pin "on" (inverted pins)
  void add(InternalGPIOPin *pin);
};

class NixieClock : public Component {
 public:
  // ---- configuration (called from generated code) ----
  void set_time(time::RealTimeClock *time) { this->time_ = time; }
  void set_reset_pin(InternalGPIOPin *pin) { this->reset_pin_ = pin; }
  void set_clock_pin(InternalGPIOPin *pin) { this->clock_pin_ = pin; }
  void set_clock_enable_pin(GPIOPin *pin) { this->clock_enable_pin_ = pin; }
  void set_anode_pin(uint8_t tube, InternalGPIOPin *pin) { this->anode_pins_[tube] = pin; }
  void set_separator_pin(GPIOPin *pin) { this->separator_pin_ = pin; }
  void set_led_output(output::FloatOutput *out) { this->led_output_ = out; }
  void set_settings_button(binary_sensor::BinarySensor *b) { this->settings_button_ = b; }
  void set_up_button(binary_sensor::BinarySensor *b) { this->up_button_ = b; }
  void set_cathode_map(uint8_t digit, uint8_t output) { this->cathode_map_[digit] = output; }
  void set_on_time_us(uint32_t us) { this->on_time_us_ = us; }
  void set_blank_time_us(uint32_t us) { this->blank_time_us_ = us; }
  void set_pulse_width_us(uint32_t us) { this->pulse_width_us_ = us; }
  void set_setting_timeout_ms(uint32_t ms) { this->setting_timeout_ms_ = ms; }
  void set_repeat_delay_ms(uint32_t ms) { this->repeat_delay_ms_ = ms; }
  void set_repeat_interval_ms(uint32_t ms) { this->repeat_interval_ms_ = ms; }

  void set_clock_mode_select(NixieSelect *s) { this->clock_mode_ = s; }
  void set_effect_select(NixieSelect *s) { this->effect_ = s; }
  void set_separator_select(NixieSelect *s) { this->separator_ = s; }
  void set_led_brightness_number(NixieNumber *n) { this->led_brightness_ = n; }
  void set_display_switch(NixieSwitch *s) { this->display_switch_ = s; }
  void set_diagnostics_switch(NixieSwitch *s) { this->diagnostics_switch_ = s; }
  void set_diagnostic_digit_number(uint8_t tube, NixieNumber *n) { this->diagnostic_digits_[tube] = n; }
  void set_diagnostic_blink_select(NixieSelect *s) { this->diagnostic_blink_ = s; }
  void set_diagnostic_separator_select(NixieSelect *s) { this->diagnostic_separator_ = s; }
#ifdef USE_NIXIE_CONDITIONING
  void set_conditioning_switch(NixieSwitch *s) { this->cond_switch_ = s; }
  void set_conditioning_window(datetime::TimeEntity *start, datetime::TimeEntity *end) {
    this->cond_start_ = start;
    this->cond_end_ = end;
  }
  /// exercise_ms of every other digit is owed per on_period_ms that a digit is lit.
  void set_conditioning_ratio(uint32_t on_period_ms, uint32_t exercise_ms) {
    this->cond_factor_ = static_cast<float>(exercise_ms) / static_cast<float>(on_period_ms);
  }
  void set_conditioning_max_debt_ms(uint32_t ms) { this->cond_max_debt_ms_ = ms; }
  /// Manual runs light every digit of every tube for at least this long (plus any debt).
  void set_conditioning_manual_ms(uint32_t ms) { this->cond_manual_ms_ = ms; }
  void set_conditioning_remaining_sensor(sensor::Sensor *s) { this->cond_remaining_ = s; }
#endif
#ifdef USE_TIME_TIMEZONE
  void set_timezone_select(NixieSelect *s) { this->timezone_ = s; }
  void add_timezone(const time::ParsedTimezone &tz) { this->timezones_.push_back(tz); }
  void apply_timezone(size_t index);
#endif

  // ---- Component ----
  void setup() override;
  void loop() override;
  void dump_config() override;
  void on_shutdown() override;
  float get_setup_priority() const override { return setup_priority::HARDWARE; }

  // ---- public actions (usable from YAML lambdas) ----
  /// Run the slot machine animation now, regardless of the effect setting.
  void start_slot_machine();
  /// Emulate the front panel buttons (e.g. from web buttons).
  void press_settings();
  void press_up();
  /// Called by the setting entities when their value changes.
  void on_setting_changed();

  // ---- custom digit display (diagnostics mode), used by the Home Assistant API actions ----
  // Each returns false on invalid input and leaves the reason in last_error(); nothing is
  // changed in that case.

  /// Show up to 4 characters and turn diagnostics mode on.  '0'-'9' lights that digit; any other
  /// character (' ', '-', '_' or '.') leaves the tube dark - the IN-12A tube only has digits, so
  /// nothing is displayed.  Shorter strings are right-aligned ("42" -> "  42").
  /// blink / separator: "" keeps the current mode, otherwise see set_digit_blink() /
  /// set_digit_separator().  timeout_s > 0: back to the clock after that many seconds.
  bool show_digits(const std::string &digits, const std::string &blink = "", const std::string &separator = "",
                   int32_t timeout_s = 0);
  /// mode: "steady", "blink 1 Hz", "blink 2 Hz" or "double blink" (also "off"/"slow"/"fast"/
  /// "double"/"0".."3").  tubes: which tubes blink, e.g. "34"; "" = all four.
  bool set_digit_blink(const std::string &mode, const std::string &tubes = "");
  /// mode: "off", "on" or "blink".
  bool set_digit_separator(const std::string &mode);
  /// Turn diagnostics mode off (back to the clock).
  void clear_digits();

  // ---- settings (same as the front panel / web entities, saved in flash) ----
  /// Colon (separator) mode, user guide page 6: "0".."3", "off", "pm", "blink" or "blink pm".
  bool set_colon_mode(const std::string &mode);
  /// LED backlight brightness 0-9, user guide page 4.
  bool set_led_brightness(int32_t level);
  /// Display on/off (tubes, separator and LEDs), same as the "Display" switch.
  bool set_display(bool on);
  /// Ask the SNTP client for the time right now (also done automatically when WiFi connects).
  bool sync_time_now();
  /// Cathode poisoning prevention effect, user guide page 5: "0".."2", "none", "slot machine" or
  /// "pulse".
  bool set_effect(const std::string &mode);
  /// Enable/disable the nightly cathode conditioning (the "Night Cathode Conditioning" switch).
  bool set_conditioning_enabled(bool enabled);
  const std::string &last_error() const { return this->last_error_; }

#ifdef USE_NIXIE_CONDITIONING
  /// Manual run: a full pass now (every digit of every tube for at least manual_exercise_time,
  /// plus any debt), regardless of the time window, the enable switch and the Display switch.
  void start_conditioning();
  /// Stop a running conditioning (manual or nightly; a nightly one resumes the next night).
  void stop_conditioning();
  /// Forget all accumulated debts (e.g. after replacing tubes).
  void reset_conditioning();
  bool is_conditioning() const { return this->cond_active_; }
#endif

  Mode get_mode() const { return this->mode_; }
  bool is_12_hour() const { return this->clock_mode_ == nullptr || this->clock_mode_->index_or(0) == 0; }
  /// Diagnostics mode: the tubes show the four "Diagnostic Digit" numbers instead of the time.
  bool is_diagnostics() const { return this->diagnostics_switch_ != nullptr && this->diagnostics_switch_->state; }

 protected:
  static bool timer_isr_(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *arg);
  bool start_timer_();
  void stop_timer_();
  void all_outputs_off_();

  void handle_up_repeat_(uint32_t now);
  void adjust_time_(Mode mode);
  void update_display_(uint32_t now);
  void apply_led_();

  uint8_t effect_index_() const;
  uint8_t separator_index_() const;
  uint8_t led_level_() const;

  // pins / peripherals
  time::RealTimeClock *time_{nullptr};
  InternalGPIOPin *reset_pin_{nullptr};
  InternalGPIOPin *clock_pin_{nullptr};
  GPIOPin *clock_enable_pin_{nullptr};
  InternalGPIOPin *anode_pins_[NUM_TUBES]{};
  GPIOPin *separator_pin_{nullptr};
  output::FloatOutput *led_output_{nullptr};
  binary_sensor::BinarySensor *settings_button_{nullptr};
  binary_sensor::BinarySensor *up_button_{nullptr};

  // settings entities
  NixieSelect *clock_mode_{nullptr};
  NixieSelect *effect_{nullptr};
  NixieSelect *separator_{nullptr};
  NixieNumber *led_brightness_{nullptr};
  NixieSwitch *display_switch_{nullptr};
  NixieSwitch *diagnostics_switch_{nullptr};
  NixieNumber *diagnostic_digits_[NUM_TUBES]{};
  NixieSelect *diagnostic_blink_{nullptr};
  NixieSelect *diagnostic_separator_{nullptr};
#ifdef USE_TIME_TIMEZONE
  NixieSelect *timezone_{nullptr};
  std::vector<time::ParsedTimezone> timezones_;
#endif

  // timing configuration
  uint32_t on_time_us_{2000};
  uint32_t blank_time_us_{200};
  uint32_t pulse_width_us_{2};
  uint32_t setting_timeout_ms_{5000};
  uint32_t repeat_delay_ms_{600};
  uint32_t repeat_interval_ms_{150};

  // ---- state shared with the ISR ----
  gptimer_handle_t timer_{nullptr};
  PinMask reset_mask_;
  PinMask clock_mask_;
  PinMask anode_mask_[NUM_TUBES];
  PinMask all_anodes_mask_;
  uint8_t cathode_map_[10]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
  volatile uint8_t digits_[NUM_TUBES]{BLANK, BLANK, BLANK, BLANK};
  volatile uint8_t isr_tube_{0};
  volatile bool isr_anode_on_{false};

  // ---- UI state ----
  Mode mode_{MODE_TIME};
  uint32_t last_button_ms_{0};
  bool up_held_{false};
  uint32_t up_next_repeat_ms_{0};
  /// "Hard reset" indicator: blink until time is set (NTP sync or Settings button).
  bool time_lost_{false};
  int last_minute_{-1};
  bool slot_running_{false};
  uint32_t slot_start_ms_{0};
  uint8_t slot_offset_[NUM_TUBES]{};
  bool separator_state_{false};
  bool separator_written_{false};
  int last_led_level_{-1};
  bool last_diagnostics_{false};
  bool network_was_connected_{false};
  uint8_t diag_blink_mask_{0x0F};  ///< bit n = tube n (from the left) blinks
  bool diag_timeout_active_{false};
  uint32_t diag_deadline_ms_{0};
  std::string last_error_;

#ifdef USE_NIXIE_CONDITIONING
  // ---- cathode conditioning (anti cathode poisoning, R|Z568M rule: 60 s lit -> 0.2 s each
  //      other digit) ----
  struct DebtStore {
    float debt_ms[NUM_TUBES][10];
  };
  bool conditioning_step_(const ESPTime &t, uint8_t d[NUM_TUBES]);
  bool in_conditioning_window_(const ESPTime &t) const;
  void account_(uint32_t now, const uint8_t d[NUM_TUBES]);
  float remaining_s_() const;
  void save_debt_();

  NixieSwitch *cond_switch_{nullptr};
  datetime::TimeEntity *cond_start_{nullptr};
  datetime::TimeEntity *cond_end_{nullptr};
  sensor::Sensor *cond_remaining_{nullptr};
  float cond_factor_{0.2f / 60.0f};
  float cond_max_debt_ms_{15 * 60 * 1000};
  float cond_manual_ms_{5000};
  DebtStore debt_{};
  /// Extra glow time still to do in the current manual run (not saved: a reboot ends the run).
  float manual_ms_[NUM_TUBES][10]{};
  float owed_ms_(uint8_t tube, uint8_t digit) const {
    return this->debt_.debt_ms[tube][digit] + this->manual_ms_[tube][digit];
  }
  ESPPreferenceObject debt_pref_;
  bool debt_dirty_{false};
  bool cond_active_{false};
  bool cond_forced_{false};   ///< manual run in progress
  bool cond_stopped_{false};  ///< stopped by hand: no nightly restart until the window has ended
  uint8_t cond_digit_[NUM_TUBES]{BLANK, BLANK, BLANK, BLANK};
  uint32_t last_account_ms_{0};
  uint32_t last_save_ms_{0};
  uint32_t last_publish_ms_{0};
#endif

  bool fail_(const char *msg);
  bool parse_blink_(const std::string &mode, uint8_t *index);
  bool parse_separator_(const std::string &mode, uint8_t *index);
  bool parse_tubes_(const std::string &tubes, uint8_t *mask);
};

}  // namespace esphome::nixie_clock
