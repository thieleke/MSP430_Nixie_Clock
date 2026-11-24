#include "nixie_clock.h"

#include <sys/time.h>
#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cmath>

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif

#include <esp_attr.h>
#include <esp_rom_sys.h>
#include <esp_sntp.h>
#include <soc/gpio_reg.h>
#include <soc/soc.h>

namespace esphome::nixie_clock {

ESPHOME_LOG_TAG(TAG, "nixie_clock");

/// Anything before 2019-01-01 means the clock has never been set (same rule ESPHome uses).
static constexpr time_t MIN_VALID_EPOCH = 1546300800;
/// 2000-01-01 00:00:00 UTC; the clock starts from local midnight of this day after a hard reset.
static constexpr time_t DEFAULT_EPOCH = 946684800;

// Slot machine animation: every tube spins, then they stop one after another, left to right.
static constexpr uint32_t SLOT_STEP_MS = 50;
static constexpr uint32_t SLOT_FIRST_STOP_MS = 600;
static constexpr uint32_t SLOT_STAGGER_MS = 250;

// ---------------------------------------------------------------------------------------------
// Fast GPIO helpers for the ISR (all multiplexed pins are GPIO0..31, validated in Python).
// ---------------------------------------------------------------------------------------------

void PinMask::add(InternalGPIOPin *pin) {
  const uint32_t bit = 1UL << pin->get_pin();
  if (pin->is_inverted()) {
    this->on_clr |= bit;
  } else {
    this->on_set |= bit;
  }
}

static inline void IRAM_ATTR pin_on(const PinMask &m) {
  if (m.on_set)
    REG_WRITE(GPIO_OUT_W1TS_REG, m.on_set);
  if (m.on_clr)
    REG_WRITE(GPIO_OUT_W1TC_REG, m.on_clr);
}

static inline void IRAM_ATTR pin_off(const PinMask &m) {
  if (m.on_set)
    REG_WRITE(GPIO_OUT_W1TC_REG, m.on_set);
  if (m.on_clr)
    REG_WRITE(GPIO_OUT_W1TS_REG, m.on_clr);
}

// ---------------------------------------------------------------------------------------------
// Settings entities
// ---------------------------------------------------------------------------------------------

void NixieSelect::restore() {
  uint32_t index = this->initial_index_;
  if (this->persist_) {
    this->pref_ = this->make_entity_preference<uint32_t>();
    if (!this->pref_.load(&index) || !this->has_index(index))
      index = this->initial_index_;
  }
  this->publish_state(index);
}

void NixieSelect::control(size_t index) {
  this->publish_state(index);
  uint32_t value = index;
  if (this->persist_)
    this->pref_.save(&value);
  if (this->parent_ != nullptr)
    this->parent_->on_setting_changed();
}

void NixieNumber::restore() {
  float value = this->initial_value_;
  if (this->persist_) {
    this->pref_ = this->make_entity_preference<float>();
    if (!this->pref_.load(&value) || std::isnan(value))
      value = this->initial_value_;
  }
  this->publish_state(clamp(value, this->traits.get_min_value(), this->traits.get_max_value()));
}

void NixieNumber::control(float value) {
  value = clamp(roundf(value), this->traits.get_min_value(), this->traits.get_max_value());
  this->publish_state(value);
  if (this->persist_)
    this->pref_.save(&value);
  if (this->parent_ != nullptr)
    this->parent_->on_setting_changed();
}

void NixieSwitch::write_state(bool state) {
  this->publish_state(state);  // Switch persists the state itself according to restore_mode
  if (this->parent_ != nullptr)
    this->parent_->on_setting_changed();
}

// ---------------------------------------------------------------------------------------------
// Setup / teardown
// ---------------------------------------------------------------------------------------------

void NixieClock::setup() {
  // --- 4017 control lines ---
  this->reset_pin_->setup();
  this->reset_pin_->digital_write(false);
  this->clock_pin_->setup();
  this->clock_pin_->digital_write(false);
  if (this->clock_enable_pin_ != nullptr) {
    // CLOCK ENABLE of the 4017 is active low: hold it low so CLK edges advance the counter.
    this->clock_enable_pin_->setup();
    this->clock_enable_pin_->digital_write(false);
  }
  this->reset_mask_.add(this->reset_pin_);
  this->clock_mask_.add(this->clock_pin_);

  // --- anode drivers ---
  for (uint8_t i = 0; i < NUM_TUBES; i++) {
    this->anode_pins_[i]->setup();
    this->anode_pins_[i]->digital_write(false);
    this->anode_mask_[i].add(this->anode_pins_[i]);
    this->all_anodes_mask_.add(this->anode_pins_[i]);
  }

  // --- separator neons ---
  this->separator_pin_->setup();
  this->separator_pin_->digital_write(false);

  // --- settings (restored from flash) ---
  if (this->clock_mode_ != nullptr)
    this->clock_mode_->restore();
  if (this->effect_ != nullptr)
    this->effect_->restore();
  if (this->separator_ != nullptr)
    this->separator_->restore();
  if (this->led_brightness_ != nullptr)
    this->led_brightness_->restore();
#ifdef USE_TIME_TIMEZONE
  if (this->timezone_ != nullptr) {
    this->timezone_->restore();
    this->apply_timezone(this->timezone_->index_or(0));
  }
#endif
  if (this->display_switch_ != nullptr)
    this->display_switch_->restore(true);
  for (auto *digit : this->diagnostic_digits_) {
    if (digit != nullptr)
      digit->restore();
  }
  if (this->diagnostic_blink_ != nullptr)
    this->diagnostic_blink_->restore();
  if (this->diagnostic_separator_ != nullptr)
    this->diagnostic_separator_->restore();
  if (this->diagnostics_switch_ != nullptr)
    this->diagnostics_switch_->restore(true);  // restore_mode defaults to ALWAYS_OFF

#ifdef USE_NIXIE_CONDITIONING
  if (this->cond_switch_ != nullptr)
    this->cond_switch_->restore(true);
  // Cathode conditioning debts survive reboots (saved hourly and after each run).
  this->debt_pref_ = global_preferences->make_preference<DebtStore>(fnv1_hash("nixie_clock_cathode_debt"));
  if (!this->debt_pref_.load(&this->debt_))
    this->debt_ = DebtStore{};
  for (auto &tube : this->debt_.debt_ms) {
    for (auto &debt : tube) {
      if (std::isnan(debt) || debt < 0.0f)
        debt = 0.0f;
      debt = std::min(debt, this->cond_max_debt_ms_);
    }
  }
  this->last_account_ms_ = millis();
  this->last_save_ms_ = millis();
#endif

  // --- time ---
  // After a cold power-up the ESP32 has no idea of the time.  Like the original firmware, start
  // from 12:00 AM / 00:00 and blink until the time is set.  (After a deep-sleep wake-up the RTC
  // kept running, so the time is still valid and nothing needs to be done.)
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < MIN_VALID_EPOCH) {
    this->time_lost_ = true;
    ESPTime local = ESPTime::from_epoch_local(DEFAULT_EPOCH);
    tv.tv_sec = DEFAULT_EPOCH - (local.hour * 3600 + local.minute * 60 + local.second);
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
  }
  if (this->time_ != nullptr) {
    this->time_->add_on_time_sync_callback([this]() {
      if (this->time_lost_)
        ESP_LOGI(TAG, "Time synchronized, clearing hard-reset indication");
      this->time_lost_ = false;
    });
  }

