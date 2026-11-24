# ESP32-C3 Super Mini variant

This variant uses an **ESP32-C3 Super Mini** in place of the MSP430G2x53. It is the same
firmware as the ESP-WROOM-32 version: the same custom component, front-panel interface, NTP and
web interface. Only the pin mapping and a few board settings differ.

* Configuration: [`nixie-clock-c3.yaml`](nixie-clock-c3.yaml)
* Operation, web interface and tuning: identical to the main [README.md](README.md)

## Can the C3 Super Mini do it? Yes

| Requirement                         | Needed                                  | ESP32-C3 Super Mini                                  |
|-------------------------------------|-----------------------------------------|------------------------------------------------------|
| GPIOs                               | 11: RES, CLK, ENA, A1–A4, COL, LED_PWM, S1, S2 | 13 usable: GPIO0–10, 20, 21 (2 spare)          |
| Hardware timer for multiplexing     | 1 general-purpose timer with interrupt  | 2 general-purpose timers                             |
| Fast GPIO writes from the interrupt | set/clear registers, GPIO0–31           | same registers; all C3 GPIOs are below 32            |
| PWM for the LED backlight           | 1 channel                               | LEDC, 6 channels                                     |
| Internal pull-ups for the buttons   | 2                                       | available on every GPIO                              |
| WiFi, NTP, web server, OTA          | yes                                     | yes (4 MB flash)                                     |
| Supply                              | 3.3 V from the socket's VCCB            | 3.3 V pin                                            |

The same firmware builds for the C3 without code changes: about 50 % flash and 33 % RAM. The
multiplexing interrupt is placed in IRAM, as on the WROOM-32 build.

The only real constraint is that the C3 has three **strapping pins** (GPIO2, GPIO8, GPIO9),
sampled at reset to choose the boot mode. Anything that pulls one of them low at reset can stop
the board from booting normally. The pin mapping below is chosen so that cannot happen.

## Wiring: MSP430 socket → ESP32-C3 Super Mini

The "Board label" column uses the names from `ESP32 C3 Super Mini Pinout.jpg`.

| MSP430 pin | MSP430 port | Net       | Function                              | C3 GPIO | Board label | Notes                       |
|-----------:|-------------|-----------|---------------------------------------|--------:|-------------|-----------------------------|
| 1          | DVCC        | VCCB      | Supply                                | –       | **3.3**     |                             |
| 20         | DVSS        | GND       | Ground                                | –       | G           |                             |
| 5          | P1.3        | RES       | 4017 RESET                            | 8       | D8 / SCK    | strapping pin, on-board LED |
| 6          | P1.4        | CLK       | 4017 CLOCK                            | 2       | D0 / A0     | strapping pin               |
| 7          | P1.5        | ENA       | 4017 clock enable (held low)          | 9       | D9 / MISO   | strapping pin, BOOT button  |
| 8          | P2.0        | A1B       | Rightmost tube (minute ones)          | 3       | D1 / A1     |                             |
| 9          | P2.1        | A2B       | Tube 3 from left (minute tens)        | 4       | D2 / A2     |                             |
| 10         | P2.2        | A3B       | Tube 2 from left (hour ones)          | 5       | D3 / A3     |                             |
| 11         | P2.3        | A4B       | Leftmost tube (hour tens)             | 6       | D4 / SDA    |                             |
| 12         | P2.4        | COL       | INS-1 separator neons                 | 7       | D5 / SCL    |                             |
| 13         | P2.5        | LED_PWM   | Backlight LEDs (PNP, active low)      | 10      | D10 / MOSI  |                             |
| 2          | P1.0        | S1        | Settings button (top), to GND         | 0       | ADC1-0      |                             |
| 4          | P1.2        | S2        | Up button (bottom), to GND            | 1       | ADC1-1      |                             |
| 16         | RST         | RST       | Reset                                 | –       | –           | not connected, see below    |
| 15         | P1.7        | VSENSE    | Mains sense for battery backup        | –       | –           | not used                    |
| 18, 19     | XOUT, XIN   | XOUT, XIN | 32.768 kHz crystal Q1                 | –       | –           | not used                    |
| 3          | P1.1        | P1.1 (J1) | Spare header J1                       | –       | –           | not used                    |
| 14, 17     | P1.6, TEST  | –         | –                                     | –       | –           | not connected               |

