# EinkHub – e-ink status display

Big, simple pages from the hub on an e-ink screen next to the Pi, driven by the board's blue
button, with nothing else to wire. The Pi feeds it over USB and can update its firmware, so after
the first setup you never need a laptop for it.

| Part | Notes |
| --- | --- |
| NUCLEO-U575ZI-Q | STM32U575 board; its ST-LINK USB port goes to the Pi (power, serial and programming in one cable) |
| CY8CKIT-028-EPD | 2.7" 264×176 e-ink shield on the Arduino headers |

## Pages

- **Home**: every node on one screen: name, place and board, temperature and humidity (%RH). The node
  with an open alert is shown inverted, and the bottom line says what's wrong.
- **One page per node**: big temperature and humidity in %RH, a chip/sensor tag (for example
  "ESP8266 DHT11"), today's low and high, and the 24-hour trend. If that node has an alert, a black
  banner under the title says what it is and for how long.
- **Pi hub**: CPU temperature, CPU, memory, SD card, uptime, readings stored and the hub's address.

## The blue button

| | Tap | Double-tap | Hold (about 0.7 s) |
| --- | --- | --- | --- |
| Pages | next page | previous page | open the menu |
| Menu and page list | next item | back | choose |
| About | back | back | back |

A hold reacts while you are still pressing, so let go when the screen changes. The footer of each
menu screen shows the same hints.

Menu items:

- **Go to page**: pick a page from the list.
- **Auto-cycle**: off, 30 s, 1 min or 5 min.
- **Refresh from hub**: ask the Pi for fresh pages now.
- **Invert colours**: white on black.
- **Clean screen**: clear the panel to white and redraw.
- **About**: firmware version, hub version and addresses, how long the board has been up.
- **Close**.

The menu closes by itself after 45 s untouched. Settings changed on the board are saved on the
Pi and sent back after the board restarts or is updated.

## Refreshing

- **Changing screen** is always a full refresh, so each screen starts clean. That includes
  another page, opening or closing the menu, the page list and About.
- **Changes within the same screen** use quick partial refreshes. These are new readings from the
  Pi, or moving the highlight in the menu. A full refresh follows once enough of the screen has
  changed, or after 30 partial refreshes.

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

Firmware updates are done on the Pi; the dashboard only shows the board's state and its
settings.

**On the Pi:**

| Command | |
| --- | --- |
| `iothub display` | connected?, firmware, settings, last update |
| `iothub display flash [file.bin]` | flash the bundled firmware, or a file (checked first: size, and linked for this chip) |
| `iothub display build` | compile from `~/iothub-app/display/EinkHub` on the Pi, then offer to flash. The first run installs arduino-cli and the STM32 core (~1 GB, several minutes) |
| `iothub display set cycle\|invert <value>` | same as the menu |
| `iothub display refresh` | new pages now |
| `iothub display pages` | print the pages without sending |
| `iothub display logs` | service log: refresh times, button presses and page turns, flashing |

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
| `CFG\|key\|value` | apply a saved setting: `cycle` (0/30/60/300), `invert` (0/1) |
| `VER` | answers `VER EinkHub <version>` |
| `KIND\|n\|node/home/hub` | 2.4: how page n is drawn |
| `TAG\|n\|chip sensor\|detail` | 2.4: node page pill and the text after it |
| `BANNER\|n\|text\|right` | 2.4: alert banner under the header |
| `ROW\|n\|r\|name\|sub\|temp\|hum\|flags` | 2.4: Home page row (0–3); flags `o` online, `a` alert |
| `KV\|n\|r\|key\|value` | 2.4: Hub page values (0–3 beside the big number, 4–5 below) |
| `FOOT\|n\|text` | 2.4: Home page bottom line |

| Board → Pi | |
| --- | --- |
| `BOOT EinkHub <version>` | board started; the Pi resends settings, info and pages |
| `SET <key> <value>` | a setting changed in the menu |
| `REQ refresh` | Refresh from hub |
| `BUTTON <page>`, `REFRESH <full\|partial> <ms> <page>` | for the log |

The e-ink driver files (`mtb_e2271cs021_*`) are Infineon's, under the Apache 2.0 licence
included in the folder.