  // --- buttons (debounced by the binary_sensor filters in YAML) ---
  this->settings_button_->add_on_state_callback([this](bool pressed) {
    if (pressed)
      this->press_settings();
  });
  this->up_button_->add_on_state_callback([this](bool pressed) {
    this->up_held_ = pressed;
    if (pressed) {
      this->press_up();
      this->up_next_repeat_ms_ = millis() + this->repeat_delay_ms_;
    }
  });

  // The LED output may not be set up yet (same priority); apply_led_() runs from loop().

  if (!this->start_timer_()) {
    this->all_outputs_off_();
    this->mark_failed();
    return;
  }
}

bool NixieClock::start_timer_() {
  gptimer_config_t config{};
  config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  config.direction = GPTIMER_COUNT_UP;
  config.resolution_hz = 1000000;  // 1 tick = 1 us

  esp_err_t err = gptimer_new_timer(&config, &this->timer_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "gptimer_new_timer failed: %s", esp_err_to_name(err));
    this->timer_ = nullptr;
    return false;
  }

  gptimer_event_callbacks_t callbacks{};
  callbacks.on_alarm = &NixieClock::timer_isr_;
  err = gptimer_register_event_callbacks(this->timer_, &callbacks, this);
  if (err == ESP_OK)
    err = gptimer_enable(this->timer_);
  if (err == ESP_OK) {
    gptimer_alarm_config_t alarm{};
    alarm.alarm_count = this->blank_time_us_;
    alarm.reload_count = 0;
    alarm.flags.auto_reload_on_alarm = true;
    err = gptimer_set_alarm_action(this->timer_, &alarm);
  }
  if (err == ESP_OK)
    err = gptimer_start(this->timer_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start multiplex timer: %s", esp_err_to_name(err));
    gptimer_del_timer(this->timer_);
    this->timer_ = nullptr;
    return false;
  }
  return true;
}

void NixieClock::stop_timer_() {
  if (this->timer_ == nullptr)
    return;
  gptimer_stop(this->timer_);
  gptimer_disable(this->timer_);
  gptimer_del_timer(this->timer_);
  this->timer_ = nullptr;
}

void NixieClock::all_outputs_off_() {
  pin_off(this->all_anodes_mask_);
  if (this->separator_pin_ != nullptr)
    this->separator_pin_->digital_write(false);
  if (this->led_output_ != nullptr)
    this->led_output_->set_level(0.0f);
}

void NixieClock::on_shutdown() {
  // Called before reboot / OTA / deep sleep: never leave a tube statically lit.
  this->stop_timer_();
  this->all_outputs_off_();
#ifdef USE_NIXIE_CONDITIONING
  this->save_debt_();
#endif
}

// ---------------------------------------------------------------------------------------------
// Multiplexing ISR
//
// Two alternating phases per tube:
//   ON    (on_time):    the tube's anode is enabled, its digit's cathode selected.
//   BLANK (blank_time): all anodes off, so the anode voltage can decay before the cathode
//                       changes (prevents "ghost" digits on the next tube).
// At the end of BLANK the 4017 is reset and clocked forward to the next tube's digit, then that
// tube's anode is enabled.  Dark tubes still get their time slot, so brightness stays constant.
// ---------------------------------------------------------------------------------------------

