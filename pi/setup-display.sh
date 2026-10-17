#!/usr/bin/env bash
# Run on the Pi as your normal user:  bash ~/iothub-ota/pi/setup-display.sh
# Installs the e-ink display service: reads the hub's /api and drives the
# NUCLEO-U575ZI-Q + e-ink shield plugged into the Pi's USB (ST-LINK port).
# Also installs OpenOCD so the Pi can update the board's firmware
# (iothub display flash).
# Safe to run again after updating the files.
set -euo pipefail
cd "$(dirname "$0")"
[[ $EUID -ne 0 ]] || { echo "run as your normal user, not with sudo"; exit 1; }

echo "Installing packages..."
sudo apt-get install -y -qq python3-serial openocd >/dev/null

APP="$HOME/iothub-app"
mkdir -p "$APP/display" "$HOME/iothub-data"
install -m 644 hub_display.py "$APP/hub_display.py"

# Firmware: the prebuilt .bin (what the dashboard's "Update firmware" button
# flashes) and the source (for iothub display build).
FW_SRC=
for d in ../eink_display ./eink_display "$HOME/iothub-ota/eink_display" "$HOME/iothub-ota/pi/eink_display"; do
  [[ -d $d/EinkHub ]] && { FW_SRC=$d; break; }
done
if [[ -z $FW_SRC ]]; then
  echo "Note: eink_display folder not found next to pi/ - copy it to the Pi for firmware"
  echo "      updates:  scp -r eink_display <pi>:~/iothub-ota/"
else
  rm -rf "$APP/display/EinkHub"
  cp -r "$FW_SRC/EinkHub" "$APP/display/EinkHub"
  bin=$(ls -1 "$FW_SRC"/firmware/EinkHub-*.bin 2>/dev/null | sort -V | tail -1 || true)
  if [[ -n $bin ]]; then
    install -m 644 "$bin" "$APP/display/EinkHub.bin"
    basename "$bin" .bin | sed 's/^EinkHub-//' > "$APP/display/VERSION"
    echo "Bundled firmware: EinkHub $(cat "$APP/display/VERSION")"
  fi
fi

# OpenOCD older than 0.12 has no STM32U5 support; the dashboard then falls
# back to copying the .bin onto the ST-LINK's USB drive.
if [[ ! -f /usr/share/openocd/scripts/target/stm32u5x.cfg ]]; then
  echo "Note: this OpenOCD is too old for the STM32U5. Firmware updates will use the"
  echo "      ST-LINK USB drive instead, or run 'iothub display build' once - it installs"
  echo "      the STM32 tools, which include a newer OpenOCD."
fi

# serial port (dialout) and ST-LINK USB (plugdev) access. Takes effect for the
# service right away; for your own shell, log out and back in.
for g in dialout plugdev; do
  if ! id -nG "$USER" | grep -qw "$g"; then
    sudo usermod -aG "$g" "$USER"
  fi
done

# Let plugdev members talk to ST-LINK probes (the openocd package ships this
# rule on most systems; add it if it is missing).
if ! ls /etc/udev/rules.d/*stlink* /lib/udev/rules.d/*openocd* >/dev/null 2>&1; then
  sudo tee /etc/udev/rules.d/49-stlink.rules >/dev/null <<'EOF'
# ST-LINK V2, V2-1, V3 (incl. the NUCLEO-U575ZI-Q's on-board V3)
ATTRS{idVendor}=="0483", ATTRS{idProduct}=="3748|374b|374d|374e|374f|3752|3753|3754|3755|3757", MODE="660", GROUP="plugdev", TAG+="uaccess"
EOF
  sudo udevadm control --reload-rules && sudo udevadm trigger
fi

sudo tee /etc/systemd/system/iothub-display.service >/dev/null <<EOF
[Unit]
Description=IoT hub e-ink display
After=iothub.service
Wants=iothub.service

[Service]
User=$USER
SupplementaryGroups=dialout plugdev
ExecStart=/usr/bin/python3 -u $APP/hub_display.py --interval 30
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable iothub-display >/dev/null 2>&1
sudo systemctl restart iothub-display
sleep 4
if systemctl is-active --quiet iothub-display; then
  echo "E-ink display service running."
  python3 - <<'PY' 2>/dev/null || true
import json, os
d = json.load(open(os.path.expanduser("~/iothub-data/display.json")))
print(f"  board: {d.get('state')}, firmware {d.get('firmware') or '?'}")
b = d.get("bundled")
if b and d.get("firmware") not in (b, None):
    print(f"  firmware {b} is available:  iothub display flash")
PY
  echo "Status: iothub display     Logs: iothub display logs"
else
  echo "Service failed to start. Logs:"; journalctl -u iothub-display -n 30 --no-pager
fi
