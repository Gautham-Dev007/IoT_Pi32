#!/usr/bin/env python3
"""
hub_display.py - show Pi server stats on the e-ink display, and look after it.

Reads the Pi's own statistics (/proc, /sys, systemctl, ip - no network API and
no root) and sends big, simple pages to the NUCLEO-U575ZI-Q + CY8CKIT-028-EPD
running EinkHub.ino over the ST-LINK USB serial port.

Pages:
  Pi Server   CPU temperature, CPU, RAM, disk, load, uptime, services up
  CPU temp    with its 24 h trend
  CPU use     with its 24 h trend
  Storage     SD card and RAM in GB
  Network     LAN, Tailscale and Wi-Fi addresses
  Web apps / Back end / Tailscale   which services are running (SERVICE_PAGES)

Besides the pages it:
  - keeps the display's menu settings (auto-cycle, invert)
    in ~/.config/iothub/display.json and sends them back after a board reset
  - fills the board's About screen (server name, LAN and Tailscale addresses)
  - answers "Refresh from hub" from the board's menu straight away
  - writes its state to ~/iothub-data/display.json for the dashboard and the
    iothub command
  - flashes new firmware through the board's own ST-LINK (OpenOCD), falling back
    to copying the .bin onto the ST-LINK USB drive

Other programs ask for things by writing ~/iothub-data/display.request
(JSON, e.g. {"action": "refresh"}, {"action": "flash", "file": "/path/x.bin"},
{"action": "settings", "cycle": 60}).

Usage:
  python3 hub_display.py                    # finds the ST-LINK port, updates every 30 s
  python3 hub_display.py --port /dev/ttyACM0 --interval 60
  python3 hub_display.py --dry-run          # print the pages, no serial
  python3 hub_display.py --flash file.bin   # flash once and exit (stop the service first)
"""

import argparse
import glob
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time

MAX_PAGES = 8        # must match EinkHub.ino
TREND_HOURS = 24
TREND_POINTS = 72    # one point per 20 min; must be <= TREND_MAX in EinkHub.ino

CONF_DIR = os.path.expanduser("~/.config/iothub")
DATA_DIR = os.path.expanduser("~/iothub-data")
SETTINGS_FILE = os.path.join(CONF_DIR, "display.json")
STATUS_FILE = os.path.join(DATA_DIR, "display.json")
REQUEST_FILE = os.path.join(DATA_DIR, "display.request")
HISTORY_FILE = os.path.join(DATA_DIR, "display-history.json")
APP_DIR = os.path.expanduser("~/iothub-app")
BUNDLED_FW = os.path.join(APP_DIR, "display", "EinkHub.bin")
BUNDLED_VER = os.path.join(APP_DIR, "display", "VERSION")

DEFAULT_SETTINGS = {"cycle": 0, "invert": 0}
CYCLES = (0, 30, 60, 300)

FLASH_BASE = 0x08000000
FLASH_SIZE = 2 * 1024 * 1024       # STM32U575ZI: 2 MB
RAM_START, RAM_END = 0x20000000, 0x200C0000 + 4   # SRAM1-3 (top of stack may sit at the end)


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


# --------------------------------------------------------------------- small files
def read_json(path, default):
    try:
        with open(path) as f:
            v = json.load(f)
        return v if isinstance(v, type(default)) else default
    except (OSError, ValueError):
        return default


def write_json(path, obj):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f, indent=1)
    os.replace(tmp, path)


def norm_settings(s):
    out = dict(DEFAULT_SETTINGS)
    try:
        c = int(s.get("cycle", 0))
        out["cycle"] = c if c in CYCLES else 0
        out["invert"] = 1 if int(s.get("invert", 0)) else 0
    except (TypeError, ValueError, AttributeError):
        pass
    return out


def load_settings():
    return norm_settings(read_json(SETTINGS_FILE, {}))


def save_settings(s):
    write_json(SETTINGS_FILE, norm_settings(s))


def bundled_version():
    try:
        with open(BUNDLED_VER) as f:
            return f.read().strip()
    except OSError:
        return None


