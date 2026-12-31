# ESP32 / ESPHome firmware for the MSP430 Nixie v5 clock

Replacement firmware for the [MSP430 Nixie v5 Nixie clock kit](https://www.tindie.com/products/robg/msp430-nixie-clock-kit/). An ESP32 takes the place of the closed-source MSP430G2x53 in its DIP-20 socket. The rest of the circuit is not changed.

## Recommended board: ESP32-C3 Super Mini

Use the **ESP32-C3 Super Mini** first. It is the same firmware as the ESP-WROOM-32 build, but the small Super Mini board fits the physical space in the clock where a full-size DevKit does not, it uses USB-C with native USB Serial/JTAG logging, and it draws somewhat less current from the clock's supply rail. See [README-C3.md](README-C3.md) for the C3 wiring, power notes and build steps, and [`nixie-clock-c3.yaml`](nixie-clock-c3.yaml) for its configuration.

![ESP32-C3 Super Mini installed in the clock](Docs/ESP32%20C3%20Installed.jpg)

The ESP-WROOM-32 (for example an ESP32 DevKit) build in [`nixie-clock.yaml`](nixie-clock.yaml) remains as an alternative if you already have a DevKit and it fits your enclosure. Its wiring and build steps are in [Wiring: MSP430 socket → ESP32 (WROOM-32 alternative)](#wiring-msp430-socket--esp32-wroom-32-alternative) below. Both builds use the same custom component, front-panel interface, NTP and web interface; only the pin mapping and a few board settings differ. Both use the device name `nixie-clock`, so flash only one build at a time (or rename one in its `substitutions:` block).

Features (shared by both builds):

* **NTP time** with automatic daylight saving, time zone selectable from the web page
* **The original front-panel interface** from the [user guide](Docs/user%20guide.pdf): Settings/Up buttons, setting pages 1-6, 5 s timeout, blinking after a hard reset
* **Debounced buttons**: 30 ms on both edges, plus auto-repeat while Up is held on the hour, minute and LED pages
* **Web interface** (`http://nixie-clock.local/`) for all settings, a display on/off switch, a slot-machine test button and diagnostics
* **Flicker-free multiplexing** from a hardware-timer interrupt, independent of WiFi activity

## Reference documents

| Document | Contents |
|---|---|
| [MSP430 Nixie v5 schematic](Docs/MSP430%20Nixie%20v5%20schematic.pdf) | Circuit the firmware drives: 4017 cathode counter, anode drivers, separator neons, LED backlight, VCCB supply |
| [User guide](Docs/user%20guide.pdf) | Original front-panel operation: setting pages 1-6, timeout and hard-reset behaviour |
| [ESP32-C3 Super Mini pinout](Docs/ESP32%20C3%20Super%20Mini%20Pinout.jpg) | Board labels used in the C3 wiring table in [README-C3.md](README-C3.md) |
| [ESP32 DevKit pinout](Docs/ESP32_Pinout.jpg) | DevKit labels used in the WROOM-32 wiring table below |
| [ESP32-C3 installed](Docs/ESP32%20C3%20Installed.jpg) | Super Mini soldered into the clock, showing the fit in the available space |
| [Web interface screenshot](Docs/Web%20Screenshot.png) | ESPHome web page (C3 build): settings, diagnostics, log view and OTA update |
| [`Docs/secrets.yaml.example`](Docs/secrets.yaml.example) | Template for the `secrets.yaml` file (copy it to the repository root and fill it in) |

## Repository layout

```text
nixie-clock-c3.yaml            recommended: ESP32-C3 Super Mini configuration
nixie-clock.yaml               alternative: ESP-WROOM-32 / ESP32 DevKit configuration
components/nixie_clock/        custom ESPHome component (multiplexer, UI state machine, settings)
Docs/                          schematic, user guide, pinout images, installed photo, secrets template
```

## Power supply: please read

Both builds run from the same **VCCB** rail the MSP430 used: LM1117-3.3 → BAT46 Schottky diode (D5) → VCCB. That rail was designed for a microcontroller drawing about 1 mA. An ESP32 with WiFi on draws about 80–120 mA on average, with short peaks of 250 mA or more.

* At those currents the diode drops 0.3–0.5 V, so the ESP32 sees roughly **2.8–3.0 V**. Espressif specifies 3.0–3.6 V. Most ESP32s run fine at this voltage, but it is marginal. C8 (220 µF) smooths the WiFi current peaks.
* The firmware reduces the load where it can: the CPU runs at 160 MHz, and WiFi TX power is set to 8.5 dB on the C3 build and 15 dB on the WROOM-32 build.
* If you see random resets, brownout messages in the log, or WiFi dropouts, first lower `output_power` in the YAML you are using. If that is not enough, the board needs a hardware change outside the scope of this firmware, for example bypassing D5 or using a separate 3.3 V supply.
* The LM1117 now dissipates about an extra 0.1 A × (VIN − 3.3 V). If you run the clock from a high input voltage, check that it does not get too hot.

**Remove the backup coin cell (B1, CR2032).** It feeds VCCB through D4. With mains off, the ESP32 would try to run WiFi from it, keep resetting on brownout and drain the cell. The battery is not needed: NTP sets the time within seconds of power-up. Taking it out is not a circuit change.

**USB while installed.** You can plug in USB (USB-C on the Super Mini) with the ESP32 in the clock (D4/D5 prevent back feeding), for example to flash it or read the logs.

## Using the clock

The front panel works as described in the [user guide](Docs/user%20guide.pdf):

| Page | Tube 1 | Tubes 3-4 shows                 | Up button does                            |
|------|--------|---------------------------------|-------------------------------------------|
| Time | hour   | minutes                         | nothing                                   |
| 1    | 1      | hour (1-12, separator = PM, or 0-23) | +1 hour (hold to repeat)             |
| 2    | 2      | minute 00-59                    | +1 minute, seconds reset to 0 (hold to repeat) |
| 3    | 3      | 12 / 24                         | toggle 12/24 hour                         |
| 4    | 4      | LED brightness 00-09            | +1, wraps 9→0 (hold to repeat)            |
| 5    | 5      | cathode poisoning effect 00-02  | 0 none, 1 slot machine (every minute), 2 on 2 s / off 8 s |
| 6    | 6      | separator mode 00-03            | 0 off, 1 PM, 2 blink 1 Hz, 3 blink, double blink when PM |

* **Settings** (top button) moves to the next page. After page 6 it goes back to Time.
* With no button press for 5 s, the clock returns to Time mode.
* After a cold start without a valid time, the clock shows 12:00 (or 00:00) and the digits blink. The blinking stops when NTP syncs or when you press Settings.
* **NTP.** The clock requests the time as soon as WiFi connects, at power-up and after every WiFi reconnect, so it is set within a second or two of getting on the network. It then re-synchronizes every 4 hours (`update_interval` of the `sntp` time source), trying the three configured servers in turn. Each sync sets the clock immediately. **Sync Time Now** (or the `sync_time` action) forces a sync. The server lists differ per build: [`nixie-clock.yaml`](nixie-clock.yaml) uses `0.pool.ntp.org`, `1.pool.ntp.org` and `2.pool.ntp.org`; [`nixie-clock-c3.yaml`](nixie-clock-c3.yaml) uses a local server (`10.0.0.3`) plus `0.us.pool.ntp.org` and `1.us.pool.ntp.org` — replace the local address if it does not apply to your network.
* **NTP and manual setting.** When the network is reachable, NTP is the reference and the next sync undoes manual hour/minute changes. Manual setting is for running without WiFi.

### Web interface

Open `http://nixie-clock.local/` (or the IP address shown in your router). Settings changed on the web and with the buttons are the same settings, so either one updates the other. They are stored in flash and survive reboots.

[![ESPHome web interface](Docs/Web%20Screenshot%20Thumb.png)](Docs/Web%20Screenshot.png)

* **Clock Mode**: 12 hour / 24 hour
* **LED Brightness**: 0-9
* **Cathode Poisoning Prevention**: the 3 effects
* **Separator Mode**: the 4 modes
* **Time Zone**: the list in the YAML you are using, which you can edit (IANA names or POSIX strings). The boot default is `America/New_York` (US Eastern) on the WROOM-32 build and `America/Chicago` (US Central) on the C3 build.
* **Display**: turns the tubes, separator and LEDs off, for example at night
* **Run Slot Machine**: runs the effect once, which is also a quick test that every digit works
* **Diagnostics Mode** with **Diagnostic Digit 1-4** (1 = leftmost), **Diagnostic Blink** and **Diagnostic Separator**: while the switch is on, the tubes show the four digits instead of the time, with the chosen blink mode and separator. Each digit is `-1` (tube off) or `0`–`9` (show that digit). Use it to check each cathode of each tube, or from Home Assistant to show your own numbers (see below). The front-panel buttons are ignored while it is on. It is always off after a reboot, and its values are not saved.
* **Night Cathode Conditioning**, **Cathode Conditioning Start / End**, **Run Cathode Conditioning**, **Cathode Conditioning Remaining**: see [Cathode conditioning](#cathode-conditioning)
* **Log Level**: the most detailed messages shown in the log (USB/serial and the web page's log view): NONE, ERROR, WARN, INFO (default), DEBUG or VERBOSE. Saved in flash. Use DEBUG or VERBOSE when troubleshooting, for example VERBOSE to see WiFi scan results.
* **Restart**
* Diagnostics: button states, WiFi signal, uptime, IP address and ESPHome version (plus the reset reason on the C3 build while its WiFi debug logging is in place — see [README-C3.md](README-C3.md))

### Home Assistant

Add the clock under *Settings → Devices & services → ESPHome*. Every web-page entity shows up there and can be used in automations. The clock also provides these actions. Home Assistant calls them `esphome.<device>_<action>`, for example `esphome.nixie_clock_show_digits` (both builds use the device name `nixie-clock`). An action called with an invalid value fails with an error message and changes nothing.

| Action | Parameters | Does |
|---|---|---|
| `show_digits` | `digits` (required), `blink`, `separator`, `timeout` | Shows up to 4 characters instead of the time: `0`–`9` lights that digit; any other character (space, `-`, `_` or `.`) leaves the tube dark — the IN-12A tube only has digits, so nothing is displayed. Shorter strings are right-aligned (`"42"` shows as `  42`). `blink` and `separator` work as in the two actions below; leave them empty to keep the current mode. `timeout` > 0 returns to the clock after that many seconds. |
| `set_digit_blink` | `mode`, `tubes` | Blink mode of the shown digits: `steady`, `blink 1 Hz`, `blink 2 Hz` or `double blink`. `tubes` limits the blinking to some tubes, for example `"34"`; empty means all four. |
| `set_digit_separator` | `mode` | Separator neons while digits are shown: `off`, `on` or `blink`. |
| `clear_digits` | – | Goes back to the clock. |
| `set_colon_mode` | `mode` | The clock's colon (separator) mode, user-guide page 6: `0`–`3`, or `off`, `pm`, `blink`, `blink pm`. Saved in flash. |
| `set_led_brightness` | `level` | Backlight brightness 0–9, user-guide page 4. Saved in flash. |
| `set_display` | `state` | `true` / `false`: display (tubes, separator, LEDs) on or off, same as the **Display** switch. Saved in flash. |
| `sync_time` | – | Synchronizes the clock with NTP now. |
| `set_effect` | `mode` | Cathode poisoning prevention effect, user-guide page 5: `0` none, `1` slot machine every minute, `2` display 2 s / off 8 s (or `none`, `slot machine`, `pulse`). Saved in flash. |
| `set_cathode_conditioning` | `enabled` | `true` / `false`: turns the nightly [cathode conditioning](#cathode-conditioning) on or off, same as the **Night Cathode Conditioning** switch. Saved in flash. |
| `start_cathode_conditioning` | – | Starts a full manual conditioning pass now (every digit of every tube, plus anything owed), regardless of the night window and the Display switch, and runs it to completion. |
| `stop_cathode_conditioning` | – | Stops a running conditioning pass. |
| `reset_cathode_conditioning` | – | Clears the accumulated conditioning time, for example after replacing tubes. |

Example: show a 25-minute countdown target with the last two digits blinking, for 60 s:

```yaml
action: esphome.nixie_clock_show_digits
data:
  digits: "0025"
  blink: "blink 2 Hz"
  separator: "on"
  timeout: 60
```

Encryption: generate a key, put it in `secrets.yaml` as `api_encryption_key` and uncomment the `encryption:` lines in the `api:` block.

### Cathode conditioning

Nixie cathodes that stay unlit for long periods get "poisoned" and stop glowing evenly. The clock follows the R|Z568M guideline: **for every 60 s a tube is lit (whatever digit), every other digit of that tube needs 0.2 s of glow.**

* The firmware keeps track, per tube and per digit, of how much glow each digit is owed. Showing a digit pays off its own debt; dark time counts for nothing. The debts are saved in flash every hour and survive reboots.
* Between **Cathode Conditioning Start** and **End** (default 02:00–05:00, local time; a window past midnight such as 23:00–01:00 also works), the tubes light the owed digits, each tube on its own and the largest debt first. When everything is paid, the clock comes back for the rest of the window. If the window ends first, the rest is done the next night.
* As a guide: a tube left on one digit for 10 minutes owes each other digit 2 s. Over a day, the minute-tens tube never shows 6–9 and owes each of them about 4.8 min. The hour-tens tube owes the digits it never shows (2–9 in 12-hour mode, 3–9 in 24-hour mode). The other two tubes show every digit often enough to owe almost nothing. The tubes run in parallel; a simulated day gives a nightly run of about **20 min in 12-hour mode** and **38 min in 24-hour mode**, so keep the window at least that long.
* The nightly run does not start while **Display** is off, a setting page is open, Diagnostics Mode is on or the time is unknown. Turn **Night Cathode Conditioning** off to disable it.
* **Run Cathode Conditioning** (or the `start_cathode_conditioning` action) starts a **full manual pass** right away. Every digit of every tube glows for at least `manual_exercise_time` (default 5 s), plus whatever is owed, so a run takes at least 50 s even when nothing is owed. A manual run ignores the night window, the Night Cathode Conditioning switch, the Display switch and an unknown time, and runs until it is complete. Opening a setting page or Diagnostics Mode only pauses it.
* **Stop Cathode Conditioning** (or `stop_cathode_conditioning`) stops a manual or nightly run. Anything still owed is kept; a stopped nightly run does not restart until the next night.
* **Cathode Conditioning Remaining** shows how long the next (or current) run will take.
* Tuning, in the `cathode_conditioning:` block: `on_period` / `exercise_time` (the 60 s : 0.2 s ratio), `max_debt` (per-digit cap, default 15 min, which limits one night's run) and `manual_exercise_time`.

### Tuning

All of these are set in the `nixie_clock:` block of the YAML you are using.

* `on_time` / `blank_time` (default 2000 µs / 200 µs). Each tube is lit for `on_time`, then all anodes are off for `blank_time`. Raise `blank_time` if you see faint ghost digits; lower it for more brightness.
* `pulse_width` (default 2 µs): width of the 4017 RESET/CLK pulses.
* `setting_timeout` (default 5 s), `repeat_delay` (default 600 ms) and `repeat_interval` (default 150 ms): UI timing.
* Button debounce: the `delayed_on_off: 30ms` filters on the two button `binary_sensor`s.

## Wiring: MSP430 socket → ESP32 (WROOM-32 alternative)

The MSP430 signals come from the [schematic](Docs/MSP430%20Nixie%20v5%20schematic.pdf). The "DevKit label" column uses the names from the [ESP32 DevKit pinout](Docs/ESP32_Pinout.jpg).

![ESP32 DevKit pinout](Docs/ESP32_Pinout.jpg)

| MSP430 pin | MSP430 port | Net        | Function                                    | ESP32 GPIO | DevKit label |
|-----------:|-------------|------------|---------------------------------------------|-----------:|--------------|
| 1          | DVCC        | VCCB       | Supply                                      | –          | **3V3**      |
| 20         | DVSS        | GND        | Ground                                      | –          | GND          |
| 16         | RST         | RST        | Reset (R15/C1)                              | EN         | EN           |
| 2          | P1.0        | S1         | Settings button (top), to GND               | 27         | D27          |
| 4          | P1.2        | S2         | Up button (bottom), to GND                  | 13         | D13          |
| 5          | P1.3        | RES        | 4017 RESET                                  | 16         | RX2          |
| 6          | P1.4        | CLK        | 4017 CLOCK                                  | 17         | TX2          |
| 7          | P1.5        | ENA        | 4017 clock enable (held low)                | 18         | D18          |
| 8          | P2.0        | A1B        | Rightmost tube (minute ones)                | 19         | D19          |
| 9          | P2.1        | A2B        | Tube 3 from left (minute tens)              | 21         | D21          |
| 10         | P2.2        | A3B        | Tube 2 from left (hour ones)                | 22         | D22          |
| 11         | P2.3        | A4B        | Leftmost tube (hour tens)                   | 23         | D23          |
| 12         | P2.4        | COL        | INS-1 separator neons                       | 25         | D25          |
| 13         | P2.5        | LED_PWM    | Backlight LEDs (PNP, active low)            | 26         | D26          |
| 15         | P1.7        | VSENSE     | Mains sense for battery backup: not used    | –          | –            |
| 18, 19     | XOUT, XIN   | XOUT, XIN  | 32.768 kHz crystal Q1: not used             | –          | –            |
| 3          | P1.1        | P1.1 (J1)  | Spare header J1: not used                   | –          | –            |
| 14, 17     | P1.6, TEST  | –          | Not connected                               | –          | –            |

**Do not connect** the DevKit's `VIN`/`5V` pin.

About the pin choices:

* No ESP32 strapping pins are used (GPIO0, 2, 5, 12, 15), so the board always boots normally.
* GPIO16/17 are free on ESP-WROOM-32 modules. A WROVER module uses them for PSRAM; if you have one, move RES/CLK to other pins in the `substitutions:` block.
* The multiplexed pins (RES, CLK, A1B–A4B) must stay on GPIO0–31 because the interrupt routine writes the GPIO registers directly. The component checks this when it validates the config.
* There is no battery backup: the time comes from NTP every time the clock powers up. VSENSE and the crystal were only needed for battery timekeeping on the MSP430.

The cathode wiring was traced from the schematic: 4017 Q0..Q9 → T1..T10 → cathodes 0..9, so `cathode_map` defaults to identity. If a tube ever shows the wrong digits, change `cathode_map` in [`nixie-clock.yaml`](nixie-clock.yaml) (list index = digit, value = 4017 output number).

**Tube order.** On the PCB the anode drivers run right to left: A1B lights the rightmost tube and A4B the leftmost (tested on hardware; the schematic doesn't show it). `anode_pins` in the YAML is listed **left to right**, so it reads `[a4, a3, a2, a1]`. "Diagnostic Digit 1" is the leftmost tube. If your board ever shows the digits reversed, reverse that list. The wiring does not change.

## Building and flashing (WROOM-32)

1. Install ESPHome (`pip install esphome`), or use an existing installation.
2. Copy [`Docs/secrets.yaml.example`](Docs/secrets.yaml.example) to `secrets.yaml` in the repository root and fill in your WiFi credentials and passwords.
3. Build:

   ```sh
   esphome compile nixie-clock.yaml
   ```

   On Windows, run this from PowerShell or cmd. ESP-IDF refuses to install from Git Bash/MSYS.
4. Flash the first time over USB: `esphome run nixie-clock.yaml`. After that, updates can go over WiFi (OTA).
5. If the clock cannot connect to WiFi, it opens an access point called "Nixie Clock Setup", with a captive portal where you enter the WiFi credentials.

## Differences from the original firmware

* Time comes from NTP. The manual hour/minute pages still work, but NTP overrides them at the next sync.
* Holding Up auto-repeats on the hour, minute and LED pages.
* Slot machine (effect 1) runs on every minute change.
* Added the web interface, time zone selection and the display on/off switch.
* Added Home Assistant control (custom digits, colon mode, LED brightness) and night-time cathode conditioning.
* J1 (P1.1) is not used.