bool IRAM_ATTR NixieClock::timer_isr_(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata,
                                      void *arg) {
  auto *self = static_cast<NixieClock *>(arg);
  uint32_t next_us;

  if (self->isr_anode_on_) {
    pin_off(self->all_anodes_mask_);
    self->isr_anode_on_ = false;
    next_us = self->blank_time_us_;
  } else {
    const uint8_t tube = (self->isr_tube_ + 1) % NUM_TUBES;
    self->isr_tube_ = tube;
    const uint8_t digit = self->digits_[tube];
    if (digit <= 9) {
      const uint32_t pw = self->pulse_width_us_;
      const uint8_t steps = self->cathode_map_[digit];
      // Reset -> Q0, then one rising CLK edge per step.
      pin_on(self->reset_mask_);
      esp_rom_delay_us(pw);
      pin_off(self->reset_mask_);
      esp_rom_delay_us(pw);
      for (uint8_t i = 0; i < steps; i++) {
        pin_on(self->clock_mask_);
        esp_rom_delay_us(pw);
        pin_off(self->clock_mask_);
        esp_rom_delay_us(pw);
      }
      pin_on(self->anode_mask_[tube]);
    }
    self->isr_anode_on_ = true;
    next_us = self->on_time_us_;
  }

  gptimer_alarm_config_t alarm{};
  alarm.alarm_count = next_us;
  alarm.reload_count = 0;
  alarm.flags.auto_reload_on_alarm = true;
  gptimer_set_alarm_action(timer, &alarm);
  return false;  // no task woken
}

// ---------------------------------------------------------------------------------------------
// User interface
// ---------------------------------------------------------------------------------------------

uint8_t NixieClock::effect_index_() const {
  return this->effect_ != nullptr ? this->effect_->index_or(EFFECT_NONE) : static_cast<size_t>(EFFECT_NONE);
}

uint8_t NixieClock::separator_index_() const {
  return this->separator_ != nullptr ? this->separator_->index_or(SEPARATOR_BLINK)
                                     : static_cast<size_t>(SEPARATOR_BLINK);
}

uint8_t NixieClock::led_level_() const {
  if (this->led_brightness_ == nullptr || !this->led_brightness_->has_state())
    return 0;
  return static_cast<uint8_t>(clamp(this->led_brightness_->state, 0.0f, 9.0f) + 0.5f);
}

void NixieClock::press_settings() {
  if (this->is_diagnostics()) {
    ESP_LOGD(TAG, "Settings pressed (ignored in diagnostics mode)");
    return;
  }
  this->last_button_ms_ = millis();
  // "Pressing Settings button will clear hard reset"
  this->time_lost_ = false;
  this->mode_ = static_cast<Mode>((this->mode_ + 1) % MODE_COUNT);
  ESP_LOGD(TAG, "Settings pressed -> mode %u", this->mode_);
}

void NixieClock::press_up() {
  if (this->is_diagnostics()) {
    ESP_LOGD(TAG, "Up pressed (ignored in diagnostics mode)");
    return;
  }
  this->last_button_ms_ = millis();
  switch (this->mode_) {
    case MODE_TIME:
      break;  // no function in time mode
    case MODE_HOUR:
    case MODE_MINUTE:
      this->adjust_time_(this->mode_);
      this->time_lost_ = false;
      break;
    case MODE_CLOCK:
      if (this->clock_mode_ != nullptr)
        this->clock_mode_->set_index_and_save(this->is_12_hour() ? 1 : 0);
      break;
    case MODE_LED:
      if (this->led_brightness_ != nullptr)
        this->led_brightness_->set_and_save((this->led_level_() + 1) % 10);
      break;
    case MODE_EFFECT:
      if (this->effect_ != nullptr)
        this->effect_->set_index_and_save((this->effect_index_() + 1) % this->effect_->size());
      break;
    case MODE_SEPARATOR:
      if (this->separator_ != nullptr)
        this->separator_->set_index_and_save((this->separator_index_() + 1) % this->separator_->size());
      break;
    default:
      break;
  }
}

void NixieClock::handle_up_repeat_(uint32_t now) {
  // Holding Up auto-repeats on the pages with large ranges.
  if (!this->up_held_)
    return;
  if (this->mode_ != MODE_HOUR && this->mode_ != MODE_MINUTE && this->mode_ != MODE_LED)
    return;
  if (static_cast<int32_t>(now - this->up_next_repeat_ms_) >= 0) {
    this->press_up();
    this->up_next_repeat_ms_ = now + this->repeat_interval_ms_;
  }
}

void NixieClock::adjust_time_(Mode mode) {
  // Adjust the system clock by a delta, so the date and time zone handling are untouched.
  // NOTE: when NTP is reachable, the next sync will override a manual change.
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (mode == MODE_HOUR) {
    tv.tv_sec += 3600;
  } else {
    ESPTime local = ESPTime::from_epoch_local(tv.tv_sec);
    // Advance the minute without carrying into the hour, and restart the seconds.
    int32_t delta = (local.minute == 59 ? -59 * 60 : 60) - local.second;
    tv.tv_sec += delta;
    tv.tv_usec = 0;
  }
  settimeofday(&tv, nullptr);
}

void NixieClock::start_slot_machine() {
  this->slot_running_ = true;
  this->slot_start_ms_ = millis();
  for (auto &offset : this->slot_offset_)
    offset = random_uint32() % 10;
}

void NixieClock::on_setting_changed() {
  this->last_led_level_ = -1;  // re-apply LED level on next loop
#ifdef USE_TIME_TIMEZONE
  if (this->timezone_ != nullptr)
    this->apply_timezone(this->timezone_->index_or(0));
#endif
}

#ifdef USE_TIME_TIMEZONE
void NixieClock::apply_timezone(size_t index) {
  if (index >= this->timezones_.size())
    return;
  time::set_global_tz(this->timezones_[index]);
}
#endif