# --------------------------------------------------------------------- Pi stats
SERVER_NAME = "Pi Server"    # shown on screen; at most 19 characters
# (label, systemd unit) per page; at most 4 rows each
SERVICE_PAGES = [
    ("Web apps", [("Dashboard", "iothub"), ("SPS stock", "sps-inventory"), ("Nix Notes", "notes")]),
    ("Back end", [("MQTT", "mosquitto"), ("MariaDB", "mariadb"), ("OTA files", "iothub-firmware")]),
    ("Tailscale", [("Pi", "tailscaled"), ("SPS link", "tailscaled-sps"),
                   ("Site link", "tailscaled-site"), ("Notes link", "tailscaled-notes")]),
]
HISTORY_SAVE_S = 300     # write the trend history rarely, to spare the SD card


def _read(path, default=""):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return default


def cpu_times():
    """(busy, total) jiffies since boot."""
    v = [int(x) for x in _read("/proc/stat", "cpu 0 0 0 0").split("\n", 1)[0].split()[1:9]]
    idle = v[3] + (v[4] if len(v) > 4 else 0)
    return sum(v) - idle, sum(v)


class Stats:
    """Samples the Pi and keeps TREND_HOURS of CPU temperature and load."""

    def __init__(self):
        self.last_cpu = None
        saved = read_json(HISTORY_FILE, [])
        self.history = [h for h in saved if isinstance(h, list) and len(h) == 3]
        self.saved_at = time.time()

    def cpu_pct(self):
        """Average CPU use since the previous call."""
        if self.last_cpu is None:
            self.last_cpu = cpu_times()
            time.sleep(0.5)
        busy, total = cpu_times()
        db, dt = busy - self.last_cpu[0], total - self.last_cpu[1]
        self.last_cpu = (busy, total)
        return 100 * db / dt if dt > 0 else None

    def sample(self, record=True):
        mem = {}
        for line in _read("/proc/meminfo").splitlines():
            k, v = line.split(":", 1)
            mem[k] = int(v.split()[0])
        du = shutil.disk_usage("/")
        t = _read("/sys/class/thermal/thermal_zone0/temp").strip()
        p = {
            "temp": int(t) / 1000 if t.isdigit() else None,
            "cpu": self.cpu_pct(),
            "load": os.getloadavg(),
            "mem_used": mem.get("MemTotal", 0) - mem.get("MemAvailable", 0),   # kB
            "mem_total": mem.get("MemTotal", 0),
            "swap_used": mem.get("SwapTotal", 0) - mem.get("SwapFree", 0),
            "swap_total": mem.get("SwapTotal", 0),
            "disk_used": du.used, "disk_free": du.free, "disk_total": du.total,
            "uptime": float(_read("/proc/uptime", "0").split()[0]),
        }
        if record:
            now = time.time()
            self.history.append([now, p["temp"], p["cpu"]])
            self.history = [h for h in self.history if h[0] > now - TREND_HOURS * 3600]
            if now - self.saved_at >= HISTORY_SAVE_S:
                self.save()
        return p

    def save(self):
        self.saved_at = time.time()
        try:
            write_json(HISTORY_FILE, self.history)
        except OSError as e:
            log("history file:", e)

    def trend(self, col):
        return encode_trend([(h[0], h[col]) for h in self.history if h[col] is not None])


def addresses():
    """{interface: IPv4 address}"""
    try:
        out = subprocess.run(["ip", "-4", "-o", "addr", "show"], capture_output=True, text=True, timeout=4).stdout
    except (OSError, subprocess.SubprocessError):
        return {}
    found = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) > 3:
            found.setdefault(parts[1], parts[3].split("/")[0])
    return found


