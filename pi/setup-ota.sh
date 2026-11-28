#!/usr/bin/env bash
# Run once on the Pi (as gs, not root):  bash setup-ota.sh
# Installs: firmware web server (port 8000, systemd) + the `ota-push` command.
set -euo pipefail
cd "$(dirname "$0")"
[[ $EUID -ne 0 ]] || { echo "run as your normal user, not with sudo"; exit 1; }

mkdir -p "$HOME/firmware" "$HOME/.config/iothub"

CONF="$HOME/.config/iothub/mqtt.env"
if [[ ! -f $CONF ]]; then
  read -rp "MQTT username [esp]: " u; u=${u:-esp}
  read -rsp "MQTT password: " p; echo
  printf 'MQTT_USER=%q\nMQTT_PASS=%q\n' "$u" "$p" > "$CONF"
  chmod 600 "$CONF"
fi

sudo install -m 755 ota-push /usr/local/bin/ota-push

# on a Pi where iothub-firmware runs in a container, writing a service file here would silently replace it
if [[ -f /etc/containers/systemd/iothub-firmware.container ]]; then
  echo "iothub-firmware runs in a container: keeping that service"
else
sudo tee /etc/systemd/system/iothub-firmware.service >/dev/null <<EOF
[Unit]
Description=IoT hub firmware server for ESP32 OTA
After=network.target

[Service]
User=$USER
ExecStart=/usr/bin/python3 -m http.server 8000 --directory $HOME/firmware
Restart=always

[Install]
WantedBy=multi-user.target
EOF
fi

sudo systemctl daemon-reload
if [[ -f /etc/containers/systemd/iothub-firmware.container ]]; then sudo systemctl start iothub-firmware
else sudo systemctl enable --now iothub-firmware; fi
sleep 1
systemctl is-active iothub-firmware >/dev/null && echo "Firmware server running on port 8000"

# Check the MQTT login works
source "$CONF"
if mosquitto_pub -h localhost -u "$MQTT_USER" -P "$MQTT_PASS" -t home/test -m setup-check; then
  echo "MQTT login OK"
else
  echo "MQTT login FAILED - fix $CONF"
fi
echo "Done. Usage: ota-push <node-id> <firmware.bin>"