void NixieClock::apply_led_() {
  if (this->led_output_ == nullptr)
    return;
  const bool display_on = this->display_switch_ == nullptr || this->display_switch_->state;
  // Show the LEDs while adjusting them or in diagnostics mode, even if the display is switched off.
  int level = (display_on || this->mode_ != MODE_TIME || this->is_diagnostics()) ? this->led_level_() : 0;
  if (level == this->last_led_level_)
    return;
  this->last_led_level_ = level;
  this->led_output_->set_level(level / 9.0f);
}

void NixieClock::loop() {
  const uint32_t now = millis();

#ifdef USE_NETWORK
  // Ask for the time as soon as the network is up (boot and every reconnect).  The SNTP client
  // starts before WiFi, so its first request fails and it would otherwise wait for its retry
  // timer (about 15 s or more) before trying again.
  const bool connected = network::is_connected();
  if (connected && !this->network_was_connected_)
    this->sync_time_now();
  this->network_was_connected_ = connected;
#endif

  const bool diag = this->is_diagnostics();
  if (diag != this->last_diagnostics_) {
    this->last_diagnostics_ = diag;
    ESP_LOGI(TAG, "Diagnostics mode %s", diag ? "ON" : "OFF");
    this->mode_ = MODE_TIME;  // leave any setting page
    this->slot_running_ = false;
    this->last_led_level_ = -1;
    if (!diag)
      this->diag_timeout_active_ = false;
  }
  // show_digits(..., timeout): back to the clock when the time is up.
  if (diag && this->diag_timeout_active_ && static_cast<int32_t>(now - this->diag_deadline_ms_) >= 0) {
    ESP_LOGI(TAG, "Custom digits timed out, back to the clock");
    this->diag_timeout_active_ = false;
    this->diagnostics_switch_->turn_off();
  }

  this->handle_up_repeat_(now);

  if (this->mode_ != MODE_TIME && now - this->last_button_ms_ >= this->setting_timeout_ms_) {
    ESP_LOGD(TAG, "Setting timeout, back to time mode");
    this->mode_ = MODE_TIME;
    this->last_led_level_ = -1;
  }

  this->update_display_(now);
  this->apply_led_();
}

void NixieClock::update_display_(uint32_t now) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const ESPTime t = ESPTime::from_epoch_local(tv.tv_sec);
  const uint32_t ms = tv.tv_usec / 1000;

  const bool h12 = this->is_12_hour();
  const bool pm = t.hour >= 12;
  uint8_t hour = t.hour;
  if (h12) {
    hour %= 12;
    if (hour == 0)
      hour = 12;
  }

  uint8_t d[NUM_TUBES];
  bool sep = false;

  if (this->is_diagnostics()) {
    // Diagnostics / custom digits: show the Diagnostic Digit entities, ignoring the display
    // switch, effects and the hard-reset blink.  Blink and separator follow their own selects.
    const uint8_t blink =
        this->diagnostic_blink_ != nullptr ? this->diagnostic_blink_->index_or(DIAG_BLINK_STEADY) : 0;
    const uint32_t phase = now % 1000;
    bool lit;
    switch (blink) {
      case DIAG_BLINK_1HZ:
        lit = phase < 500;
        break;
      case DIAG_BLINK_2HZ:
        lit = (now % 500) < 250;
        break;
      case DIAG_BLINK_DOUBLE:
        lit = phase < 150 || (phase >= 300 && phase < 450);
        break;
      default:
        lit = true;
        break;
    }
    for (uint8_t i = 0; i < NUM_TUBES; i++) {
      const NixieNumber *n = this->diagnostic_digits_[i];
      d[i] = n != nullptr ? n->digit_or_blank() : BLANK;
      if (!lit && (this->diag_blink_mask_ & (1U << i)))
        d[i] = BLANK;
    }
    const uint8_t sep_mode =
        this->diagnostic_separator_ != nullptr ? this->diagnostic_separator_->index_or(DIAG_SEPARATOR_OFF) : 0;
    sep = sep_mode == DIAG_SEPARATOR_ON || (sep_mode == DIAG_SEPARATOR_BLINK && phase < 500);
#ifdef USE_NIXIE_CONDITIONING
  } else if (this->mode_ == MODE_TIME && this->conditioning_step_(t, d)) {
    // Cathode conditioning (night window): conditioning_step_() filled in the digits.
    sep = false;
#endif
  } else if (this->mode_ == MODE_TIME) {
    // Tube 1: blank for 1-9 o'clock in 12 hour mode, always lit in 24 hour mode.
    d[0] = h12 ? (hour >= 10 ? 1 : BLANK) : hour / 10;
    d[1] = hour % 10;
    d[2] = t.minute / 10;
    d[3] = t.minute % 10;

    switch (this->separator_index_()) {
      case SEPARATOR_PM:
        sep = h12 && pm;
        break;
      case SEPARATOR_BLINK:
        sep = ms < 500;
        break;
      case SEPARATOR_BLINK_PM:
        if (h12 && pm) {
          sep = ms < 150 || (ms >= 300 && ms < 450);  // double blink
        } else {
          sep = ms < 500;
        }
        break;
      default:
        sep = false;
        break;
    }

    const uint8_t effect = this->effect_index_();

    // Slot machine on every minute change.
    if (t.minute != this->last_minute_) {
      if (this->last_minute_ >= 0 && effect == EFFECT_SLOT_MACHINE && !this->time_lost_)
        this->start_slot_machine();
      this->last_minute_ = t.minute;
    }
    if (this->slot_running_) {
      const uint32_t elapsed = now - this->slot_start_ms_;
      bool spinning = false;
      for (uint8_t i = 0; i < NUM_TUBES; i++) {
        if (elapsed < SLOT_FIRST_STOP_MS + i * SLOT_STAGGER_MS) {
          d[i] = (this->slot_offset_[i] + elapsed / SLOT_STEP_MS) % 10;
          spinning = true;
        }
      }
      this->slot_running_ = spinning;
    }

    // Hard reset: hour and minute digits blink until the time is set.
    if (this->time_lost_ && ms >= 500) {
      for (auto &digit : d)
        digit = BLANK;
    }

    // Effect 2: show the time for 2 seconds, then off for 8 seconds.
    if (effect == EFFECT_PULSE && !this->slot_running_ && (t.second % 10) >= 2) {
      for (auto &digit : d)
        digit = BLANK;
      sep = false;
    }

    if (this->display_switch_ != nullptr && !this->display_switch_->state) {
      for (auto &digit : d)
        digit = BLANK;
      sep = false;
    }
  } else {
    // Setting pages: tube 1 = page number, tube 2 blank, tubes 3-4 = value.
    uint8_t value = 0;
    switch (this->mode_) {
      case MODE_HOUR:
        value = hour;
        sep = h12 && pm;  // separator indicates PM while setting the hour
        break;
      case MODE_MINUTE:
        value = t.minute;
        break;
      case MODE_CLOCK:
        value = h12 ? 12 : 24;
        break;
      case MODE_LED:
        value = this->led_level_();
        break;
      case MODE_EFFECT:
        value = this->effect_index_();
        break;
      case MODE_SEPARATOR:
        value = this->separator_index_();
        break;
      default:
        break;
    }
    d[0] = this->mode_;
    d[1] = BLANK;
    d[2] = value / 10;
    d[3] = value % 10;
  }

  for (uint8_t i = 0; i < NUM_TUBES; i++)
    this->digits_[i] = d[i];

