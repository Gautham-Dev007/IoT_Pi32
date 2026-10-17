#!/usr/bin/env bash
# Update the hub from GitHub in one go. On the Pi:
#   iothub update
# or, the first time (before the iothub command has it):
#   bash <(curl -fsSL https://raw.githubusercontent.com/Gautham-Dev007/IoT_Pi32/main/pi/update.sh)
# Downloads the latest code, reinstalls the hub (keeps your settings, passwords and data),
# installs the e-ink display service when the board is plugged in, and updates the
# display's firmware if a newer one came with it.
set -euo pipefail
[[ $EUID -ne 0 ]] || { echo "run as your normal user, not with sudo"; exit 1; }
REPO=${IOTHUB_REPO:-Gautham-Dev007/IoT_Pi32}
BRANCH=${IOTHUB_BRANCH:-main}
DIR="$HOME/iothub-ota"

echo "Downloading $REPO ($BRANCH)..."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL "https://github.com/$REPO/archive/refs/heads/$BRANCH.tar.gz" | tar -xz -C "$tmp"
src=$(find "$tmp" -mindepth 1 -maxdepth 1 -type d | head -1)
[[ -f $src/pi/setup-dashboard.sh ]] || { echo "download looks wrong (no pi/setup-dashboard.sh)"; exit 1; }

mkdir -p "$DIR"
for d in pi eink_display; do
  [[ -d $src/$d ]] || continue
  rm -rf "${DIR:?}/$d"
  cp -r "$src/$d" "$DIR/$d"
done
echo "Code updated in $DIR"

bash "$DIR/pi/setup-dashboard.sh"

board=$(ls /dev/serial/by-id/*STLINK* /dev/serial/by-id/*STMicroelectronics* 2>/dev/null | head -1 || true)
if [[ -n $board || -f /etc/systemd/system/iothub-display.service ]]; then
  bash "$DIR/pi/setup-display.sh"
  status="$HOME/iothub-data/display.json"
  sleep 3
  have=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("firmware") or "")' "$status" 2>/dev/null || true)
  new=$(cat "$HOME/iothub-app/display/VERSION" 2>/dev/null || true)
  if [[ -n $board && -n $new && $have != "$new" ]]; then
    echo "Display firmware ${have:-unknown} -> $new"
    YES=1 iothub display flash || echo "Display update failed - try again with: iothub display flash"
  fi
fi

echo
echo "Done. Hub: $(iothub status 2>/dev/null | grep -m1 'this network' | sed 's/^ *//' || true)"
