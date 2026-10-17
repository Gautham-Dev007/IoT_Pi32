# EinkHub – e-ink status display

Big, simple pages from the hub on an e-ink screen next to the Pi, with a joystick menu. The Pi
feeds it over USB and can update its firmware, so after the first setup you never need a laptop for it.

| Part | Notes |
| --- | --- |
| NUCLEO-U575ZI-Q | STM32U575 board; its ST-LINK USB port goes to the Pi (power, serial and programming in one cable) |
| CY8CKIT-028-EPD | 2.7" 264×176 e-ink shield on the Arduino headers |
| HW-504 joystick | optional: two analog axes plus a push switch |

## Wiring the HW-504

The shield uses every Arduino pin except D0 and D1, and all of A0–A5, so the two joystick axes go on
the ZIO pins in the row beside the Arduino pins. Their names (A6, A8) are **not printed on the board**. Find each pin by its header pin
number, or by the Arduino pin it sits beside. Each ZIO header has two rows. The pins are numbered
in pairs across the rows (1-2, 3-4, …), and pin 1 is marked on the board.

| HW-504 | Pin | Where |
| --- | --- | --- |
| GND | GND | any GND, e.g. CN10 pin 5 (beside D5) |
| +5V | **3V3** | the Arduino 3V3 pin, CN8 pin 7. **Not 5V**: the analog inputs take at most 3.3 V |
| VRx | A6 (PB1) | CN10 pin 7, beside D4 |
| VRy | A8 (PA1) | CN10 pin 11, beside D2 |
| SW | D0 (PG8) | the Arduino D0 pin (free on the shield; the Pi's serial link uses other pins) |

Plug the jumper wires in before seating the shield; the pins are hard to reach once it is on.
A7 (PC2) looks free but is not connected to the header on this board unless you change solder bridge SB53.

Without a joystick everything still works with the blue USER button. The board checks for the
joystick at power-on, so plug it in before the board starts (or press the black RESET button).

## Using it

| | Joystick | Blue button |
| --- | --- | --- |
| Pages | left / right: previous / next page<br>press: open the menu<br>hold: clean redraw | tap: next page<br>hold: clean redraw |
| Menu | up / down: move<br>right or press: choose<br>left: back<br>hold: close | tap: next item<br>hold: clean redraw |

Menu items:

- **Go to page**: pick a page from the list.
- **Auto-cycle**: off, 30 s, 1 min or 5 min.
- **Refresh from hub**: ask the Pi for fresh pages now.
- **Invert colours**: white on black.
- **Rotate joystick**: if "up" moves the wrong way, turn this until it matches how the joystick is mounted.
- **Clean screen**: a full refresh to clear ghosting.
- **About**: firmware version, joystick, hub version and addresses.
- **Close**.

The menu closes by itself after 45 s untouched. Settings changed on the board are saved on the
Pi and sent back after the board restarts or is updated.

## Set up on the Pi

Copy both folders to the Pi, then run the setup script:

```bash
scp -r pi eink_display <pi>:~/iothub-ota/
ssh -t <pi> bash iothub-ota/pi/setup-display.sh
```

This installs the `iothub-display` service, OpenOCD for flashing, and the bundled firmware
(`firmware/EinkHub-<version>.bin`). A brand-new board still runs ST's demo program, so flash it once:

```bash
iothub display flash
```

## Firmware updates

You can update the firmware from the dashboard or from the command line.

**On the dashboard:** go to Hub → E-ink display. "Install firmware" flashes the version bundled
with the hub. "Upload firmware" flashes any `.bin` you choose. The hub checks the file first: it
must be the right size and linked for this chip.

**On the Pi:**

| Command | |
| --- | --- |
| `iothub display` | connected?, firmware, joystick, settings, last update |
| `iothub display flash [file.bin]` | flash the bundled firmware, or a file |
| `iothub display build` | compile from `~/iothub-app/display/EinkHub` on the Pi, then offer to flash. The first run installs arduino-cli and the STM32 core (~1 GB, several minutes) |
| `iothub display set cycle\|invert\|rotate <value>` | same as the menu |
| `iothub display refresh` | new pages now |
| `iothub display pages` | print the pages without sending |
| `iothub display logs` | service log: refresh times, button and joystick events, flashing |

Flashing goes through the board's own ST-LINK with OpenOCD. Your Pi OS needs OpenOCD 0.12 or
newer for the STM32U5; on older versions the xpack OpenOCD from `iothub display build` is used. If OpenOCD fails, the Pi
copies the `.bin` onto the ST-LINK's USB drive (`NOD_U575ZI`) instead. Flashing takes under a
minute, and the screen keeps its last picture until the board restarts.

**From a laptop:** use Arduino IDE or arduino-cli with board `STMicroelectronics:stm32:Nucleo_144:pnum=NUCLEO_U575ZI_Q`
(STM32duino core) and the Adafruit GFX library.

```bash
arduino-cli compile --fqbn STMicroelectronics:stm32:Nucleo_144:pnum=NUCLEO_U575ZI_Q --output-dir build eink_display/EinkHub
scp build/EinkHub.ino.bin <pi>:/tmp/ && ssh <pi> iothub display flash /tmp/EinkHub.ino.bin
```

## Serial protocol

The protocol runs at 115200 baud, one line per command. The Pi sends each command and the board
answers `OK` or `ERR <reason>`. The full list is at the top of `EinkHub/EinkHub.ino`.

| Pi → board | |
| --- | --- |
| `HELLO` … `PAGE\|n\|title\|value\|unit\|line1\|line2` … `TREND\|n\|lo\|hi\|span\|points` … `COUNT\|n` … `END` | one batch of pages |
| `INFO\|line1\|line2\|line3` | About screen text |
| `CFG\|key\|value` | apply a saved setting: `cycle` (0/30/60/300), `invert` (0/1), `rotate` (0–3) |
| `VER` | answers `VER EinkHub <version> joy=<0\|1>` |

| Board → Pi | |
| --- | --- |
| `BOOT EinkHub <version>` | board started; the Pi resends settings, info and pages |
| `SET <key> <value>` | a setting changed in the menu |
| `REQ refresh` | Refresh from hub |
| `BUTTON <page>`, `REFRESH <full\|partial> <ms> <page>` | for the log |

The e-ink driver files (`mtb_e2271cs021_*`) are Infineon's, under the Apache 2.0 licence
included in the folder.