#ifdef USE_NIXIE_CONDITIONING
  this->account_(now, d);
#endif

  if (!this->separator_written_ || sep != this->separator_state_) {
    this->separator_pin_->digital_write(sep);
    this->separator_state_ = sep;
    this->separator_written_ = true;
  }
}

// ---------------------------------------------------------------------------------------------
// Custom digit display (Home Assistant API actions)
// ---------------------------------------------------------------------------------------------

/// Lower case, without spaces, so "Blink 1 Hz" == "blink1hz".
static std::string normalize_(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c != ' ' && c != '\t')
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

bool NixieClock::fail_(const char *msg) {
  this->last_error_ = msg;
  ESP_LOGW(TAG, "%s", msg);
  return false;
}

bool NixieClock::parse_blink_(const std::string &mode, uint8_t *index) {
  const std::string m = normalize_(mode);
  if (m == "steady" || m == "off" || m == "none" || m == "0") {
    *index = DIAG_BLINK_STEADY;
  } else if (m == "blink1hz" || m == "1hz" || m == "blink" || m == "slow" || m == "1") {
    *index = DIAG_BLINK_1HZ;
  } else if (m == "blink2hz" || m == "2hz" || m == "fast" || m == "2") {
    *index = DIAG_BLINK_2HZ;
  } else if (m == "doubleblink" || m == "double" || m == "3") {
    *index = DIAG_BLINK_DOUBLE;
  } else {
    return this->fail_("Invalid blink mode: use steady, blink 1 Hz, blink 2 Hz or double blink");
  }
  return true;
}

bool NixieClock::parse_separator_(const std::string &mode, uint8_t *index) {
  const std::string m = normalize_(mode);
  if (m == "off" || m == "0" || m == "false") {
    *index = DIAG_SEPARATOR_OFF;
  } else if (m == "on" || m == "1" || m == "true") {
    *index = DIAG_SEPARATOR_ON;
  } else if (m == "blink" || m == "blink1hz" || m == "2") {
    *index = DIAG_SEPARATOR_BLINK;
  } else {
    return this->fail_("Invalid separator mode: use off, on or blink");
  }
  return true;
}

bool NixieClock::parse_tubes_(const std::string &tubes, uint8_t *mask) {
  const std::string t = normalize_(tubes);
  if (t.empty() || t == "all") {
    *mask = 0x0F;
    return true;
  }
  uint8_t m = 0;
  for (char c : t) {
    if (c >= '1' && c <= '4') {
      m |= 1U << (c - '1');
    } else if (c != ',') {
      return this->fail_("Invalid tubes: list tube numbers 1-4 (1 = leftmost), e.g. \"34\", or leave empty for all");
    }
  }
  *mask = m;
  return true;
}