def unit_states(units):
    """{unit: (ActiveState, seconds in that state or None)}"""
    try:
        out = subprocess.run(["systemctl", "show", "-p", "Id,ActiveState,StateChangeTimestampMonotonic"]
                             + [u + ".service" for u in units],
                             capture_output=True, text=True, timeout=6).stdout
    except (OSError, subprocess.SubprocessError) as e:
        log("systemctl:", e)
        return {}
    up = float(_read("/proc/uptime", "0").split()[0])
    states = {}
    for block in out.split("\n\n"):
        kv = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
        since = int(kv.get("StateChangeTimestampMonotonic") or 0) / 1e6
        states[kv.get("Id", "").rsplit(".", 1)[0]] = (kv.get("ActiveState", "unknown"),
                                                      up - since if since else None)
    return states


def lan_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))        # no packet is sent; picks the LAN route
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        out = subprocess.run(["hostname", "-I"], capture_output=True, text=True).stdout.split()
        return out[0] if out else "?"


def info_lines():
    ts = addresses().get("tailscale0")
    return [SERVER_NAME, f"LAN {lan_ip()}", f"Tailscale {ts}" if ts else ""]


# --------------------------------------------------------------------- formatting
def dur(s):
    s = int(s or 0)
    d, s = divmod(s, 86400)
    h, s = divmod(s, 3600)
    m = s // 60
    return f"{d}d {h}h" if d else (f"{h}h {m}m" if h else (f"{m}m" if m else "<1m"))


def num(v, fmt="{:.1f}", none="--"):
    return none if v is None else fmt.format(v)


def pct(used, total):
    try:
        return f"{100 * float(used) / float(total):.0f}%"
    except (TypeError, ValueError, ZeroDivisionError):
        return "?"


# --------------------------------------------------------------------- trends
def encode_trend(points, now=None):
    """Average into TREND_POINTS time buckets and encode for the TREND command.
    Returns (lo, hi, chars) or None when there is too little data."""
    now = now or time.time()
    start = now - TREND_HOURS * 3600
    width = (now - start) / TREND_POINTS
    sums = [0.0] * TREND_POINTS
    counts = [0] * TREND_POINTS
    for ts, v in points:
        i = min(int((ts - start) / width), TREND_POINTS - 1)
        if i >= 0:
            sums[i] += v
            counts[i] += 1
    vals = [sums[i] / counts[i] if counts[i] else None for i in range(TREND_POINTS)]
    real = [v for v in vals if v is not None]
    if len(real) < 2:
        return None
    lo, hi = min(real), max(real)
    if hi - lo < 1.0:                      # keep a flat line from looking dramatic
        mid = (hi + lo) / 2
        lo, hi = mid - 0.5, mid + 0.5
    chars = "".join("~" if v is None else chr(48 + round(63 * (v - lo) / (hi - lo))) for v in vals)
    return f"{lo:.1f}", f"{hi:.1f}", chars


