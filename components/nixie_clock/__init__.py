"""ESPHome component driving the MSP430 Nixie v5 clock board from an ESP32."""

from esphome import pins
import esphome.codegen as cg
from esphome.components import binary_sensor, datetime, number, output, select, sensor, switch
from esphome.components import time as time_
import esphome.config_validation as cv
from esphome.const import (
    CONF_ID,
    CONF_INITIAL_OPTION,
    CONF_INITIAL_VALUE,
    CONF_NUMBER,
    CONF_TIME_ID,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_SECOND,
)
from esphome.core import CORE

CODEOWNERS = []
DEPENDENCIES = ["time"]
AUTO_LOAD = ["select", "number", "switch", "sensor"]

nixie_ns = cg.esphome_ns.namespace("nixie_clock")
NixieClock = nixie_ns.class_("NixieClock", cg.Component)
NixieSelect = nixie_ns.class_("NixieSelect", select.Select)
NixieNumber = nixie_ns.class_("NixieNumber", number.Number)
NixieSwitch = nixie_ns.class_("NixieSwitch", switch.Switch)

CONF_RESET_PIN = "reset_pin"
CONF_CLOCK_PIN = "clock_pin"
CONF_CLOCK_ENABLE_PIN = "clock_enable_pin"
CONF_ANODE_PINS = "anode_pins"
CONF_SEPARATOR_PIN = "separator_pin"
CONF_LED_OUTPUT = "led_output"
CONF_SETTINGS_BUTTON = "settings_button"
CONF_UP_BUTTON = "up_button"
CONF_CATHODE_MAP = "cathode_map"
CONF_ON_TIME = "on_time"
CONF_BLANK_TIME = "blank_time"
CONF_PULSE_WIDTH = "pulse_width"
CONF_SETTING_TIMEOUT = "setting_timeout"
CONF_REPEAT_DELAY = "repeat_delay"
CONF_REPEAT_INTERVAL = "repeat_interval"
CONF_CLOCK_MODE = "clock_mode"
CONF_LED_BRIGHTNESS = "led_brightness"
CONF_EFFECT = "effect"
CONF_SEPARATOR_MODE = "separator_mode"
CONF_DISPLAY = "display"
CONF_TIMEZONE = "timezone"
CONF_TIMEZONES = "timezones"
CONF_DIAGNOSTICS = "diagnostics"
CONF_DIGITS = "digits"
CONF_BLINK = "blink"
CONF_SEPARATOR = "separator"
CONF_CATHODE_CONDITIONING = "cathode_conditioning"
CONF_START_TIME = "start_time"
CONF_END_TIME = "end_time"
CONF_ON_PERIOD = "on_period"
CONF_EXERCISE_TIME = "exercise_time"
CONF_MAX_DEBT = "max_debt"
CONF_MANUAL_EXERCISE_TIME = "manual_exercise_time"
CONF_REMAINING = "remaining"

# Same order as the DiagBlink / DiagSeparator enums in nixie_clock.h.
DIAG_BLINK_OPTIONS = ["Steady", "Blink 1 Hz", "Blink 2 Hz", "Double blink"]
DIAG_SEPARATOR_OPTIONS = ["Off", "On", "Blink"]

# Each diagnostic digit is -1 (tube off / blank) or 0-9 (show that digit).
_diagnostic_digit_schema = number.number_schema(NixieNumber, icon="mdi:numeric").extend(
    {cv.Optional(CONF_INITIAL_VALUE, default=0): cv.int_range(min=-1, max=9)}
)

# Diagnostics mode switch (not restored: always off after boot) plus one number per tube
# (-1 = tube off, 0-9 = show that digit).
_diagnostics_schema = switch.switch_schema(
    NixieSwitch,
    icon="mdi:test-tube",
    default_restore_mode="ALWAYS_OFF",
).extend(
    {
        cv.Optional(
            CONF_DIGITS,
            default=[{"name": f"Diagnostic Digit {i + 1}"} for i in range(4)],
        ): cv.All(cv.ensure_list(_diagnostic_digit_schema), cv.Length(min=4, max=4)),
        cv.Optional(
            CONF_BLINK, default={"name": "Diagnostic Blink"}
        ): select.select_schema(NixieSelect, icon="mdi:flash"),
        cv.Optional(
            CONF_SEPARATOR, default={"name": "Diagnostic Separator"}
        ): select.select_schema(NixieSelect, icon="mdi:dots-vertical"),
    }
)