bool NixieClock::show_digits(const std::string &digits, const std::string &blink, const std::string &separator,
                             int32_t timeout_s) {
  if (this->diagnostics_switch_ == nullptr)
    return this->fail_("Diagnostics mode is not configured");

  // Validate everything first, so an invalid call changes nothing.
  if (digits.empty() || digits.size() > NUM_TUBES)
    return this->fail_("digits must be 1 to 4 characters: 0-9 lights a digit, space/-/_/. leaves a "
                       "tube dark (the IN-12A tube only has digits)");
  uint8_t d[NUM_TUBES]{BLANK, BLANK, BLANK, BLANK};
  const size_t offset = NUM_TUBES - digits.size();  // right-align
  for (size_t i = 0; i < digits.size(); i++) {
    const char c = digits[i];
    if (c >= '0' && c <= '9') {
      d[offset + i] = c - '0';
    } else if (c != ' ' && c != '-' && c != '_' && c != '.') {
      return this->fail_("digits must be 1 to 4 characters: 0-9 lights a digit, space/-/_/. leaves a "
                         "tube dark (the IN-12A tube only has digits)");
    }
  }
  uint8_t blink_index = 0;
  const bool set_blink = !normalize_(blink).empty();
  if (set_blink && !this->parse_blink_(blink, &blink_index))
    return false;
  uint8_t sep_index = 0;
  const bool set_sep = !normalize_(separator).empty();
  if (set_sep && !this->parse_separator_(separator, &sep_index))
    return false;
  if (timeout_s < 0 || timeout_s > 86400)
    return this->fail_("timeout must be 0 (no timeout) to 86400 seconds");

  // Apply.  Blank tubes get -1 ("tube off"), which is inside the number's -1..9 range, so the
  // entity shows a real value instead of "unknown".
  for (uint8_t i = 0; i < NUM_TUBES; i++) {
    if (this->diagnostic_digits_[i] != nullptr)
      this->diagnostic_digits_[i]->publish_state(d[i] == BLANK ? -1.0f : static_cast<float>(d[i]));
  }
  if (set_blink && this->diagnostic_blink_ != nullptr) {
    this->diagnostic_blink_->set_index_and_save(blink_index);
    this->diag_blink_mask_ = 0x0F;
  }
  if (set_sep && this->diagnostic_separator_ != nullptr)
    this->diagnostic_separator_->set_index_and_save(sep_index);
  this->diag_timeout_active_ = timeout_s > 0;
  this->diag_deadline_ms_ = millis() + static_cast<uint32_t>(timeout_s) * 1000U;
  if (!this->diagnostics_switch_->state)
    this->diagnostics_switch_->turn_on();
  this->last_error_.clear();
  ESP_LOGD(TAG, "show_digits \"%s\" (timeout %" PRId32 " s)", digits.c_str(), timeout_s);
  return true;
}

bool NixieClock::set_digit_blink(const std::string &mode, const std::string &tubes) {
  uint8_t index, mask;
  if (!this->parse_blink_(mode, &index) || !this->parse_tubes_(tubes, &mask))
    return false;
  if (this->diagnostic_blink_ != nullptr)
    this->diagnostic_blink_->set_index_and_save(index);
  this->diag_blink_mask_ = mask;
  this->last_error_.clear();
  return true;
}

bool NixieClock::set_digit_separator(const std::string &mode) {
  uint8_t index;
  if (!this->parse_separator_(mode, &index))
    return false;
  if (this->diagnostic_separator_ != nullptr)
    this->diagnostic_separator_->set_index_and_save(index);
  this->last_error_.clear();
  return true;
}

void NixieClock::clear_digits() {
  this->diag_timeout_active_ = false;
  if (this->diagnostics_switch_ != nullptr && this->diagnostics_switch_->state)
    this->diagnostics_switch_->turn_off();
}

bool NixieClock::set_colon_mode(const std::string &mode) {
  if (this->separator_ == nullptr)
    return this->fail_("Separator mode is not configured");
  const std::string m = normalize_(mode);
  int index = -1;
  if (!m.empty() && m[0] >= '0' && m[0] <= '3' && (m.size() == 1 || m[1] == '-')) {
    index = m[0] - '0';  // "2" or an option text like "2 - Blink every second"
  } else if (m == "off") {
    index = SEPARATOR_OFF;
  } else if (m == "pm" || m == "pmindicator") {
    index = SEPARATOR_PM;
  } else if (m == "blink") {
    index = SEPARATOR_BLINK;
  } else if (m == "blinkpm" || m == "doubleblink" || m == "double") {
    index = SEPARATOR_BLINK_PM;
  }
  if (index < 0 || static_cast<size_t>(index) >= this->separator_->size())
    return this->fail_("Invalid colon mode: use 0-3, off, pm, blink or blink pm");
  this->separator_->set_index_and_save(index);
  this->last_error_.clear();
  return true;
}

bool NixieClock::set_led_brightness(int32_t level) {
  if (this->led_brightness_ == nullptr)
    return this->fail_("LED brightness is not configured");
  if (level < 0 || level > 9)
    return this->fail_("LED brightness must be 0 to 9");
  this->led_brightness_->set_and_save(static_cast<float>(level));
  this->last_error_.clear();
  return true;
}

bool NixieClock::set_effect(const std::string &mode) {
  if (this->effect_ == nullptr)
    return this->fail_("Effect is not configured");
  const std::string m = normalize_(mode);
  int index = -1;
  if (!m.empty() && m[0] >= '0' && m[0] <= '2' && (m.size() == 1 || m[1] == '-')) {
    index = m[0] - '0';  // "1" or an option text like "1 - Slot machine"
  } else if (m == "none" || m == "off" || m == "noeffects") {
    index = EFFECT_NONE;
  } else if (m == "slotmachine" || m == "slot") {
    index = EFFECT_SLOT_MACHINE;
  } else if (m == "pulse" || m == "display2s,off8s") {
    index = EFFECT_PULSE;
  }
  if (index < 0 || static_cast<size_t>(index) >= this->effect_->size())
    return this->fail_("Invalid effect: use 0-2, none, slot machine or pulse");
  this->effect_->set_index_and_save(index);
  this->last_error_.clear();
  return true;
}

bool NixieClock::set_conditioning_enabled(bool enabled) {
#ifdef USE_NIXIE_CONDITIONING
  if (this->cond_switch_ != nullptr) {
    if (enabled) {
      this->cond_switch_->turn_on();
    } else {
      this->cond_switch_->turn_off();
    }
    this->last_error_.clear();
    return true;
  }
#endif
  return this->fail_("Cathode conditioning is not configured");
}