# --------------------------------------------------------------------- pages
def build_pages(stats, record=True):
    """List of page dicts: server overview, CPU temperature and load trends,
    network, then the services. Firmware before 2.4 ignores the layout extras
    and draws title, value and the two lines."""
    p = stats.sample(record)
    ips = addresses()
    ram = pct(p["mem_used"], p["mem_total"])
    disk = pct(p["disk_used"], p["disk_total"])
    states = unit_states([u for _, rows in SERVICE_PAGES for _, u in rows])
    down = [name for _, rows in SERVICE_PAGES for name, u in rows if states.get(u, ("",))[0] != "active"]
    total = sum(len(rows) for _, rows in SERVICE_PAGES)

    pages = [{"title": SERVER_NAME, "kind": "hub", "value": num(p["temp"]), "unit": "C",
              "line1": "CPU temperature",
              "line2": f"CPU {num(p['cpu'], '{:.0f}')}%  RAM {ram}  disk {disk}",
              "kv": [("CPU", f"{num(p['cpu'], '{:.0f}')}%"), ("RAM", ram), ("Disk", disk),
                     ("Load", f"{p['load'][0]:.2f}"), ("Uptime", dur(p["uptime"])),
                     ("Services", f"{len(down)} DOWN" if down else f"all {total} up")]},
             {"title": "CPU temp", "value": num(p["temp"]), "unit": "C",
              "line1": f"load {p['load'][0]:.2f}", "line2": "", "trend": stats.trend(1)},
             {"title": "CPU use", "value": num(p["cpu"], "{:.0f}"), "unit": "%",
              "line1": "RAM", "line2": ram, "trend": stats.trend(2)},
             {"title": "Storage", "kind": "hub", "value": disk, "unit": "", "line1": "SD card used",
              "kv": [("Used", f"{p['disk_used'] / 1e9:.1f}G"), ("Free", f"{p['disk_free'] / 1e9:.0f}G"),
                     ("Size", f"{p['disk_total'] / 1e9:.0f}G"), ("Swap", pct(p["swap_used"], p["swap_total"])),
                     ("RAM used", f"{p['mem_used'] / 1048576:.1f} of {p['mem_total'] / 1048576:.1f} GB")]},
             {"title": "Network", "value": ips.get("eth0") or lan_ip(), "unit": "",
              "line1": f"Tailscale {ips.get('tailscale0', 'down')}",
              "line2": f"Wi-Fi {ips.get('wlan0', 'down')}"}]

    for title, units in SERVICE_PAGES:
        rows, bad = [], 0
        for name, unit in units:
            state, age = states.get(unit, ("unknown", None))
            ok = state == "active"
            bad += not ok
            sub = ("running" if ok else state) + (f"  {dur(age)}" if age is not None else "")
            rows.append((name, sub, "", "", "o" if ok else "a"))
        pages.append({"title": title, "kind": "home", "value": time.strftime("%H:%M"), "unit": "", "rows": rows,
                      "line1": f"{len(units) - bad} of {len(units)} running",
                      "foot": f"! {bad} not running" if bad else "all running"})
    return pages


# --------------------------------------------------------------------- firmware files
def check_firmware(path):
    """Raise ValueError unless path looks like an STM32U575 application image
    linked at 0x08000000: sane size, initial stack pointer in SRAM, reset
    vector in flash (Thumb bit set)."""
    size = os.path.getsize(path)
    if size < 1024:
        raise ValueError(f"{size} bytes is too small for a firmware image")
    if size > FLASH_SIZE:
        raise ValueError(f"{size} bytes does not fit in the 2 MB flash")
    with open(path, "rb") as f:
        head = f.read(8)
    if head[:4] == b"\x7fELF":
        raise ValueError("this is an .elf; use the .bin (arduino-cli writes both)")
    sp, reset = struct.unpack("<II", head)
    if not RAM_START <= sp <= RAM_END:
        raise ValueError(f"stack pointer 0x{sp:08x} is not in RAM - not an STM32U5 .bin")
    if not (FLASH_BASE <= reset < FLASH_BASE + FLASH_SIZE and reset & 1):
        raise ValueError(f"reset vector 0x{reset:08x} is not in flash - not linked for 0x08000000")
    return size


def find_openocd():
    """(binary, extra args). Prefers the apt package; falls back to the xpack
    OpenOCD the STM32 Arduino core installs (it finds its own scripts)."""
    hits = sorted(glob.glob(os.path.expanduser(
        "~/.arduino15/packages/STMicroelectronics/tools/xpack-openocd/*/bin/openocd")))
    apt = shutil.which("openocd")
    # Debian's 0.11 has no stm32u5x target; check for the script.
    if apt and glob.glob("/usr/share/openocd/scripts/target/stm32u5x.cfg"):
        return apt
    if hits:
        return hits[-1]
    return apt