# Option texts are listed in the same order as the numeric values of the user guide.
CLOCK_MODE_OPTIONS = ["12 hour", "24 hour"]
EFFECT_OPTIONS = [
    "0 - No effects",
    "1 - Slot machine",
    "2 - Display 2 s, off 8 s",
]
SEPARATOR_OPTIONS = [
    "0 - Off",
    "1 - PM indicator (12 h)",
    "2 - Blink every second",
    "3 - Blink, double blink when PM",
]


def _setting_select(name, icon, options, default):
    return select.select_schema(NixieSelect, icon=icon).extend(
        {
            cv.Optional(CONF_INITIAL_OPTION, default=default): cv.one_of(
                *options, string=True
            ),
        }
    ), {"name": name}


def _validate_mux_pin(value):
    # The ISR drives these pins through the GPIO_OUT_W1TS/W1TC registers, which only cover 0..31.
    if value[CONF_NUMBER] > 31:
        raise cv.Invalid(
            "Multiplexed pins (4017 reset/clock and anodes) must be GPIO0..GPIO31"
        )
    return value


MUX_PIN_SCHEMA = cv.All(pins.internal_gpio_output_pin_schema, _validate_mux_pin)


def _timezone_select_schema(value):
    schema = select.select_schema(NixieSelect, icon="mdi:earth").extend(
        {
            cv.Required(CONF_TIMEZONES): cv.All(
                cv.Schema({cv.string_strict: time_.validate_tz}), cv.Length(min=1)
            ),
            cv.Optional(CONF_INITIAL_OPTION): cv.string_strict,
        }
    )
    value = schema(value)
    names = list(value[CONF_TIMEZONES])
    if CONF_INITIAL_OPTION not in value:
        value[CONF_INITIAL_OPTION] = names[0]
    elif value[CONF_INITIAL_OPTION] not in names:
        raise cv.Invalid(
            f"initial_option '{value[CONF_INITIAL_OPTION]}' must be one of {names}",
            path=[CONF_INITIAL_OPTION],
        )
    return value


# Night-time cathode conditioning (anti cathode poisoning).  Default ratio from the R|Z568M
# recommendation: for every 60 s a digit is lit, each other digit of that tube glows 0.2 s.
_conditioning_schema = switch.switch_schema(
    NixieSwitch,
    icon="mdi:weather-night",
    default_restore_mode="RESTORE_DEFAULT_ON",
).extend(
    {
        cv.Required(CONF_START_TIME): cv.use_id(datetime.TimeEntity),
        cv.Required(CONF_END_TIME): cv.use_id(datetime.TimeEntity),
        cv.Optional(CONF_ON_PERIOD, default="60s"): cv.positive_not_null_time_period,
        cv.Optional(CONF_EXERCISE_TIME, default="200ms"): cv.positive_not_null_time_period,
        # Upper limit of the debt of one digit, which bounds the length of one night's run.
        cv.Optional(CONF_MAX_DEBT, default="15min"): cv.positive_not_null_time_period,
        # A manual run (button / API) lights every digit of every tube at least this long.
        cv.Optional(CONF_MANUAL_EXERCISE_TIME, default="5s"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(milliseconds=200), max=cv.TimePeriod(minutes=10)),
        ),
        cv.Optional(CONF_REMAINING): sensor.sensor_schema(
            unit_of_measurement=UNIT_SECOND,
            icon="mdi:timer-sand",
            accuracy_decimals=0,
            state_class=STATE_CLASS_MEASUREMENT,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ),
    }
)