bool NixieClock::sync_time_now() {
  // Thread-safe: esp_sntp_restart() posts the restart to the lwIP task, which sends a request
  // immediately (with CONFIG_LWIP_SNTP_STARTUP_DELAY disabled).
  if (!esp_sntp_restart())
    return this->fail_("SNTP is not running");
  ESP_LOGI(TAG, "Requesting NTP time");
  this->last_error_.clear();
  return true;
}

bool NixieClock::set_display(bool on) {
  if (this->display_switch_ == nullptr)
    return this->fail_("Display switch is not configured");
  if (on) {
    this->display_switch_->turn_on();
  } else {
    this->display_switch_->turn_off();
  }
  this->last_error_.clear();
  return true;
}

// ---------------------------------------------------------------------------------------------
// Cathode conditioning (anti cathode poisoning)
//
// Rule for R|Z568M tubes: for every 60 s a tube is lit (any digit), every OTHER digit of that
// tube needs 0.2 s of glow.  account_() keeps a debt per tube and digit: lighting digit x for
// dt adds dt * 0.2/60 to the other nine digits and pays off dt of x's own debt.  During the
// night window conditioning_step_() lights the owed digits (each tube independently, the
// largest debt first) until every debt is below MIN_EXERCISE_MS, then the clock comes back.
// ---------------------------------------------------------------------------------------------

#ifdef USE_NIXIE_CONDITIONING
static constexpr float MIN_EXERCISE_MS = 200.0f;     ///< smaller debts are not worth a run
static constexpr uint32_t DEBT_SAVE_INTERVAL_MS = 3600UL * 1000UL;
static constexpr uint32_t REMAINING_PUBLISH_MS = 60UL * 1000UL;

bool NixieClock::in_conditioning_window_(const ESPTime &t) const {
  if (this->cond_start_ == nullptr || this->cond_end_ == nullptr || !this->cond_start_->has_state() ||
      !this->cond_end_->has_state())
    return false;
  const int now_m = t.hour * 60 + t.minute;
  const int start_m = this->cond_start_->hour * 60 + this->cond_start_->minute;
  const int end_m = this->cond_end_->hour * 60 + this->cond_end_->minute;
  if (start_m == end_m)
    return false;
  if (start_m < end_m)
    return now_m >= start_m && now_m < end_m;
  return now_m >= start_m || now_m < end_m;  // window across midnight, e.g. 23:00-05:00
}

bool NixieClock::conditioning_step_(const ESPTime &t, uint8_t d[NUM_TUBES]) {
  // A manual run (cond_forced_) always runs to completion: it ignores the time window, the
  // enable switch, the Display switch and an unset clock.  It only pauses while a setting page
  // or diagnostics mode is shown (this function is not called then).
  bool allowed = this->cond_forced_;
  if (!allowed) {
    const bool enabled = this->cond_switch_ == nullptr || this->cond_switch_->state;
    const bool display_on = this->display_switch_ == nullptr || this->display_switch_->state;
    const bool in_window = this->in_conditioning_window_(t);
    if (this->cond_stopped_ && !in_window)
      this->cond_stopped_ = false;  // stopped by hand: wait for the next window
    allowed = enabled && display_on && !this->time_lost_ && in_window && !this->cond_stopped_;
  }

  if (!allowed) {
    if (this->cond_active_) {
      ESP_LOGI(TAG, "Cathode conditioning paused, %.0f s left for the next window", this->remaining_s_());
      this->cond_active_ = false;
      this->save_debt_();
    }
    return false;
  }

  if (!this->cond_active_) {
    float max_owed = 0.0f;
    for (uint8_t i = 0; i < NUM_TUBES; i++) {
      for (uint8_t digit = 0; digit < 10; digit++)
        max_owed = std::max(max_owed, this->owed_ms_(i, digit));
    }
    if (max_owed < MIN_EXERCISE_MS) {
      this->cond_forced_ = false;
      return false;
    }
    this->cond_active_ = true;
    for (auto &digit : this->cond_digit_)
      digit = BLANK;
    ESP_LOGI(TAG, "Cathode conditioning started (%s), about %.0f s", this->cond_forced_ ? "manual" : "night window",
             this->remaining_s_());
    if (this->cond_remaining_ != nullptr)
      this->cond_remaining_->publish_state(this->remaining_s_());
  }

  bool any = false;
  for (uint8_t i = 0; i < NUM_TUBES; i++) {
    uint8_t &cur = this->cond_digit_[i];
    // Stay on a digit until it is paid off, then move to the largest remaining one.
    if (cur > 9 || this->owed_ms_(i, cur) <= 0.0f) {
      cur = BLANK;
      float best = MIN_EXERCISE_MS;
      for (uint8_t digit = 0; digit < 10; digit++) {
        const float owed = this->owed_ms_(i, digit);
        if (owed >= best) {
          best = owed;
          cur = digit;
        }
      }
    }
    d[i] = cur;  // tubes with nothing left to do stay dark
    any |= cur <= 9;
  }

  if (!any) {
    ESP_LOGI(TAG, "Cathode conditioning finished");
    this->cond_active_ = false;
    this->cond_forced_ = false;
    for (auto &tube : this->manual_ms_) {
      for (auto &ms : tube)
        ms = 0.0f;
    }
    this->save_debt_();
    if (this->cond_remaining_ != nullptr)
      this->cond_remaining_->publish_state(this->remaining_s_());
    return false;
  }
  return true;
}