def flash_openocd(path, logf):
    ocd = find_openocd()
    if not ocd:
        raise RuntimeError("OpenOCD not installed (sudo apt install openocd)")
    base = [ocd, "-f", "interface/stlink.cfg", "-f", "target/stm32u5x.cfg"]
    attempts = [
        base + ["-c", f"program {{{path}}} 0x08000000 verify reset exit"],
        # second try: hold the chip in reset while connecting (helps when the
        # running firmware has put the core in low-power or disabled SWD pins)
        base + ["-c", "reset_config srst_only srst_nogate connect_assert_srst",
                "-c", f"program {{{path}}} 0x08000000 verify reset exit"],
    ]
    last = ""
    for i, cmd in enumerate(attempts, 1):
        logf(f"OpenOCD attempt {i}: {os.path.basename(ocd)}")
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        except subprocess.TimeoutExpired:
            last = "OpenOCD timed out"
            continue
        out = (r.stdout + r.stderr).strip()
        if r.returncode == 0 and ("Verified OK" in out or "verified" in out.lower()):
            return "OpenOCD"
        last = "\n".join(out.splitlines()[-6:]) or f"exit code {r.returncode}"
        logf(last)
    raise RuntimeError(last)


def stlink_drive():
    """Mount point of the ST-LINK USB drive (label NOD_U575ZI), mounting it if needed."""
    devs = glob.glob("/dev/disk/by-label/NOD_*")
    if not devs:
        return None
    dev = os.path.realpath(devs[0])
    for line in _read("/proc/mounts").splitlines():
        parts = line.split()
        if parts and os.path.realpath(parts[0]) == dev:
            return parts[1].replace("\\040", " ")
    if shutil.which("udisksctl"):
        r = subprocess.run(["udisksctl", "mount", "-b", dev, "--no-user-interaction"],
                           capture_output=True, text=True)
        if r.returncode == 0 and " at " in r.stdout:
            return r.stdout.split(" at ", 1)[1].strip().rstrip(".")
    mnt = "/mnt/stlink"
    r = subprocess.run(["sudo", "-n", "sh", "-c", f"mkdir -p {mnt} && mount -o uid={os.getuid()} {dev} {mnt}"],
                       capture_output=True, text=True)
    return mnt if r.returncode == 0 else None


def flash_drive(path, logf):
    mnt = stlink_drive()
    if not mnt:
        raise RuntimeError("no ST-LINK USB drive found (NOD_U575ZI)")
    logf(f"copying to the ST-LINK drive at {mnt}")
    shutil.copyfile(path, os.path.join(mnt, "EinkHub.bin"))
    os.sync()
    # the ST-LINK programs the chip, then drops and re-adds the drive
    time.sleep(8)
    fail = os.path.join(mnt, "FAIL.TXT")
    if os.path.exists(fail):
        raise RuntimeError("ST-LINK drive: " + _read(fail).strip())
    return "ST-LINK drive"


def flash(path, logf=log):
    check_firmware(path)
    errors = []
    for fn in (flash_openocd, flash_drive):
        try:
            return fn(path, logf)
        except Exception as e:  # noqa: BLE001 - try the next way
            errors.append(f"{fn.__name__.split('_')[1]}: {e}")
            logf(errors[-1])
    raise RuntimeError("; ".join(errors))


# --------------------------------------------------------------------- serial link
def fw_at_least(ver, major, minor):
    try:
        a, b = str(ver).split(".")[:2]
        return (int(a), int(b)) >= (major, minor)
    except (ValueError, TypeError):
        return False


def find_port():
    """The Nucleo's ST-LINK virtual COM port, by stable name if possible."""
    for pat in ("/dev/serial/by-id/*STLINK*", "/dev/serial/by-id/*STMicroelectronics*"):
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[0]
    return "/dev/ttyACM0"


def clean(s, n):
    s = str(s).replace("|", "/")
    return "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in s)[:n]