_clock_mode_schema, _clock_mode_default = _setting_select(
    "Clock Mode", "mdi:hours-24", CLOCK_MODE_OPTIONS, "12 hour"
)
_effect_schema, _effect_default = _setting_select(
    "Cathode Poisoning Prevention", "mdi:slot-machine", EFFECT_OPTIONS, EFFECT_OPTIONS[0]
)
_separator_schema, _separator_default = _setting_select(
    "Separator Mode", "mdi:dots-vertical", SEPARATOR_OPTIONS, SEPARATOR_OPTIONS[2]
)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(NixieClock),
            cv.GenerateID(CONF_TIME_ID): cv.use_id(time_.RealTimeClock),
            # --- hardware ---
            cv.Required(CONF_RESET_PIN): MUX_PIN_SCHEMA,
            cv.Required(CONF_CLOCK_PIN): MUX_PIN_SCHEMA,
            cv.Optional(CONF_CLOCK_ENABLE_PIN): pins.gpio_output_pin_schema,
            # Anode pins listed LEFT to RIGHT as seen from the front (tube 1 = leftmost).
            cv.Required(CONF_ANODE_PINS): cv.All(
                cv.ensure_list(MUX_PIN_SCHEMA), cv.Length(min=4, max=4)
            ),
            cv.Required(CONF_SEPARATOR_PIN): pins.gpio_output_pin_schema,
            cv.Required(CONF_LED_OUTPUT): cv.use_id(output.FloatOutput),
            cv.Required(CONF_SETTINGS_BUTTON): cv.use_id(binary_sensor.BinarySensor),
            cv.Required(CONF_UP_BUTTON): cv.use_id(binary_sensor.BinarySensor),
            # digit -> 4017 output (Qn).  Identity on the v5 board: Q0..Q9 -> T1..T10 -> 0..9.
            cv.Optional(CONF_CATHODE_MAP, default=list(range(10))): cv.All(
                cv.ensure_list(cv.int_range(min=0, max=9)), cv.Length(min=10, max=10)
            ),
            # --- multiplex timing ---
            cv.Optional(
                CONF_ON_TIME, default="2000us"
            ): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(min=cv.TimePeriod(microseconds=200), max=cv.TimePeriod(milliseconds=10)),
            ),
            cv.Optional(
                CONF_BLANK_TIME, default="200us"
            ): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(min=cv.TimePeriod(microseconds=20), max=cv.TimePeriod(milliseconds=5)),
            ),
            cv.Optional(
                CONF_PULSE_WIDTH, default="2us"
            ): cv.All(
                cv.positive_time_period_microseconds,
                cv.Range(min=cv.TimePeriod(microseconds=1), max=cv.TimePeriod(microseconds=20)),
            ),
            # --- user interface ---
            cv.Optional(
                CONF_SETTING_TIMEOUT, default="5s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_REPEAT_DELAY, default="600ms"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_REPEAT_INTERVAL, default="150ms"
            ): cv.positive_time_period_milliseconds,
            # --- settings entities (shown in the web interface) ---
            cv.Optional(CONF_CLOCK_MODE, default=_clock_mode_default): _clock_mode_schema,
            cv.Optional(
                CONF_LED_BRIGHTNESS, default={"name": "LED Brightness"}
            ): number.number_schema(NixieNumber, icon="mdi:led-on").extend(
                {cv.Optional(CONF_INITIAL_VALUE, default=9): cv.int_range(min=0, max=9)}
            ),
            cv.Optional(CONF_EFFECT, default=_effect_default): _effect_schema,
            cv.Optional(
                CONF_SEPARATOR_MODE, default=_separator_default
            ): _separator_schema,
            cv.Optional(CONF_DISPLAY, default={"name": "Display"}): switch.switch_schema(
                NixieSwitch,
                icon="mdi:numeric",
                default_restore_mode="RESTORE_DEFAULT_ON",
            ),
            cv.Optional(CONF_TIMEZONE): _timezone_select_schema,
            cv.Optional(
                CONF_DIAGNOSTICS, default={"name": "Diagnostics Mode"}
            ): _diagnostics_schema,
            cv.Optional(CONF_CATHODE_CONDITIONING): _conditioning_schema,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
)