**Do not connect** the Super Mini's `5V` pin. GPIO20 (RX) and GPIO21 (TX) are left free.

### Why the 4017 signals are on the strapping pins

Each signal on the clock board loads its pin differently, and that decides which pins are safe
for it:

* **Separator and anode drivers.** COL and A1B–A4B drive NPN transistors with base or emitter
  resistors to GND. They would pull a strapping pin low at reset, so they are on ordinary GPIOs.
* **Buttons.** S1/S2 short their pin to GND when pressed. On a strapping pin, pressing a button
  during power-up could put the C3 into download mode, so they are on GPIO0/1.
* **4017 inputs.** RES, CLK and ENA go to CMOS inputs. These draw no current and do not pull
  the pin either way, so the strapping pins keep their board-level defaults at reset:
  * **GPIO9 (ENA)** is pulled high by the Super Mini's BOOT-button circuit, so the C3 always
    boots from flash. Holding ENA high at reset only stops the 4017 counting, which does no harm.
    Once running, the firmware drives ENA low (its normal state). Pressing the BOOT button while
    the clock runs also pulls ENA low, so it has no effect.
  * **GPIO8 (RES)** also drives the Super Mini's blue on-board LED. RES is low most of the time,
    so **that LED stays lit while the clock runs**. This is cosmetic and harmless.
  * **GPIO2 (CLK)** is only seen by the 4017 clock input.

### Reset

The MSP430's reset network (R15 47 kΩ / C1 2.2 nF on socket pin 16) is not needed. The Super Mini
has its own reset circuit and RST button, and no EN pin is brought out, so leave socket pin 16
unconnected.

## Power supply

The power notes in the main README apply here too. In short:

* The C3 runs from the clock's **VCCB** rail: LM1117-3.3, then the BAT46 diode D5. At WiFi
  currents it will probably see about 2.8–3.0 V, which is at or below the C3's specified
  3.0–3.6 V.
* The C3 draws somewhat less than the dual-core ESP32, which helps.
* Feeding the **3.3** pin bypasses the Super Mini's own regulator, which is intended.

The config sets WiFi TX power to **8.5 dB**, for two reasons:

* Many C3 Super Mini boards only connect reliably at low TX power, because of their small
  antenna and RF layout.
* Lower TX power means lower current peaks on VCCB.

If the WiFi signal is weak, raise `output_power` step by step (to 11, 13, 15 dB…). If you then
see resets or brownouts, go back down.

**Remove the backup coin cell (B1, CR2032).** With mains off, the C3 would try to run WiFi from
it, keep resetting on brownout and drain the cell. The time comes from NTP within seconds of
power-up anyway.

**USB-C while installed.** You can plug in USB-C to flash or read logs while the board sits in
the clock. The Super Mini's regulator then powers VCCB, and D4/D5 prevent back feeding.

## Building and flashing

1. Copy `secrets.yaml.example` to `secrets.yaml` if you have not already, and fill it in.
2. Build:

   ```sh
   esphome compile nixie-clock-c3.yaml
   ```

   On Windows, run this from PowerShell or cmd, not Git Bash/MSYS.
3. Flash the first time over USB-C: `esphome run nixie-clock-c3.yaml`. If the port does not show
   up or the upload fails, put the C3 into download mode: hold **BOOT**, tap **RST**, release
   **BOOT**, then flash again. After that, use OTA updates over WiFi.
4. Logs come out over the USB-C port (USB Serial/JTAG).

The device name is `nixie-clock-c3`, so the web interface is at `http://nixie-clock-c3.local/`.
To use the same name as the WROOM-32 build, change `name:` in the substitutions block.

## Differences from the ESP-WROOM-32 build

| | ESP-WROOM-32 (`nixie-clock.yaml`) | ESP32-C3 Super Mini (`nixie-clock-c3.yaml`) |
|---|---|---|
| Pin mapping | see README.md | table above (4017 signals on the strapping pins) |
| Socket pin 16 (RST) | wired to EN | not connected |
| WiFi TX power | 15 dB | 8.5 dB |
| Logs | UART0 via the DevKit's USB-UART chip | native USB Serial/JTAG |
| Hostname | `nixie-clock.local` | `nixie-clock-c3.local` |
| On-board LED | – | blue LED on GPIO8 stays lit (follows 4017 RESET) |

Everything else is identical: settings pages, button debounce and auto-repeat, effects,
separator modes, web entities, time zones and multiplex timing.