class Display:
    """Serial link to EinkHub. Lines the board sends on its own (menu
    settings, refresh requests, a reset) are passed to on_event()."""

    def __init__(self, port, on_event, verbose=False):
        import serial  # pyserial (apt: python3-serial)
        self.serial_mod = serial
        self.port, self.verbose, self.on_event = port, verbose, on_event
        self.ser = None

    def open(self):
        self.ser = self.serial_mod.Serial(self.port, 115200, timeout=0.2)
        time.sleep(0.2)
        self.ser.reset_input_buffer()

    def close(self):
        try:
            if self.ser:
                self.ser.close()
        except Exception:  # noqa: BLE001
            pass
        self.ser = None

    def _readline(self, deadline):
        buf = b""
        while time.time() < deadline:
            buf += self.ser.readline()
            if buf.endswith(b"\n"):
                return buf.decode(errors="replace").strip()
        return None

    def cmd(self, line, timeout=12.0):
        """Send one line and wait for OK; returns the lines before it. The long
        timeout covers a refresh (~2-3 s) the board may be in the middle of."""
        self.ser.write((line + "\n").encode())
        deadline = time.time() + timeout
        got = []
        while True:
            reply = self._readline(deadline)
            if reply is None:
                raise TimeoutError(f"display did not answer {line.split('|')[0]}")
            if reply == "OK":
                return got
            if reply.startswith("ERR"):
                raise RuntimeError(f"display: {reply}")
            got.append(reply)
            self.handle(reply)

    def handle(self, msg):
        if not msg:
            return
        # "REFRESH full 2950 1" = full refresh of page 1 took 2950 ms
        if msg.startswith(("REFRESH", "BUTTON", "BOOT", "SET", "REQ")) or self.verbose:
            log("display:", msg)
        self.on_event(msg)

    def drain(self):
        while self.ser.in_waiting:
            self.handle(self.ser.readline().decode(errors="replace").strip())

    def version(self, tries=3):
        """("2.4", None), or (None, None) for firmware 1.x (no VER command).
        After a USB hiccup the board may hold half a line, so the first answer
        can be "ERR unknown" even on 2.x: end any partial line first and only
        call it 1.x when VER fails every time."""
        for attempt in range(tries):
            try:
                self.ser.write(b"\n")          # finishes any half-received line on the board
                time.sleep(0.15)
                self.drain()
                for l in self.cmd("VER", timeout=6):
                    if l.startswith("VER "):
                        parts = l.split()
                        return (parts[2] if len(parts) > 2 else "?"), None
            except RuntimeError:        # "ERR unknown": 1.x, or a garbled line
                pass
            except TimeoutError:        # busy (booting or mid-refresh): try again
                if attempt == tries - 1:
                    raise
            time.sleep(0.5)
        return None, None

    def send_settings(self, s):
        for k in ("cycle", "invert"):
            try:
                self.cmd(f"CFG|{k}|{s[k]}")
            except RuntimeError:        # older firmware without this setting
                pass

    def send_info(self, lines):
        self.cmd("INFO|" + "|".join(clean(l, 39) for l in lines))

    def send_pages(self, pages, rich=True):
        """pages: dicts from build_pages(). rich=False (firmware before 2.4)
        leaves out the layout commands."""
        self.cmd("HELLO")
        for i, pg in enumerate(pages[:MAX_PAGES]):
            g = lambda k, n: clean(pg.get(k) or "", n)   # noqa: E731
            self.cmd("|".join(["PAGE", str(i), g("title", 19), g("value", 19), g("unit", 9), g("line1", 31), g("line2", 31)]))
            if pg.get("trend"):
                lo, hi, chars = pg["trend"]
                self.cmd(f"TREND|{i}|{lo}|{hi}|{TREND_HOURS}h|{chars}")
            if not rich:
                continue
            if pg.get("kind"):
                self.cmd(f"KIND|{i}|{pg['kind']}")
            if pg.get("tag"):
                self.cmd(f"TAG|{i}|{g('tag', 19)}|{g('tag2', 29)}")
            if pg.get("banner"):
                self.cmd(f"BANNER|{i}|{g('banner', 29)}|{g('bannerR', 9)}")
            for r, row in enumerate((pg.get("rows") or [])[:4]):
                name, sub, val, hum, flags = row
                self.cmd(f"ROW|{i}|{r}|{clean(name, 13)}|{clean(sub, 21)}|{clean(val, 7)}|{clean(hum, 5)}|{clean(flags, 3) or '-'}")
            for r, (k, v) in enumerate((pg.get("kv") or [])[:6]):
                self.cmd(f"KV|{i}|{r}|{clean(k, 15)}|{clean(v, 17)}")
            if pg.get("foot"):
                self.cmd(f"FOOT|{i}|{g('foot', 43)}")
        self.cmd(f"COUNT|{min(len(pages), MAX_PAGES)}")
        self.cmd("END")


