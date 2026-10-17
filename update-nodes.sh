#!/usr/bin/env bash
# One step to fix and update the nodes from THIS folder:
#   1. ESP8266 plugged into this laptop by USB?  -> flash it over USB (brings it back)
#   2. installs this folder's ota-push on the Pi  (it only sends firmware to the matching chip)
#   3. updates the ESP32 node(s) over Wi-Fi       (ESP8266 nodes are skipped)
# Needs your secrets.h in ~/Downloads (or next to this script).
set -euo pipefail
cd "$(dirname "$0")"
PI=${PI_HOST:-pi}

S=""
for f in ./secrets.h ~/Downloads/secrets.h; do [[ -f $f ]] && { S=$f; break; }; done
[[ -n $S ]] || { echo "secrets.h not found in ~/Downloads - save the secrets.h file from the chat there first"; exit 1; }
cp "$S" iot_node/secrets.h
cp "$S" iot_node_8266/secrets.h
echo "using secrets from $S"

PORT8266=""
for p in /dev/ttyUSB*; do [[ -e $p ]] && { PORT8266=$p; break; }; done
if [[ -n $PORT8266 ]]; then
  echo; echo "== 1. ESP8266 on $PORT8266: flashing over USB"
  arduino-cli lib install DHTNEW PubSubClient >/dev/null 2>&1 || true
  arduino-cli compile --fqbn esp8266:esp8266:generic --board-options "FlashMode=dout,eesz=4M1M" --output-dir build8266 iot_node_8266
  arduino-cli upload -p "$PORT8266" --fqbn esp8266:esp8266:generic --board-options "FlashMode=dout,eesz=4M1M,baud=115200" --input-dir build8266 iot_node_8266
  echo "ESP8266 flashed (firmware 8266-1.1). It joins the hub in about 20 s."
else
  echo; echo "== 1. no ESP8266 on USB (/dev/ttyUSB*) - skipped"
fi

echo; echo "== 2. safe ota-push on the Pi"
scp -q pi/ota-push "$PI:/tmp/ota-push.new"
ssh -t "$PI" 'sudo install -m 755 /tmp/ota-push.new /usr/local/bin/ota-push && grep -q IMG_CHIP /usr/local/bin/ota-push && echo "ota-push updated (checks the chip)"'

echo; echo "== 3. ESP32 node(s) over Wi-Fi"
./deploy.sh ota all