def _emit_parsed_timezone(var, posix_tz):
    """Add a pre-parsed timezone to the clock, mirroring esphome.components.time."""
    from aioesphomeapi.posix_tz import parse_posix_tz

    parsed = parse_posix_tz(posix_tz)
    cg.add(cg.RawStatement("{"))
    cg.add(cg.RawExpression("time::ParsedTimezone tz{}"))
    cg.add(cg.RawExpression(f"tz.std_offset_seconds = {parsed.std_offset_seconds}"))
    cg.add(cg.RawExpression(f"tz.dst_offset_seconds = {parsed.dst_offset_seconds}"))
    for prefix, rule in (("tz.dst_start", parsed.dst_start), ("tz.dst_end", parsed.dst_end)):
        cg.add(cg.RawExpression(f"{prefix}.time_seconds = {rule.time_seconds}"))
        cg.add(cg.RawExpression(f"{prefix}.day = {rule.day}"))
        cg.add(
            cg.RawExpression(
                f"{prefix}.type = time::DSTRuleType({int(rule.type)})"
            )
        )
        cg.add(cg.RawExpression(f"{prefix}.month = {rule.month}"))
        cg.add(cg.RawExpression(f"{prefix}.week = {rule.week}"))
        cg.add(cg.RawExpression(f"{prefix}.day_of_week = {rule.day_of_week}"))
    cg.add(var.add_timezone(cg.RawExpression("tz")))
    cg.add(cg.RawStatement("}"))


async def _new_setting_select(parent, config, options):
    sel = await select.new_select(config, options=options)
    cg.add(sel.set_parent(parent))
    cg.add(sel.set_initial_index(options.index(config[CONF_INITIAL_OPTION])))
    return sel