# --------------------------------------------------------------------- the service
class Service:
    def __init__(self, a):
        self.a = a
        self.stats = Stats()
        self.disp = None
        self.settings = load_settings()
        self.status = read_json(STATUS_FILE, {})
        for k in ("joystick", "motion"):
            self.status.pop(k, None)
        self.status.update({"state": "starting", "error": None, "settings": self.settings,
                            "bundled": bundled_version(), "flashing": False})
        self.status.setdefault("flash_log", [])
        self.need_full = True          # send settings + info + pages
        self.need_pages = False
        self.v2 = False
        self.write_status()

    # ---- status for the dashboard / CLI
    def write_status(self, **kw):
        self.status.update(kw)
        self.status["updated"] = time.time()
        try:
            write_json(STATUS_FILE, self.status)
        except OSError as e:
            log("status file:", e)

    def flog(self, msg):
        log("flash:", msg)
        fl = self.status.setdefault("flash_log", [])
        fl.append([time.time(), str(msg)[:400]])
        del fl[:-25]
        self.write_status()

    # ---- events from the board
    def on_event(self, msg):
        if msg.startswith("BOOT"):
            parts = msg.split()
            self.write_status(firmware=parts[2] if len(parts) > 2 else None, last_boot=time.time())
            self.v2 = True
            self.need_full = True
        elif msg.startswith("SET "):
            parts = msg.split()
            if len(parts) == 3 and parts[1] in DEFAULT_SETTINGS:
                try:
                    self.settings[parts[1]] = int(parts[2])
                except ValueError:
                    return
                self.settings = norm_settings(self.settings)
                save_settings(self.settings)
                self.write_status(settings=self.settings)
        elif msg == "REQ refresh":
            self.need_pages = True
        elif msg.startswith("BUTTON "):
            try:
                self.write_status(page=int(msg.split()[1]))
            except ValueError:
                pass

    # ---- requests from the dashboard / CLI
    def take_request(self):
        """The waiting request, or None. A file that is empty or not complete JSON
        yet is left alone (its writer may still be busy); one still broken after
        10 s is dropped."""
        try:
            with open(REQUEST_FILE) as f:
                raw = f.read()
            age = time.time() - os.path.getmtime(REQUEST_FILE)
        except OSError:
            return None
        try:
            req = json.loads(raw)
            if not isinstance(req, dict) or not req.get("action"):
                raise ValueError("no action")
        except ValueError:
            if age < 10:
                return None
            log("dropping bad request file:", raw[:80])
            req = None
        try:
            os.remove(REQUEST_FILE)
        except OSError:
            pass
        return req

    def do_request(self, req):
        act = req.get("action")
        if act == "refresh":
            self.need_full = True
        elif act == "settings":
            self.settings = norm_settings({**self.settings, **{k: req[k] for k in DEFAULT_SETTINGS if k in req}})
            save_settings(self.settings)
            self.write_status(settings=self.settings)
            if self.disp and self.disp.ser and self.v2:
                self.disp.send_settings(self.settings)
        elif act == "flash":
            self.do_flash(req.get("file") or BUNDLED_FW, req.get("label"))
        else:
            log("unknown request:", act)

    def do_flash(self, path, label=None):
        self.write_status(flashing=True, flash_log=[], flash_started=time.time(), flash_result=None,
                          flash_file=label or os.path.basename(path))
        self.flog(f"flashing {label or path}")
        if self.disp:
            self.disp.close()            # free the ST-LINK's serial side
        self.disp = None
        ok, msg = False, ""
        try:
            check_firmware(path)
            how = flash(path, self.flog)
            self.flog(f"written and verified ({how}); waiting for the board")
            ver = self.wait_for_board()
            ok = True
            msg = f"done - running EinkHub {ver}" if ver else "done - written, but the board did not report a version"
        except Exception as e:  # noqa: BLE001
            msg = f"failed: {e}"
        self.flog(msg)
        self.write_status(flashing=False, flash_result={"ok": ok, "msg": msg, "ts": time.time()})
        self.need_full = True

    def wait_for_board(self, timeout=25):
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.connect()
                ver, _ = self.disp.version()
                if ver:
                    return ver
            except Exception:  # noqa: BLE001 - port re-enumerating
                if self.disp:
                    self.disp.close()
                self.disp = None
            time.sleep(1.5)
        return None

    # ---- serial
    def connect(self):
        if self.disp and self.disp.ser:
            return
        port = self.a.port or find_port()
        self.disp = Display(port, self.on_event, verbose=self.a.verbose)
        self.disp.open()
        log(f"display on {port}")
        ver, _ = self.disp.version()
        self.v2 = ver is not None
        self._ver_checked = time.time()
        self.write_status(state="connected", port=port, firmware=ver or "1.x",
                          connected_since=time.time(), error=None)
        if not self.v2:
            log("firmware 1.x: pages only (iothub display flash for the menu and settings)")
        self.need_full = True

    def push(self):
        if not self.v2 and time.time() - getattr(self, "_ver_checked", 0) > 300:   # re-ask a "1.x" board now and then
            self._ver_checked = time.time()
            ver, _ = self.disp.version(tries=2)
            if ver:
                log(f"board answers VER: EinkHub {ver}")
                self.v2 = True
                self.write_status(firmware=ver)
                self.need_full = True
        full = self.need_full
        self.need_full = self.need_pages = False   # a BOOT seen mid-send sets them again
        if full and self.v2:
            self.disp.send_settings(self.settings)
            self.disp.send_info(info_lines())
        rich = fw_at_least(self.status.get("firmware"), 2, 4)
        pages = build_pages(self.stats)
        self.disp.send_pages(pages, rich)
        self.write_status(last_update=time.time(), pages=[p["title"] for p in pages[:MAX_PAGES]])

    def run(self):
        next_push = 0
        while True:
            try:
                req = self.take_request()
                if req:
                    self.do_request(req)
                    if req.get("action") == "flash":
                        next_push = 0
                self.connect()
                if self.need_full or self.need_pages or time.time() >= next_push:
                    self.push()
                    next_push = time.time() + self.a.interval
                self.disp.drain()
                time.sleep(0.25)
            except KeyboardInterrupt:
                return
            except Exception as e:  # noqa: BLE001 - survive unplugs and hub restarts
                log("error:", e, "- retrying in 5 s")
                if self.disp:
                    self.disp.close()
                self.disp = None
                self.write_status(state="disconnected", error=str(e)[:200])
                for _ in range(20):          # keep answering requests while unplugged
                    req = self.take_request()
                    if req:
                        try:
                            self.do_request(req)
                        except Exception as e2:  # noqa: BLE001
                            log("request:", e2)
                        break
                    time.sleep(0.25)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial port (default: the ST-LINK port, else /dev/ttyACM0)")
    ap.add_argument("--interval", type=float, default=30, help="seconds between updates")
    ap.add_argument("--dry-run", action="store_true", help="print the pages instead of sending")
    ap.add_argument("--flash", metavar="FILE.bin", help="flash this firmware and exit")
    ap.add_argument("--check", metavar="FILE.bin", help="only check that a .bin looks right")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()

    if a.check:
        try:
            print(f"{a.check}: looks like STM32U5 firmware ({check_firmware(a.check)} bytes)")
        except (OSError, ValueError) as e:
            sys.exit(f"{a.check}: {e}")
        return
    if a.flash:
        try:
            print("done via", flash(a.flash))
        except Exception as e:  # noqa: BLE001
            sys.exit(f"flash failed: {e}")
        return
    if a.dry_run:
        for p in build_pages(Stats(), record=False):
            print(json.dumps(p))
        print("About:", " / ".join(l for l in info_lines() if l))
        print("Settings:", load_settings())
        return

    Service(a).run()


if __name__ == "__main__":
    main()
