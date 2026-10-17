#!/usr/bin/env python3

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
import urllib.error
import urllib.request

MAX_PAGES = 8
TREND_HOURS = 24
TREND_POINTS = 72

CONF_DIR = os.path.expanduser("~/.config/iothub")
DATA_DIR = os.path.expanduser("~/iothub-data")
SETTINGS_FILE = os.path.join(CONF_DIR, "display.json")
STATUS_FILE = os.path.join(DATA_DIR, "display.json")
REQUEST_FILE = os.path.join(DATA_DIR, "display.request")
APP_DIR = os.path.expanduser("~/iothub-app")
BUNDLED_FW = os.path.join(APP_DIR, "display", "EinkHub.bin")
BUNDLED_VER = os.path.join(APP_DIR, "display", "VERSION")

DEFAULT_SETTINGS = {"cycle": 0, "invert": 0, "rotate": 0}
CYCLES = (0, 30, 60, 300)

FLASH_BASE = 0x08000000
FLASH_SIZE = 2 * 1024 * 1024
RAM_START, RAM_END = 0x20000000, 0x200C0000 + 4


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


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
        out["rotate"] = int(s.get("rotate", 0)) & 3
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


def hub_port():
    try:
        with open(os.path.join(CONF_DIR, "dashboard.env")) as f:
            for line in f:
                if line.startswith("DASH_PORT="):
                    return int(line.split("=", 1)[1].strip().strip("'\""))
    except (OSError, ValueError):
        pass
    return 8080


def get_json(url, timeout=5):
    try:
        with urllib.request.urlopen(url, timeout=timeout) as r:
            return json.load(r)
    except urllib.error.HTTPError as e:
        try:
            return json.load(e)
        except ValueError:
            raise e from None


def _read(path, default=""):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return default


def local_pi():
    mem = {}
    for line in _read("/proc/meminfo").splitlines():
        k, v = line.split(":", 1)
        mem[k] = int(v.split()[0])
    du = shutil.disk_usage("/")
    t = _read("/sys/class/thermal/thermal_zone0/temp").strip()
    return {
        "temp": int(t) / 1000 if t.isdigit() else None,
        "cpu_pct": None,
        "load": [round(x, 2) for x in os.getloadavg()],
        "mem_used_mb": (mem.get("MemTotal", 0) - mem.get("MemAvailable", 0)) // 1024,
        "mem_total_mb": mem.get("MemTotal", 0) // 1024,
        "disk_used_gb": round(du.used / 1e9, 1), "disk_total_gb": round(du.total / 1e9, 1),
        "uptime_s": int(float(_read("/proc/uptime", "0").split()[0])),
    }


def lan_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        out = subprocess.run(["hostname", "-I"], capture_output=True, text=True).stdout.split()
        return out[0] if out else "?"


def tailscale_name():
    try:
        out = subprocess.run(["tailscale", "status", "--json"], capture_output=True, text=True, timeout=4).stdout
        return (json.loads(out).get("Self", {}).get("DNSName") or "").rstrip(".")
    except (OSError, ValueError, subprocess.SubprocessError):
        return ""


def info_lines(base):
    try:
        ver = get_json(f"{base}/api/health", timeout=3).get("version", "?")
    except (OSError, ValueError):
        ver = "not answering"
    ts = tailscale_name()
    return [f"Hub {ver}", f"LAN {lan_ip()}:{hub_port()}", ts.split(".")[0] + " (Tailscale)" if ts else ""]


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


def fetch_trends(base, metric="temp"):
    try:
        d = get_json(f"{base}/api/history?hours={TREND_HOURS}&metric={metric}", timeout=8)
        return {k: [(float(t), float(v)) for t, v in pts] for k, pts in d.get("series", {}).items()}
    except (OSError, ValueError) as e:
        log("history:", e)
        return {}


def encode_trend(points, now=None):
    now = now or time.time()
    start = now - TREND_HOURS * 3600
    width = (now - start) / TREND_POINTS
    sums = [0.0] * TREND_POINTS
    counts = [0] * TREND_POINTS
    for ts, v in points:
        i = int((ts - start) / width)
        if 0 <= i < TREND_POINTS:
            sums[i] += v
            counts[i] += 1
    vals = [sums[i] / counts[i] if counts[i] else None for i in range(TREND_POINTS)]
    real = [v for v in vals if v is not None]
    if len(real) < 2:
        return None
    lo, hi = min(real), max(real)
    if hi - lo < 1.0:
        mid = (hi + lo) / 2
        lo, hi = mid - 0.5, mid + 0.5
    chars = "".join("~" if v is None else chr(48 + round(63 * (v - lo) / (hi - lo))) for v in vals)
    return f"{lo:.1f}", f"{hi:.1f}", chars


