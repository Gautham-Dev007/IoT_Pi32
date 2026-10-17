#!/usr/bin/env bash
# Laptop helper (needs arduino-cli:  sudo pacman -S arduino-cli)
#   ./deploy.sh setup              install ESP32 board support + PubSubClient (once)
#   ./deploy.sh build              compile only
#   ./deploy.sh usb [port]         first flash over USB cable, then open serial monitor
#   ./deploy.sh ota <node|all>     compile, copy to the Pi, flash over Wi-Fi (works from anywhere via Tailscale)
#   ./deploy.sh ota8266 <node|all> the same for ESP8266 nodes (iot_node_8266)
#   (each command only updates nodes with the matching chip; the others are skipped)
#   ./deploy.sh monitor [port]     serial monitor
set -euo pipefail
cd "$(dirname "$0")"

FQBN="esp32:esp32:esp32s3:CDCOnBoot=cdc,FlashSize=4M,PartitionScheme=min_spiffs"
FQBN8266="esp8266:esp8266:generic"
OPTS8266="FlashMode=dout,eesz=4M1M"
SKETCH=iot_node
PI=${PI_HOST:-pi}   # the ssh alias from ~/.ssh/config
PORT=${2:-}

find_port() {
  [[ -n $PORT ]] && return
  PORT=$(ls /dev/ttyACM* /dev/ttyUSB* 2>/dev/null | head -n1 || true)
  [[ -n $PORT ]] || { echo "No board found. Plug it in; if needed hold BOOT, tap RST, release BOOT."; exit 1; }
}

build() { arduino-cli compile --fqbn "$FQBN" --output-dir build "$SKETCH"; }

case ${1:-} in
  setup)
    arduino-cli config init >/dev/null 2>&1 || true
    arduino-cli config add board_manager.additional_urls \
      https://espressif.github.io/arduino-esp32/package_esp32_index.json 2>/dev/null || true
    arduino-cli core update-index
    arduino-cli core install esp32:esp32
    arduino-cli lib install PubSubClient DHTNEW OneWire DallasTemperature
    ;;
  build) build ;;
  usb)
    find_port; build
    arduino-cli upload -p "$PORT" --fqbn "$FQBN" --input-dir build "$SKETCH"
    sleep 2; find_port
    arduino-cli monitor -p "$PORT" -c baudrate=115200
    ;;
  ota)
    NODE=${2:?usage: ./deploy.sh ota <node-id|all>}
    build
    scp "build/$SKETCH.ino.bin" "$PI:/tmp/$SKETCH.bin"
    scp pi/ota-push "$PI:/tmp/ota-push.deploy"     # always push with the script from this folder (it checks each node's chip)
    ssh -t "$PI" "bash /tmp/ota-push.deploy $NODE /tmp/$SKETCH.bin"
    ;;
  ota8266)
    NODE=${2:?usage: ./deploy.sh ota8266 <node-id|all>}
    arduino-cli compile --fqbn "$FQBN8266" --board-options "$OPTS8266" --output-dir build8266 iot_node_8266
    scp build8266/iot_node_8266.ino.bin "$PI:/tmp/iot_node_8266.bin"
    scp pi/ota-push "$PI:/tmp/ota-push.deploy"
    ssh -t "$PI" "bash /tmp/ota-push.deploy $NODE /tmp/iot_node_8266.bin"
    ;;
  monitor) find_port; arduino-cli monitor -p "$PORT" -c baudrate=115200 ;;
  *) sed -n '2,8p' "$0"; exit 1 ;;
esac
