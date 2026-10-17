#!/usr/bin/env bash
# Run on the Pi:  bash ~/iothub-ota/pi/protect-sd.sh     then reboot.
# Cuts down routine writes to the SD card. The hub itself already batches its
# database writes (every 5 min); this handles the rest of the system.
set -euo pipefail
[[ $EUID -ne 0 ]] || { echo "run as your normal user, not with sudo"; exit 1; }

# 1. Local time zone, so "day by day" summaries split at local midnight
sudo timedatectl set-timezone Asia/Kolkata && echo "- time zone: Asia/Kolkata"

# 2. System logs in RAM (lost on reboot; the hub keeps its own event history)
sudo mkdir -p /etc/systemd/journald.conf.d
sudo tee /etc/systemd/journald.conf.d/iothub-ram.conf >/dev/null <<'EOF'
[Journal]
Storage=volatile
RuntimeMaxUse=40M
EOF
echo "- system logs kept in RAM (max 40 MB)"

# 3. Don't write a timestamp every time a file is read
if ! findmnt -no OPTIONS / | grep -q noatime; then
  sudo sed -i -E '/[[:space:]]\/[[:space:]]/ s/(defaults)([,[:space:]])/\1,noatime\2/' /etc/fstab
  echo "- root filesystem: noatime added to /etc/fstab"
else
  echo "- root filesystem already uses noatime"
fi

# 4. Old-style swap file on the SD card (newer images use compressed RAM swap instead)
if systemctl list-unit-files dphys-swapfile.service >/dev/null 2>&1 && systemctl is-enabled dphys-swapfile >/dev/null 2>&1; then
  sudo dphys-swapfile swapoff || true
  sudo systemctl disable --now dphys-swapfile >/dev/null 2>&1
  echo "- swap file on SD card disabled"
fi

# 5. Mosquitto saves its state at most once an hour
if [[ -d /etc/mosquitto/conf.d ]] && ! grep -rqs autosave_interval /etc/mosquitto/; then
  echo "autosave_interval 3600" | sudo tee /etc/mosquitto/conf.d/iothub-autosave.conf >/dev/null
  echo "- Mosquitto autosave: hourly"
fi

echo
echo "Done. Reboot to apply everything:  sudo reboot"
echo "Hub database: written every minute (change FLUSH_MINUTES in ~/.config/iothub/storage.env)."