def build_pages(base):
    pages = []
    try:
        data = get_json(f"{base}/api/nodes")
        health = get_json(f"{base}/api/health")
    except (OSError, ValueError) as e:
        p = local_pi()
        pages.append(("HUB", "DOWN", "", "dashboard not answering", "systemctl status iothub", None))
        pages.append(("PI", num(p["temp"]), "C",
                      f"load {p['load'][0]:.2f}",
                      f"RAM {pct(p['mem_used_mb'], p['mem_total_mb'])}"
                      f"  disk {pct(p['disk_used_gb'], p['disk_total_gb'])}", None))
        log("hub API:", e)
        return pages

    nodes = data.get("nodes", [])
    pi = next((n for n in nodes if n.get("is_pi")), None)
    esp = [n for n in nodes if not n.get("is_pi")]
    online = sum(1 for n in esp if n.get("status") == "online")
    alerts = [a for a in data.get("alerts", []) if not a.get("ack")]

    if alerts:
        crit = sum(1 for a in alerts if a.get("level") == "crit")
        value = f"{len(alerts)}"
        unit = "alert" if len(alerts) == 1 else "alerts"
        line2 = (alerts[0].get("title") or alerts[0].get("msg") or "")[:30]
        title = "HUB  !" if crit else "HUB"
    else:
        value, unit, title = "OK", "", "HUB"
        line2 = f"v{health.get('version', '?')}  up {dur(health.get('uptime_s'))}"
    if not health.get("mqtt", data.get("mqtt")):
        value, unit, line2 = "MQTT", "down", "broker not connected"
    pages.append((title, value, unit, f"{online}/{len(esp)} nodes online", line2, None))
    trends = fetch_trends(base)

    room = MAX_PAGES - len(pages) - 1
    for n in esp[:room]:
        info = n.get("info") or {}
        is_on = n.get("status") == "online"
        hum = n.get("hum")
        line1 = f"hum {hum:.0f}%" if hum is not None else (info.get("sensor") or "")
        if is_on:
            line2 = "online"
        else:
            ts = n.get("temp_ts")
            line2 = f"OFF {dur(time.time() - ts)}" if ts else "OFFLINE"
        pages.append(((n.get("label") or n.get("id") or "node").upper()[:16],
                      num(n.get("temp")), "C", line1, line2, encode_trend(trends.get(n.get("id"), []))))
    if len(esp) > room:
        log(f"note: {len(esp) - room} node(s) not shown (max {MAX_PAGES} pages)")

    pinfo = (pi or {}).get("info") or {}
    if pinfo:
        load = (pinfo.get("load") or [0])[0]
        trend = encode_trend(trends.get((pi or {}).get("id", "pi"), []))
        if trend:
            pages.append(("PI  CPU TEMP", num((pi or {}).get("temp")), "C",
                          f"CPU {num(pinfo.get('cpu_pct'), '{:.0f}')}%",
                          f"RAM {pct(pinfo.get('mem_used_mb'), pinfo.get('mem_total_mb'))}", trend))
        else:
            pages.append(("PI", num((pi or {}).get("temp")), "C",
                          f"CPU {num(pinfo.get('cpu_pct'), '{:.0f}')}%  load {load:.2f}",
                          f"RAM {pct(pinfo.get('mem_used_mb'), pinfo.get('mem_total_mb'))}"
                          f"  disk {pct(pinfo.get('disk_used_gb'), pinfo.get('disk_total_gb'))}", None))
    else:
        p = local_pi()
        pages.append(("PI", num(p["temp"]), "C", f"load {p['load'][0]:.2f}",
                      f"RAM {pct(p['mem_used_mb'], p['mem_total_mb'])}"
                      f"  disk {pct(p['disk_used_gb'], p['disk_total_gb'])}", None))
    return pages


def check_firmware(path):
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
    hits = sorted(glob.glob(os.path.expanduser(
        "~/.arduino15/packages/STMicroelectronics/tools/xpack-openocd/*/bin/openocd")))
    apt = shutil.which("openocd")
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
        except Exception as e:
            errors.append(f"{fn.__name__.split('_')[1]}: {e}")
            logf(errors[-1])
    raise RuntimeError("; ".join(errors))


def find_port():
    for pat in ("/dev/serial/by-id/*STLINK*", "/dev/serial/by-id/*STMicroelectronics*"):
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[0]
    return "/dev/ttyACM0"


def clean(s, n):
    s = str(s).replace("|", "/")
    return "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in s)[:n]


class Display:

    def __init__(self, port, on_event, verbose=False):
        import serial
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
        except Exception:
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
        if msg.startswith(("REFRESH", "BUTTON", "BOOT", "JOY", "SET", "REQ")) or self.verbose:
            log("display:", msg)
        self.on_event(msg)

    def drain(self):
        while self.ser.in_waiting:
            self.handle(self.ser.readline().decode(errors="replace").strip())

    def version(self):
        try:
            for l in self.cmd("VER", timeout=5):
                if l.startswith("VER "):
                    parts = l.split()
                    joy = next((p.split("=")[1] == "1" for p in parts if p.startswith("joy=")), None)
                    return (parts[2] if len(parts) > 2 else "?"), joy
        except RuntimeError:
            pass
        return None, None

    def send_settings(self, s):
        for k in ("cycle", "invert", "rotate"):
            self.cmd(f"CFG|{k}|{s[k]}")

    def send_info(self, lines):
        self.cmd("INFO|" + "|".join(clean(l, 39) for l in lines))

    def send_pages(self, pages):
        self.cmd("HELLO")
        for i, (title, value, unit, l1, l2, trend) in enumerate(pages[:MAX_PAGES]):
            self.cmd("|".join(["PAGE", str(i), clean(title, 19), clean(value, 19),
                               clean(unit, 9), clean(l1, 31), clean(l2, 31)]))
            if trend:
                lo, hi, chars = trend
                self.cmd(f"TREND|{i}|{lo}|{hi}|{TREND_HOURS}h|{chars}")
        self.cmd(f"COUNT|{min(len(pages), MAX_PAGES)}")
        self.cmd("END")