async def to_code(config):
    if CORE.is_esp32:
        from esphome.components.esp32 import (
            add_idf_sdkconfig_option,
            include_builtin_idf_component,
        )

        # The multiplexer runs from a general purpose timer interrupt.
        include_builtin_idf_component("esp_driver_gptimer")
        # Keep multiplexing while the flash cache is disabled (settings saves, OTA). Otherwise
        # one tube would stay lit for the whole flash operation and visibly flash.
        add_idf_sdkconfig_option("CONFIG_GPTIMER_ISR_CACHE_SAFE", True)
        add_idf_sdkconfig_option("CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM", True)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_time(await cg.get_variable(config[CONF_TIME_ID])))
    cg.add(var.set_reset_pin(await cg.gpio_pin_expression(config[CONF_RESET_PIN])))
    cg.add(var.set_clock_pin(await cg.gpio_pin_expression(config[CONF_CLOCK_PIN])))
    if CONF_CLOCK_ENABLE_PIN in config:
        cg.add(
            var.set_clock_enable_pin(
                await cg.gpio_pin_expression(config[CONF_CLOCK_ENABLE_PIN])
            )
        )
    for i, pin_conf in enumerate(config[CONF_ANODE_PINS]):
        cg.add(var.set_anode_pin(i, await cg.gpio_pin_expression(pin_conf)))
    cg.add(var.set_separator_pin(await cg.gpio_pin_expression(config[CONF_SEPARATOR_PIN])))
    cg.add(var.set_led_output(await cg.get_variable(config[CONF_LED_OUTPUT])))
    cg.add(var.set_settings_button(await cg.get_variable(config[CONF_SETTINGS_BUTTON])))
    cg.add(var.set_up_button(await cg.get_variable(config[CONF_UP_BUTTON])))
    for digit, q_output in enumerate(config[CONF_CATHODE_MAP]):
        cg.add(var.set_cathode_map(digit, q_output))

    cg.add(var.set_on_time_us(config[CONF_ON_TIME].total_microseconds))
    cg.add(var.set_blank_time_us(config[CONF_BLANK_TIME].total_microseconds))
    cg.add(var.set_pulse_width_us(config[CONF_PULSE_WIDTH].total_microseconds))
    cg.add(var.set_setting_timeout_ms(config[CONF_SETTING_TIMEOUT].total_milliseconds))
    cg.add(var.set_repeat_delay_ms(config[CONF_REPEAT_DELAY].total_milliseconds))
    cg.add(var.set_repeat_interval_ms(config[CONF_REPEAT_INTERVAL].total_milliseconds))

    sel = await _new_setting_select(var, config[CONF_CLOCK_MODE], CLOCK_MODE_OPTIONS)
    cg.add(var.set_clock_mode_select(sel))
    sel = await _new_setting_select(var, config[CONF_EFFECT], EFFECT_OPTIONS)
    cg.add(var.set_effect_select(sel))
    sel = await _new_setting_select(var, config[CONF_SEPARATOR_MODE], SEPARATOR_OPTIONS)
    cg.add(var.set_separator_select(sel))

    num = await number.new_number(
        config[CONF_LED_BRIGHTNESS], min_value=0, max_value=9, step=1
    )
    cg.add(num.set_parent(var))
    cg.add(num.set_initial_value(config[CONF_LED_BRIGHTNESS][CONF_INITIAL_VALUE]))
    cg.add(var.set_led_brightness_number(num))

    sw = await switch.new_switch(config[CONF_DISPLAY])
    cg.add(sw.set_parent(var))
    cg.add(var.set_display_switch(sw))

    diag_conf = config[CONF_DIAGNOSTICS]
    sw = await switch.new_switch(diag_conf)
    cg.add(sw.set_parent(var))
    cg.add(var.set_diagnostics_switch(sw))
    for tube, digit_conf in enumerate(diag_conf[CONF_DIGITS]):
        # -1 turns the tube off (blank); 0-9 show that digit.
        num = await number.new_number(digit_conf, min_value=-1, max_value=9, step=1)
        cg.add(num.set_parent(var))
        cg.add(num.set_initial_value(digit_conf[CONF_INITIAL_VALUE]))
        cg.add(num.set_persist(False))
        cg.add(var.set_diagnostic_digit_number(tube, num))
    for key, options, setter in (
        (CONF_BLINK, DIAG_BLINK_OPTIONS, var.set_diagnostic_blink_select),
        (CONF_SEPARATOR, DIAG_SEPARATOR_OPTIONS, var.set_diagnostic_separator_select),
    ):
        sel = await select.new_select(diag_conf[key], options=options)
        cg.add(sel.set_parent(var))
        cg.add(sel.set_persist(False))
        cg.add(setter(sel))

    if cond_conf := config.get(CONF_CATHODE_CONDITIONING):
        cg.add_define("USE_NIXIE_CONDITIONING")
        sw = await switch.new_switch(cond_conf)
        cg.add(sw.set_parent(var))
        cg.add(var.set_conditioning_switch(sw))
        cg.add(
            var.set_conditioning_window(
                await cg.get_variable(cond_conf[CONF_START_TIME]),
                await cg.get_variable(cond_conf[CONF_END_TIME]),
            )
        )
        cg.add(
            var.set_conditioning_ratio(
                cond_conf[CONF_ON_PERIOD].total_milliseconds,
                cond_conf[CONF_EXERCISE_TIME].total_milliseconds,
            )
        )
        cg.add(var.set_conditioning_max_debt_ms(cond_conf[CONF_MAX_DEBT].total_milliseconds))
        cg.add(
            var.set_conditioning_manual_ms(
                cond_conf[CONF_MANUAL_EXERCISE_TIME].total_milliseconds
            )
        )
        if rem_conf := cond_conf.get(CONF_REMAINING):
            sens = await sensor.new_sensor(rem_conf)
            cg.add(var.set_conditioning_remaining_sensor(sens))

    if tz_conf := config.get(CONF_TIMEZONE):
        cg.add_define("USE_TIME_TIMEZONE")
        names = list(tz_conf[CONF_TIMEZONES])
        sel = await select.new_select(tz_conf, options=names)
        cg.add(sel.set_parent(var))
        cg.add(sel.set_initial_index(names.index(tz_conf[CONF_INITIAL_OPTION])))
        cg.add(var.set_timezone_select(sel))
        for posix_tz in tz_conf[CONF_TIMEZONES].values():
            _emit_parsed_timezone(var, posix_tz)