void NixieClock::account_(uint32_t now, const uint8_t d[NUM_TUBES]) {
  uint32_t dt = now - this->last_account_ms_;
  this->last_account_ms_ = now;
  dt = std::min<uint32_t>(dt, 1000);  // ignore long stalls (boot, OTA)
  if (dt > 0) {
    const float owed = dt * this->cond_factor_;
    for (uint8_t i = 0; i < NUM_TUBES; i++) {
      const uint8_t shown = d[i];
      if (shown > 9)
        continue;  // dark tube: no wear, no debt
      float *debt = this->debt_.debt_ms[i];
      for (uint8_t digit = 0; digit < 10; digit++) {
        if (digit == shown) {
          debt[digit] = std::max(0.0f, debt[digit] - static_cast<float>(dt));
        } else {
          debt[digit] = std::min(this->cond_max_debt_ms_, debt[digit] + owed);
        }
      }
      float &manual = this->manual_ms_[i][shown];
      manual = std::max(0.0f, manual - static_cast<float>(dt));
      this->debt_dirty_ = true;
    }
  }

  if (this->debt_dirty_ && now - this->last_save_ms_ >= DEBT_SAVE_INTERVAL_MS)
    this->save_debt_();
  if (this->cond_remaining_ != nullptr && now - this->last_publish_ms_ >= REMAINING_PUBLISH_MS) {
    this->last_publish_ms_ = now;
    this->cond_remaining_->publish_state(this->remaining_s_());
  }
}

float NixieClock::remaining_s_() const {
  // Tubes run in parallel, so the run takes as long as the tube with the most to do.
  float worst = 0.0f;
  for (uint8_t i = 0; i < NUM_TUBES; i++) {
    float sum = 0.0f;
    for (uint8_t digit = 0; digit < 10; digit++) {
      const float owed = this->owed_ms_(i, digit);
      if (owed >= MIN_EXERCISE_MS)
        sum += owed;
    }
    worst = std::max(worst, sum);
  }
  return worst / 1000.0f;
}

void NixieClock::save_debt_() {
  this->last_save_ms_ = millis();
  if (!this->debt_dirty_)
    return;
  this->debt_pref_.save(&this->debt_);
  this->debt_dirty_ = false;
}

void NixieClock::start_conditioning() {
  const float owed_s = this->remaining_s_();
  // Full pass: every digit of every tube at least cond_manual_ms_, on top of what is owed.
  for (auto &tube : this->manual_ms_) {
    for (auto &ms : tube)
      ms = this->cond_manual_ms_;
  }
  this->cond_forced_ = true;
  this->cond_stopped_ = false;
  ESP_LOGI(TAG, "Cathode conditioning requested: %.0f s owed + %.1f s per digit, about %.0f s", owed_s,
           this->cond_manual_ms_ / 1000.0f, this->remaining_s_());
  if (this->cond_remaining_ != nullptr)
    this->cond_remaining_->publish_state(this->remaining_s_());
}

void NixieClock::stop_conditioning() {
  if (this->cond_active_ || this->cond_forced_)
    ESP_LOGI(TAG, "Cathode conditioning stopped, %.0f s still owed", this->remaining_s_());
  this->cond_active_ = false;
  this->cond_forced_ = false;
  this->cond_stopped_ = true;  // do not restart before the next night window
  for (auto &tube : this->manual_ms_) {
    for (auto &ms : tube)
      ms = 0.0f;
  }
  this->save_debt_();
  if (this->cond_remaining_ != nullptr)
    this->cond_remaining_->publish_state(this->remaining_s_());
}

void NixieClock::reset_conditioning() {
  ESP_LOGI(TAG, "Cathode conditioning debts cleared");
  this->debt_ = DebtStore{};
  for (auto &tube : this->manual_ms_) {
    for (auto &ms : tube)
      ms = 0.0f;
  }
  this->debt_dirty_ = true;
  this->cond_active_ = false;
  this->cond_forced_ = false;
  this->save_debt_();
  if (this->cond_remaining_ != nullptr)
    this->cond_remaining_->publish_state(0.0f);
}
#endif

void NixieClock::dump_config() {
  ESP_LOGCONFIG(TAG, "Nixie Clock:");
  LOG_PIN("  4017 RESET pin: ", this->reset_pin_);
  LOG_PIN("  4017 CLK pin: ", this->clock_pin_);
  LOG_PIN("  4017 ENA pin: ", this->clock_enable_pin_);
  for (uint8_t i = 0; i < NUM_TUBES; i++) {
    ESP_LOGCONFIG(TAG, "  Anode %u pin: GPIO%u", i + 1, this->anode_pins_[i]->get_pin());
  }
  LOG_PIN("  Separator pin: ", this->separator_pin_);
  ESP_LOGCONFIG(TAG,
                "  On time: %" PRIu32 " us, blank time: %" PRIu32 " us, 4017 pulse width: %" PRIu32 " us\n"
                "  Refresh rate: %.0f Hz",
                this->on_time_us_, this->blank_time_us_, this->pulse_width_us_,
                1e6f / (NUM_TUBES * (this->on_time_us_ + this->blank_time_us_)));
  ESP_LOGCONFIG(TAG, "  Diagnostics mode: %s", this->diagnostics_switch_ != nullptr ? "available" : "not configured");
#ifdef USE_NIXIE_CONDITIONING
  ESP_LOGCONFIG(TAG, "  Cathode conditioning: %.1f ms per digit per lit second, max debt %.0f s, %.0f s owed now",
                this->cond_factor_ * 1000.0f, this->cond_max_debt_ms_ / 1000.0f, this->remaining_s_());
#endif
  if (this->is_failed())
    ESP_LOGE(TAG, "  Multiplex timer could not be started!");
}

}  // namespace esphome::nixie_clock