class Service:
    def __init__(self, a, base):
        self.a, self.base = a, base
        self.disp = None
        self.settings = load_settings()
        self.status = read_json(STATUS_FILE, {})
        self.status.update({"state": "starting", "error": None, "settings": self.settings,
                            "bundled": bundled_version(), "flashing": False})
        self.status.setdefault("flash_log", [])
        self.need_full = True
        self.need_pages = False
        self.v2 = False
        self.write_status()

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

    def on_event(self, msg):
        if msg.startswith("BOOT"):
            parts = msg.split()
            self.write_status(firmware=parts[2] if len(parts) > 2 else None, last_boot=time.time())
            self.v2 = True
            self.need_full = True
        elif msg.startswith("JOY"):
            self.write_status(joystick=msg.endswith("connected"))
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

    def take_request(self):
        try:
            with open(REQUEST_FILE) as f:
                raw = f.read()
            os.remove(REQUEST_FILE)
        except OSError:
            return None
        try:
            req = json.loads(raw) if raw.strip().startswith("{") else {"action": raw.strip()}
        except ValueError:
            log("bad request file:", raw[:80])
            return None
        return req if isinstance(req, dict) else None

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
            self.disp.close()
        self.disp = None
        ok, msg = False, ""
        try:
            check_firmware(path)
            how = flash(path, self.flog)
            self.flog(f"written and verified ({how}); waiting for the board")
            ver = self.wait_for_board()
            ok = True
            msg = f"done - running EinkHub {ver}" if ver else "done - written, but the board did not report a version"
        except Exception as e:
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
            except Exception:
                if self.disp:
                    self.disp.close()
                self.disp = None
            time.sleep(1.5)
        return None

    def connect(self):
        if self.disp and self.disp.ser:
            return
        port = self.a.port or find_port()
        self.disp = Display(port, self.on_event, verbose=self.a.verbose)
        self.disp.open()
        log(f"display on {port}, hub at {self.base}")
        ver, joy = self.disp.version()
        self.v2 = ver is not None
        self.write_status(state="connected", port=port, firmware=ver or "1.x", joystick=joy,
                          connected_since=time.time(), error=None)
        if not self.v2:
            log("firmware 1.x: pages only (flash 2.x for the joystick menu and settings)")
        self.need_full = True

    def push(self):
        full = self.need_full
        self.need_full = self.need_pages = False
        if full and self.v2:
            self.disp.send_settings(self.settings)
            self.disp.send_info(info_lines(self.base))
        pages = build_pages(self.base)
        self.disp.send_pages(pages)
        self.write_status(last_update=time.time(), pages=[p[0] for p in pages[:MAX_PAGES]])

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
            except Exception as e:
                log("error:", e, "- retrying in 5 s")
                if self.disp:
                    self.disp.close()
                self.disp = None
                self.write_status(state="disconnected", error=str(e)[:200])
                for _ in range(20):
                    req = self.take_request()
                    if req:
                        try:
                            self.do_request(req)
                        except Exception as e2:
                            log("request:", e2)
                        break
                    time.sleep(0.25)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial port (default: the ST-LINK port, else /dev/ttyACM0)")
    ap.add_argument("--hub", help="hub base URL (default: http://127.0.0.1:<DASH_PORT>)")
    ap.add_argument("--interval", type=float, default=30, help="seconds between updates")
    ap.add_argument("--dry-run", action="store_true", help="print the pages instead of sending")
    ap.add_argument("--flash", metavar="FILE.bin", help="flash this firmware and exit")
    ap.add_argument("--check", metavar="FILE.bin", help="only check that a .bin looks right")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    base = (a.hub or f"http://127.0.0.1:{hub_port()}").rstrip("/")

    if a.check:
        try:
            print(f"{a.check}: looks like STM32U5 firmware ({check_firmware(a.check)} bytes)")
        except (OSError, ValueError) as e:
            sys.exit(f"{a.check}: {e}")
        return
    if a.flash:
        try:
            print("done via", flash(a.flash))
        except Exception as e:
            sys.exit(f"flash failed: {e}")
        return
    if a.dry_run:
        for p in build_pages(base):
            t = p[5]
            print(" | ".join(map(str, p[:5])), f"| trend {t[0]}..{t[1]} {t[2]}" if t else "| no trend")
        print("About:", " / ".join(l for l in info_lines(base) if l))
        print("Settings:", load_settings())
        return

    Service(a, base).run()


if __name__ == "__main__":
    main()
