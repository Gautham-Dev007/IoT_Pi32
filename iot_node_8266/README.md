# ESP8266 + DHT11 indoor node

The same kind of node as the ESP32-S3 one, for an ESP8266 board (Wemos D1, D1 mini, NodeMCU) with a
DHT11. It uses the same MQTT topics, offline buffer, hub discovery, commands and Wi-Fi updates, so the
hub, dashboard, alerts and reports treat it like any other node.

## Wiring

| DHT11 | ESP8266 |
| --- | --- |
| VCC (+) | 3V3 |
| GND (−) | GND |
| DATA (out) | **GPIO 4**, plus a 10 kΩ resistor from DATA to 3V3 (a 3-pin DHT11 module already has it) |

GPIO 4 is labelled **D2** on a D1 mini / NodeMCU, and **SDA** (also D4 or D14) on the Uno-shaped
Wemos D1. Check the back of the board; it usually prints the GPIO numbers. Avoid GPIO 0, 2 and 15,
which decide how the chip boots. To use another pin, set `SENSOR_PIN` in `secrets.h`.

## Build and flash (USB)

1. Copy `secrets.example.h` to `secrets.h` and fill in the same Wi-Fi and MQTT login as your other nodes.
2. Install the libraries once: `arduino-cli lib install DHTNEW PubSubClient`
3. Build, flash and watch:

```bash
arduino-cli compile --fqbn esp8266:esp8266:generic --board-options "FlashMode=dout,eesz=4M1M" --output-dir build iot_node_8266
arduino-cli upload -p /dev/ttyUSB0 --fqbn esp8266:esp8266:generic --board-options "FlashMode=dout,eesz=4M1M,baud=115200" --input-dir build iot_node_8266
arduino-cli monitor -p /dev/ttyUSB0 -c baudrate=115200,dtr=off,rts=off
```

`eesz=4M1M` gives 1 MB to the offline buffer (8000 readings) and leaves room for updates over Wi-Fi.
The serial monitor shows the node's name (`Node esp-xxxxxx …`), the Wi-Fi it joined, the hub's
address and `MQTT connected`.

## Make it an indoor node

On the Pi, give it a name and mark it indoor (use the name from the serial monitor or `iothub nodes`):

```bash
iothub name esp-xxxxxx Bedroom indoor
```

## Updates over Wi-Fi

```bash
arduino-cli compile --fqbn esp8266:esp8266:generic --board-options "FlashMode=dout,eesz=4M1M" --output-dir build iot_node_8266
scp build/iot_node_8266.ino.bin <pi>:/tmp/ && ssh <pi> iothub ota esp-xxxxxx /tmp/iot_node_8266.ino.bin
```

The ESP8266 has no automatic rollback like the ESP32. If an update doesn't come back online, flash
it over USB again.

## Status LED (blue, on the board)

| LED | State |
| --- | --- |
| slow breathing, short blink per reading | online and healthy |
| quick pulse | looking for Wi-Fi |
| double blink | hub unreachable, storing readings |
| fast flicker | sending stored readings |
| triple blink | DHT11 not reading: check the wiring and pull-up |
| steady on | firmware update |
| fast strobe for 10 s | "find node" |

## DHT11 limits

The DHT11 reads 0–50 °C to about ±2 °C, and 20–90 %RH to about ±5 %, in whole degrees on most
modules. That is fine for a room. For better accuracy, a DHT22/AM2302 works too: change
`dht.setType(11)` to `22`, and `SENSOR_NAME` to `"dht22"`.
