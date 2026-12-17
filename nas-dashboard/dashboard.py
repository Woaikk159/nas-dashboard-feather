#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""fnOS sci-fi HUD dashboard rendered straight to /dev/fb0 at up to 60 fps.

Pipeline:
  * Everything static (cards, titles, labels, grids, tiles) is painted once into
    a transparent RGBA "chrome" layer, alpha edges are un-premultiplied, and the
    layer is cut into small opaque tiles.
  * The background (gradient + dot grid + aurora + parallax stars) and chrome
    are composited per horizontal band; one band is refreshed per frame, so the
    whole scene stays smooth without periodic spikes (~10 Hz full refresh).
  * Each frame copies the cached scene, draws only the animated elements
    (gauges, ticks, clock, charts, pulses, sweep) and blits the RGBA buffer
    directly into the XRGB8888 framebuffer with numpy (no channel conversion).
"""

import argparse
import ctypes
import fcntl
import gc
import glob
import json
import math
import mmap
import os
import random
import re
import signal
import socket
import subprocess
import threading
import time
import traceback
from collections import deque

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFont

W, H = 1920, 1080
FPS = 60.0
FB_DEV = "/dev/fb0"
TTY_DEV = "/dev/tty1"
RESAMPLE = getattr(Image, "Resampling", Image)
HIST = 180  # samples, 0.5 s each -> 90 s
PC_OFFLINE_S = 5.0  # last PC packet older than this -> OFFLINE / zero history
BAND_H = 90
NB = H // BAND_H
TILE_W, TILE_H = 96, 90

# ----------------------------------------------------------------------------
# palette (standard RGB; the RGBA canvas stores B,G,R bytes so the framebuffer
# receives native XRGB8888 without any per-pixel conversion)
# ----------------------------------------------------------------------------
BG_TOP = (5, 8, 22)
BG_BOT = (8, 13, 34)
CARD = (11, 18, 42)
CARD2 = (15, 25, 56)
BORDER = (40, 58, 106)
TITLE_FG = (235, 244, 255)
TEXT = (240, 248, 255)
MUTED = (132, 150, 186)
FAINT = (92, 108, 144)
CYAN = (56, 189, 248)
VIOLET = (167, 139, 250)
PINK = (244, 114, 182)
GREEN = (52, 211, 153)
AMBER = (251, 191, 36)
RED = (248, 113, 113)

FONT_PATHS = {
    "num": ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0),
    "reg": ("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0),
    "mono": ("/usr/share/fonts/truetype/hack/Hack-Regular.ttf", 0),
    "monob": ("/usr/share/fonts/truetype/hack/Hack-Bold.ttf", 0),
    "zh": ("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 2),
    "zhb": ("/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc", 2),
}
_font_cache = {}


def F(kind, size):
    key = (kind, size)
    f = _font_cache.get(key)
    if f is None:
        path, idx = FONT_PATHS[kind]
        f = ImageFont.truetype(path, size, index=idx)
        _font_cache[key] = f
    return f


def bgr(c):
    return (c[2], c[1], c[0])


def mix(a, b, t):
    t = max(0.0, min(1.0, t))
    return (
        int(a[0] + (b[0] - a[0]) * t),
        int(a[1] + (b[1] - a[1]) * t),
        int(a[2] + (b[2] - a[2]) * t),
    )


def read_file(path, default=""):
    try:
        with open(path) as fh:
            return fh.read()
    except Exception:
        return default


def fmt_bytes(n):
    n = float(n)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024.0 or unit == "TB":
            if unit == "B":
                return f"{n:.0f} B"
            return f"{n:.2f} {unit}" if n < 10 else f"{n:.1f} {unit}"
        n /= 1024.0
    return f"{n:.1f} TB"


def fmt_rate(bps):
    bps = abs(float(bps))
    if bps >= 1024.0 * 1024.0:
        return f"{bps / 1048576.0:.2f} MB/s"
    if bps >= 1024.0:
        return f"{bps / 1024.0:.1f} KB/s"
    return f"{bps:.0f} B/s"


def temp_color(v):
    if v is None:
        return FAINT
    if v < 50:
        return GREEN
    if v < 65:
        return CYAN
    if v < 78:
        return AMBER
    return RED


def zh(d, xy, s, size, fill, anchor="la", bold=False):
    d.text(xy, s, font=F("zhb" if bold else "zh", size), fill=fill, anchor=anchor)


# ----------------------------------------------------------------------------
# colour-swapping draw proxy with cached text masks
# ----------------------------------------------------------------------------
_COLOR_METHODS = {
    "rectangle", "rounded_rectangle", "line", "arc", "ellipse", "polygon",
    "pieslice", "chord", "point", "bitmap",
}
_len_cache = {}
_mask_cache = {}
_text_solid_cache = {}


class FastDraw:
    """Draw proxy: swaps R/B so an RGBA canvas holds B,G,R,A bytes, caches text glyph masks."""

    def __init__(self, img):
        self._img = img
        self._d = ImageDraw.Draw(img)

    def __getattr__(self, name):
        attr = getattr(self._d, name)
        if name in _COLOR_METHODS:
            def call(*a, **kw):
                for k in ("fill", "outline", "stroke_fill"):
                    v = kw.get(k)
                    if isinstance(v, tuple) and len(v) == 3:
                        kw[k] = (v[2], v[1], v[0])
                return attr(*a, **kw)
            return call
        return attr

    def textlength(self, text, font=None, **kw):
        key = (id(font), text)
        v = _len_cache.get(key)
        if v is None:
            v = self._d.textlength(text, font=font, **kw)
            _len_cache[key] = v
        return v

    def text(self, xy, text, font=None, fill=None, anchor=None, **kw):
        if kw or not text:
            if isinstance(fill, tuple) and len(fill) == 3:
                fill = (fill[2], fill[1], fill[0])
            return self._d.text(xy, text, font=font, fill=fill, anchor=anchor, **kw)
        key = (id(font), text, anchor)
        sp = _mask_cache.get(key)
        if sp is None:
            try:
                x0, y0, x1, y1 = font.getbbox(text, anchor=anchor)
            except Exception:
                return self._d.text(xy, text, font=font, fill=(fill[2], fill[1], fill[0]), anchor=anchor)
            pad = 2
            w = max(1, int(math.ceil(x1 - x0))) + pad * 2
            h = max(1, int(math.ceil(y1 - y0))) + pad * 2
            if w > 1800 or h > 400:
                return self._d.text(xy, text, font=font, fill=(fill[2], fill[1], fill[0]), anchor=anchor)
            mask = Image.new("L", (w, h), 0)
            ImageDraw.Draw(mask).text((pad - x0, pad - y0), text, font=font, fill=255, anchor=anchor)
            sp = (mask, x0 - pad, y0 - pad)
            if len(_mask_cache) > 3200:
                _mask_cache.pop(next(iter(_mask_cache)))
            _mask_cache[key] = sp
        mask, ox, oy = sp
        skey = (fill, mask.size)
        solid = _text_solid_cache.get(skey)
        if solid is None:
            solid = Image.new("RGBA", mask.size, bgr(fill) + (255,))
            if len(_text_solid_cache) > 6000:
                _text_solid_cache.pop(next(iter(_text_solid_cache)))
            _text_solid_cache[skey] = solid
        self._img.paste(solid, (int(round(xy[0] + ox)), int(round(xy[1] + oy))), mask)
        return None


# ----------------------------------------------------------------------------
# glow sprites (cached)
# ----------------------------------------------------------------------------
_radial_cache = {}
_solid_glow_cache = {}


def radial_mask(r, peak):
    r = max(2, int(r))
    peak = round(max(0.03, min(1.0, float(peak))) / 0.05) * 0.05
    key = (r, peak)
    m = _radial_cache.get(key)
    if m is not None:
        return m
    n = 48
    im = Image.new("L", (n, n), 0)
    px = im.load()
    for y in range(n):
        fy = (y + 0.5) / n * 2.0 - 1.0
        for x in range(n):
            fx = (x + 0.5) / n * 2.0 - 1.0
            dist = math.hypot(fx, fy)
            if dist < 1.0:
                a = 1.0 - dist
                px[x, y] = int(255 * min(1.0, a * a * peak))
    m = im.resize((2 * r, 2 * r), RESAMPLE.BILINEAR)
    _radial_cache[key] = m
    return m


def paste_glow(img, cx, cy, r, color, peak):
    r = max(3, int(r))
    m = radial_mask(r, peak)
    key = (color, m.size)
    solid = _solid_glow_cache.get(key)
    if solid is None:
        solid = Image.new("RGBA", m.size, bgr(color) + (255,))
        if len(_solid_glow_cache) > 4000:
            _solid_glow_cache.pop(next(iter(_solid_glow_cache)))
        _solid_glow_cache[key] = solid
    img.paste(solid, (int(cx - r), int(cy - r)), m)


# ----------------------------------------------------------------------------
# data collection
# ----------------------------------------------------------------------------
def port_open(port, host="127.0.0.1", timeout=0.4):
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except Exception:
        return False


class SlowChecks(threading.Thread):
    """Docker container count + local service ports, refreshed every 5 s."""

    def __init__(self):
        super().__init__(daemon=True)
        self._lock = threading.Lock()
        self._state = {"web": False, "smb": False, "ssh": False, "docker": False, "containers": 0}
        self._state = self._check()

    def snapshot(self):
        with self._lock:
            return dict(self._state)

    def run(self):
        while True:
            time.sleep(10.0)
            st = self._check()
            with self._lock:
                self._state = st

    def _check(self):
        st = {
            "web": port_open(5666),
            "smb": port_open(445),
            "ssh": port_open(22),
            "docker": os.path.exists("/var/run/docker.sock"),
            "containers": 0,
        }
        if st["docker"]:
            try:
                r = subprocess.run(
                    ["docker", "ps", "--format", "{{.Names}}"],
                    capture_output=True,
                    text=True,
                    timeout=4,
                )
                if r.returncode == 0:
                    st["containers"] = len([x for x in r.stdout.splitlines() if x.strip()])
            except Exception:
                pass
        return st


class PcFeed:
    """UDP receiver for FeatherMonitor --push telemetry coming from the local PC."""

    def __init__(self, port=None):
        self.port = int(port if port is not None else os.environ.get("FEATHER_UDP_PORT", "8091"))
        self.lock = threading.Lock()
        self.data = None
        self.recv_t = 0.0
        self.sock = None
        self.cpu_hist = deque([0.0] * HIST, maxlen=HIST)
        self.rx_hist = deque([0.0] * HIST, maxlen=HIST)
        self.tx_hist = deque([0.0] * HIST, maxlen=HIST)
        self._last_hist_t = 0.0
        self.prev = None
        self.period = 1.0
        self._thread = None

    def start(self):
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.bind(("0.0.0.0", self.port))
            s.settimeout(0.5)
            self.sock = s
        except Exception as e:
            print("pc feed bind failed:", e, flush=True)
            self.sock = None
            return False
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()
        return True

    def _run(self):
        while True:
            try:
                raw, _addr = self.sock.recvfrom(8192)
            except Exception:
                continue
            try:
                d = json.loads(raw.decode("utf-8", "replace"))
            except Exception:
                continue
            if not isinstance(d, dict) or d.get("t") != "pc":
                continue
            with self.lock:
                now = time.monotonic()
                if self.recv_t > 0.0:
                    gap = now - self.recv_t
                    if 0.2 < gap < 5.0:
                        self.period += (gap - self.period) * 0.2
                self.prev = self.data
                self.data = d
                self.recv_t = now

    def snapshot(self):
        with self.lock:
            if self.data is None:
                return None, 999.0
            return dict(self.data), max(0.0, time.monotonic() - self.recv_t)

    def display_snapshot(self, now):
        """Latest packet, interpolated from the previous one over one push period.

        FeatherMonitor pushes about once per second; interpolating in the receiver
        turns the 1 Hz step into a continuous ramp so rings/bars/history do not
        jump once per second.
        """
        with self.lock:
            if self.data is None:
                return None, 999.0
            cur = dict(self.data)
            prev = self.prev
            age = max(0.0, now - self.recv_t)
            period = max(0.2, self.period)
        if prev is not None and age < period:
            f = age / period
            for k, v in cur.items():
                p = prev.get(k)
                if k == "threads" and isinstance(v, list) and isinstance(p, list):
                    cur[k] = [
                        pa + (va - pa) * f
                        if isinstance(pa, (int, float)) and isinstance(va, (int, float)) and pa >= 0 and va >= 0
                        else va
                        for pa, va in zip(p, v)
                    ]
                elif isinstance(v, (int, float)) and isinstance(p, (int, float)) and p >= 0 and v >= 0:
                    cur[k] = p + (v - p) * f
        return cur, age

    def sample_hist(self, now):
        if now - self._last_hist_t < 0.5:
            return
        self._last_hist_t = now
        data, age = self.display_snapshot(now)
        if data is None or age > PC_OFFLINE_S:
            self.cpu_hist.append(0.0)
            self.rx_hist.append(0.0)
            self.tx_hist.append(0.0)
            return
        try:
            cpu = max(0.0, min(100.0, float(data.get("cpu_total", 0.0))))
        except Exception:
            cpu = 0.0
        self.cpu_hist.append(cpu)
        self.rx_hist.append(max(0.0, float(data.get("net_down") or 0.0)) / 1024.0)
        self.tx_hist.append(max(0.0, float(data.get("net_up") or 0.0)) / 1024.0)

    def seed_demo(self):
        """Synthetic PC snapshot used by --preview when no live push is arriving."""
        threads = [max(0, min(100, int(round(28 + 20 * math.sin(i * 1.7) + 10 * math.sin(i * 0.9 + 1))))) for i in range(20)]
        threads[3] = 66
        threads[7] = 51
        self.data = {
            "t": "pc", "host": "PC-HOST",
            "cpu_name": "12th Gen Intel Core i7-12700KF",
            "cpu_total": 24.0, "cpu_cores": 12, "cpu_threads": 20, "cpu_mhz": 4850,
            "threads": threads,
            "gpu_name": "NVIDIA GeForce GTX 1650",
            "gpu_util": 36.0, "gpu_mem_used": 1496350720, "gpu_mem_total": 4294967296,
            "gpu_temp": 42.0, "gpu_power": 26.5, "gpu_clock": 1245,
            "cpu_temp": 56.0, "cpu_fan_rpm": 2667,
            "mem_pct": 42.4, "mem_total": 34181566464, "mem_used": 14494814208, "mem_avail": 19686752256,
            "net_name": "以太网 2", "net_down": 4800000.0, "net_up": 520000.0,
            "disk_read": 120000.0, "disk_write": 80000.0, "disk_active": 3.0,
            "vols": [
                {"l": "C", "label": "系统盘", "used": 90000000000.0, "total": 429500000000.0},
                {"l": "D", "label": "本地磁盘", "used": 52865167360.0, "total": 594400000000.0},
            ],
            "pwr_cpu": 102.8, "pwr_cpu_core": 96.0, "temp_board": 27.9,
        }
        self.recv_t = time.monotonic()
        cpu, rx, tx = [], [], []
        for i in range(HIST):
            x = i / 10.0
            cpu.append(max(0.0, 24 + 14 * math.sin(x * 0.8 + 0.4) + 7 * math.sin(x * 2.3) + (14 if 6 < x % 12 < 8 else 0)))
            rx.append(max(0.0, 2000 + 1200 * math.sin(x * 0.9) + 600 * math.sin(x * 2.7 + 1) + (900 if 11 < x < 15 else 0)))
            tx.append(max(0.0, 400 + 240 * math.sin(x * 1.3 + 2) + 120 * math.sin(x * 3.1 + 0.5)))
        self.cpu_hist = deque(cpu, maxlen=HIST)
        self.rx_hist = deque(rx, maxlen=HIST)
        self.tx_hist = deque(tx, maxlen=HIST)


class Stats:
    def __init__(self):
        self.hostname = socket.gethostname()
        issue_txt = read_file("/etc/issue")
        m = re.search(r"OS version:\s*(.+)", issue_txt)
        self.osver = m.group(1).strip() if m else "fnOS"
        m = re.search(r"IPv4 for \S+:\s*([\d.]+)", issue_txt)
        ip = m.group(1) if m else ""
        if not ip:
            try:
                ip = socket.gethostbyname(self.hostname)
            except Exception:
                ip = "127.0.0.1"
        self.ip = ip
        self.kernel = os.uname().release
        model = ""
        for line in read_file("/proc/cpuinfo").splitlines():
            if line.startswith("model name"):
                model = line.split(":", 1)[1].strip()
                break
        self.cpumodel = (
            model.replace("(R)", "").replace("(TM)", "").replace(" CPU", "").replace("  ", " ").strip()
        )
        self.iface = self._pick_iface()
        self.ncores = max(1, min(8, len([l for l in read_file("/proc/stat").splitlines() if re.match(r"cpu\d+", l)])))

        self.cpu_pct = 0.0
        self.cores = [0.0] * self.ncores
        self.mem_pct = 0.0
        self.mem_total_kb = 1
        self.mem_used_kb = 0
        self.load = (0.0, 0.0, 0.0)
        self.uptime_s = 0.0
        self.tm = time.localtime()
        self.rx_bps = 0.0
        self.tx_bps = 0.0
        self.rx_hist = deque([0.0] * HIST, maxlen=HIST)
        self.tx_hist = deque([0.0] * HIST, maxlen=HIST)
        self.disk_r_bps = 0.0
        self.disk_w_bps = 0.0
        self.temps = {}
        self.pools = []

        # ---- Feather panel extras: histories, RAPL power, iGPU, cpufreq ----
        self.cpu_hist = deque([0.0] * HIST, maxlen=HIST)
        self.power_hist = deque([0.0] * HIST, maxlen=HIST)
        self.cpu_freq_ghz = 0.0
        self.rapl_paths = {}
        self._rapl_max = {}
        for base in sorted(glob.glob("/sys/class/powercap/intel-rapl*")):
            nm = read_file(base + "/name").strip()
            if nm.startswith("package"):
                self.rapl_paths["pkg"] = base
            elif nm in ("core", "dram"):
                self.rapl_paths[nm] = base
        for k, base in self.rapl_paths.items():
            try:
                self._rapl_max[k] = int(read_file(base + "/max_energy_range_uj").strip() or "0")
            except Exception:
                self._rapl_max[k] = 0
        self.power_w = {"pkg": None, "core": None, "dram": None}
        self._pwr_prev = None
        self._pwr_prev_t = 0.0
        self.gpu_busy_pct = None
        self.gpu_freq_mhz = None
        self._rc6_path = ""
        for cand in glob.glob("/sys/class/drm/card*/gt/gt0/rc6_residency_ms") + glob.glob("/sys/class/drm/card*/power/rc6_residency_ms"):
            self._rc6_path = cand
            break
        self._gpu_freq_path = ""
        for cand in glob.glob("/sys/class/drm/card*/gt/gt0/rps_cur_freq_mhz") + glob.glob("/sys/class/drm/card*/gt_cur_freq_mhz"):
            self._gpu_freq_path = cand
            break
        self._prev_rc6 = None
        self._prev_rc6_t = 0.0
        self._read_freq()

        self._prev_stat = None
        self._prev_net = None
        self._last_net_t = 0.0
        self._prev_disk = None
        self._last_slow_t = 0.0
        self._last_misc_t = 0.0
        self._last_cpu_t = 0.0
        self._cpu_acc = []
        self._cpu_acc_t = 0.0
        self.cpu_raw = 0.0
        self.core_raw = [0.0] * self.ncores

    def _pick_iface(self):
        names = []
        for line in read_file("/proc/net/dev").splitlines()[2:]:
            if ":" in line:
                names.append(line.split(":", 1)[0].strip())
        if "enp2s0" in names:
            return "enp2s0"
        for n in names:
            if n != "lo":
                return n
        return "lo"

    def _read_stat(self):
        res = []
        for line in read_file("/proc/stat").splitlines():
            parts = line.split()
            if not parts:
                continue
            name = parts[0]
            if name == "cpu" or re.fullmatch(r"cpu\d+", name):
                vals = [int(x) for x in parts[1:]]
                idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
                res.append((sum(vals), idle))
        return res

    def _read_net(self):
        for line in read_file("/proc/net/dev").splitlines():
            if ":" not in line:
                continue
            name, _, rest = line.partition(":")
            if name.strip() == self.iface:
                p = rest.split()
                return int(p[0]), int(p[8])
        return 0, 0

    def _read_disk(self):
        rd = wr = 0
        for line in read_file("/proc/diskstats").splitlines():
            p = line.split()
            if len(p) > 9 and p[2] in ("sda", "sdb", "sdc", "sdd", "nvme0n1", "nvme1n1"):
                rd += int(p[5])
                wr += int(p[9])
        return rd, wr

    def _read_temps(self):
        t = dict(self.temps)
        drives = []
        for hw in sorted(glob.glob("/sys/class/hwmon/hwmon*")):
            name = read_file(hw + "/name").strip()
            raw = read_file(hw + "/temp1_input").strip()
            if not raw:
                continue
            try:
                v = int(raw) / 1000.0
            except Exception:
                continue
            if name == "coretemp":
                t["cpu"] = v
                cores = []
                for idx in range(2, 9):
                    extra = read_file(hw + "/temp%d_input" % idx).strip()
                    if not extra:
                        break
                    try:
                        cores.append(int(extra) / 1000.0)
                    except Exception:
                        break
                t["cores"] = cores
            elif name == "drivetemp":
                drives.append(v)
            elif name == "i915":
                t["gpu"] = v
            elif name == "acpitz":
                b = v
                for idx in range(2, 6):
                    extra = read_file(hw + "/temp%d_input" % idx).strip()
                    if extra:
                        try:
                            b = max(b, int(extra) / 1000.0)
                        except Exception:
                            pass
                t["board"] = max(t.get("board", 0.0), b)
        if "cpu" not in t:
            for z in glob.glob("/sys/class/thermal/thermal_zone*"):
                if read_file(z + "/type").strip() == "x86_pkg_temp":
                    raw = read_file(z + "/temp").strip()
                    if raw:
                        t["cpu"] = int(raw) / 1000.0
        t["drives"] = sorted(drives, reverse=True)
        self.temps = t

    def _read_freq(self):
        vals = []
        for p in glob.glob("/sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq"):
            raw = read_file(p).strip()
            if raw:
                try:
                    vals.append(int(raw))
                except Exception:
                    pass
        self.cpu_freq_ghz = (sum(vals) / len(vals) / 1e6) if vals else 0.0

    def _read_power(self, append=True):
        """RAPL energy counters -> watts (package / core / dram), 0.5 s cadence."""
        if not self.rapl_paths:
            if append:
                self.power_hist.append(0.0)
            return
        tm = time.monotonic()
        cur = {}
        for k, base in self.rapl_paths.items():
            raw = read_file(base + "/energy_uj").strip()
            if not raw:
                continue
            try:
                cur[k] = int(raw)
            except Exception:
                pass
        if not cur:
            self._pwr_prev = None
            if append:
                self.power_hist.append(0.0)
            return
        if self._pwr_prev is not None and self._pwr_prev_t:
            dt = tm - self._pwr_prev_t
            if dt >= 0.1:
                for k, v in cur.items():
                    pv = self._pwr_prev.get(k)
                    if pv is None:
                        continue
                    d = v - pv
                    if d < 0:
                        d += self._rapl_max.get(k, 0) or 0
                    w = max(0.0, min(500.0, d / dt / 1e6))
                    old = self.power_w.get(k)
                    if old is None:
                        self.power_w[k] = w
                    else:
                        self.power_w[k] = old + (w - old) * (1.0 - math.exp(-dt / 1.2))
                self._pwr_prev = cur
                self._pwr_prev_t = tm
        else:
            self._pwr_prev = cur
            self._pwr_prev_t = tm
        if append:
            self.power_hist.append(self.power_w.get("pkg") or 0.0)

    def _read_gpu_busy(self):
        """iGPU activity approximated from RC6 residency + GT frequency."""
        if not self._rc6_path:
            return
        raw = read_file(self._rc6_path).strip()
        if not raw:
            return
        try:
            v = int(raw)
        except Exception:
            return
        tm = time.monotonic()
        if self._prev_rc6 is not None and self._prev_rc6_t:
            dt = tm - self._prev_rc6_t
            if dt >= 0.1:
                d = v - self._prev_rc6
                busy = max(0.0, min(100.0, 100.0 * (1.0 - d / (dt * 1000.0))))
                old = self.gpu_busy_pct
                self.gpu_busy_pct = busy if old is None else old + (busy - old) * (1.0 - math.exp(-dt / 0.8))
                self._prev_rc6 = v
                self._prev_rc6_t = tm
        else:
            self._prev_rc6 = v
            self._prev_rc6_t = tm
        if self._gpu_freq_path:
            fr = read_file(self._gpu_freq_path).strip()
            if fr:
                try:
                    self.gpu_freq_mhz = int(fr)
                except Exception:
                    pass

    def _read_pools(self):
        mounts = {}
        for line in read_file("/proc/mounts").splitlines():
            p = line.split()
            if len(p) >= 3:
                mounts[p[1]] = (p[0], p[2])
        pools = []
        for label, mount in (("存储卷 2", "/vol2"), ("存储卷 1", "/vol1"), ("系统盘", "/")):
            try:
                v = os.statvfs(mount)
            except Exception:
                continue
            total = v.f_blocks * v.f_frsize
            free = v.f_bavail * v.f_frsize
            used = max(0, total - free)
            pct = 100.0 * used / total if total else 0.0
            dev, fs = mounts.get(mount, ("", ""))
            pools.append(dict(label=label, mount=mount, fs=fs or "-", total=total, used=used, pct=pct))
        self.pools = pools

    def update(self, now):
        # ---- CPU (0.25 s windowed rates, then exponential smoothing) ----
        st = self._read_stat()
        cpu_dt = now - self._last_cpu_t if self._last_cpu_t else 0.0
        self._last_cpu_t = now
        if self._prev_stat and len(st) == len(self._prev_stat):
            if len(self._cpu_acc) != len(st):
                self._cpu_acc = [[0, 0] for _ in st]
            for i, (tot, idle) in enumerate(st):
                pt, pi = self._prev_stat[i]
                dtot = tot - pt
                if dtot > 0:
                    acc = self._cpu_acc[i]
                    acc[0] += dtot
                    acc[1] += idle - pi
            if cpu_dt > 0:
                self._cpu_acc_t += cpu_dt
            if self._cpu_acc_t >= 0.25:
                for i, (dtot, didle) in enumerate(self._cpu_acc):
                    pct = 0.0 if dtot <= 0 else max(0.0, min(100.0, (1.0 - didle / float(dtot)) * 100.0))
                    if i == 0:
                        self.cpu_raw = pct
                    elif i - 1 < len(self.core_raw):
                        self.core_raw[i - 1] = pct
                    self._cpu_acc[i] = [0, 0]
                self._cpu_acc_t = 0.0
        self._prev_stat = st
        if cpu_dt > 0:
            k_cpu = 1.0 - math.exp(-cpu_dt / 0.6)
            self.cpu_pct += (self.cpu_raw - self.cpu_pct) * k_cpu
            k_core = 1.0 - math.exp(-cpu_dt / 1.1)
            for i in range(min(len(self.core_raw), len(self.cores))):
                self.cores[i] += (self.core_raw[i] - self.cores[i]) * k_core

        # ---- memory / load / uptime (0.2 s throttle) ----
        if now - self._last_misc_t >= 0.2:
            self._last_misc_t = now
            mi = {}
            for line in read_file("/proc/meminfo").splitlines():
                k, _, v = line.partition(":")
                mi[k] = v.strip()
            try:
                total = int(mi.get("MemTotal", "0").split()[0])
                avail = int(mi.get("MemAvailable", mi.get("MemFree", "0")).split()[0])
                self.mem_total_kb = max(1, total)
                self.mem_used_kb = max(0, total - avail)
                self.mem_pct = 100.0 * self.mem_used_kb / self.mem_total_kb
            except Exception:
                pass
            try:
                la = read_file("/proc/loadavg").split()
                self.load = (float(la[0]), float(la[1]), float(la[2]))
            except Exception:
                pass
            try:
                self.uptime_s = float(read_file("/proc/uptime").split()[0])
            except Exception:
                pass
        self.tm = time.localtime()

        # ---- network & disk io (sampled every 0.5 s) ----
        if now - self._last_net_t >= 0.5:
            dt = now - self._last_net_t if self._last_net_t else 0.5
            rb, tb = self._read_net()
            if self._prev_net is not None and dt > 0:
                self.rx_bps = max(0.0, (rb - self._prev_net[0]) / dt)
                self.tx_bps = max(0.0, (tb - self._prev_net[1]) / dt)
                self.rx_hist.append(self.rx_bps / 1024.0)
                self.tx_hist.append(self.tx_bps / 1024.0)
            self._prev_net = (rb, tb)
            dcur = self._read_disk()
            if self._prev_disk is not None and dt > 0:
                self.disk_r_bps = max(0.0, (dcur[0] - self._prev_disk[0]) * 512.0 / dt)
                self.disk_w_bps = max(0.0, (dcur[1] - self._prev_disk[1]) * 512.0 / dt)
            self._prev_disk = dcur
            self._read_power()
            self._read_gpu_busy()
            self.cpu_hist.append(self.cpu_pct)
            self._last_net_t = now

        # ---- temps & pools every 2 s ----
        if now - self._last_slow_t >= 2.0:
            self._read_temps()
            self._read_pools()
            self._read_freq()
            self._last_slow_t = now

    def seed_demo(self):
        """Demo history used only by --preview so the charts are populated."""
        rx, tx, cpu, pwr = [], [], [], []
        for i in range(HIST):
            x = i / 10.0
            rx.append(max(0.0, 36 + 22 * math.sin(x * 0.9) + 10 * math.sin(x * 2.7 + 1) + (20 if 11 < x < 15 else 0)))
            tx.append(max(0.0, 8 + 5 * math.sin(x * 1.3 + 2) + 3 * math.sin(x * 3.1 + 0.5)))
            cpu.append(max(0.0, 24 + 15 * math.sin(x * 0.8 + 0.4) + 7 * math.sin(x * 2.3) + (14 if 6 < x % 12 < 8 else 0)))
            pwr.append(max(0.0, 8.6 + 2.4 * math.sin(x * 0.7 + 1.1) + 1.1 * math.sin(x * 2.1)))
        self.rx_hist = deque(rx, maxlen=HIST)
        self.tx_hist = deque(tx, maxlen=HIST)
        self.rx_bps = rx[-1] * 1024.0
        self.tx_bps = tx[-1] * 1024.0
        self.cpu_hist = deque(cpu, maxlen=HIST)
        self.power_hist = deque(pwr, maxlen=HIST)
        self.power_w["pkg"] = 9.0  # RAPL package, used by the NAS total estimate in preview


# ----------------------------------------------------------------------------
# background (band renderer)
# ----------------------------------------------------------------------------
class Backdrop:
    def __init__(self):
        strip = Image.new("RGBA", (1, H))
        strip.putdata([bgr(mix(BG_TOP, BG_BOT, y / (H - 1.0))) + (255,) for y in range(H)])
        full = strip.resize((W, H))
        fd = FastDraw(full)
        for gy in range(40, H, 96):
            for gx in range(40, W, 96):
                fd.rectangle((gx, gy, gx + 1, gy + 1), fill=mix(BG_BOT, (90, 160, 235), 0.12))
        self.bands = [full.crop((0, y, W, y + BAND_H)).copy() for y in range(0, H, BAND_H)]
        self.blobs = [
            dict(color=(34, 211, 238), r=450, pk=0.30, x=0.16, y=0.22, ax=0.09, ay=0.08, sx=0.11, sy=0.09, ph=0.0),
            dict(color=(124, 92, 246), r=490, pk=0.28, x=0.84, y=0.18, ax=0.08, ay=0.08, sx=0.08, sy=0.12, ph=1.7),
            dict(color=(219, 70, 160), r=400, pk=0.18, x=0.60, y=0.96, ax=0.16, ay=0.06, sx=0.07, sy=0.05, ph=3.1),
            dict(color=(16, 185, 129), r=380, pk=0.18, x=0.05, y=0.94, ax=0.10, ay=0.06, sx=0.09, sy=0.08, ph=4.4),
        ]
        for b in self.blobs:
            b["mask"] = radial_mask(b["r"], b["pk"])
            b["solid"] = Image.new("RGBA", b["mask"].size, bgr(b["color"]) + (255,))
        rnd = random.Random(7)
        self.stars = []
        for spd_mul, br_mul, count in ((0.55, 0.62, 56), (1.4, 0.9, 40), (2.9, 1.25, 20)):
            for _ in range(count):
                self.stars.append((
                    rnd.random() * W, rnd.random() * H,
                    rnd.uniform(2, 7) * spd_mul,
                    min(1.45, rnd.uniform(0.35, 1.0) * br_mul),
                    rnd.uniform(0, 6.28),
                    rnd.uniform(1.4, 3.2),
                ))

    def band(self, t, bi):
        """Render one horizontal background band (RGBA, opaque)."""
        band = self.bands[bi].copy()
        y0 = bi * BAND_H
        bh = band.height
        for b in self.blobs:
            cx = (b["x"] + b["ax"] * math.sin(t * b["sx"] + b["ph"])) * W
            cy = (b["y"] + b["ay"] * math.cos(t * b["sy"] + b["ph"] * 1.3)) * H
            r = b["r"]
            dx = int(cx - r)
            dy = int(cy - r) - y0
            if dx >= W or dx + 2 * r <= 0 or dy >= bh or dy + 2 * r <= 0:
                continue
            band.paste(b["solid"], (dx, dy), b["mask"])
        return band


# ----------------------------------------------------------------------------
# layout & primitives
# ----------------------------------------------------------------------------
# left Feather column + reflowed cards on the right
FE = (40, 112, 470, 932)
C1 = (530, 112, 440, 300)
C2 = (990, 112, 470, 300)
C3 = (1480, 112, 400, 300)
C4 = (530, 436, 800, 330)
C5 = (1350, 436, 530, 330)
C6 = (530, 790, 1350, 254)
CHAMFER = 22

# Feather column sub-cards (local PC panel)
F_CPU = (62, 196, 426, 192)
F_PWR = (62, 394, 426, 146)
F_GPU = (62, 546, 426, 106)
F_MEM = (62, 658, 206, 104)
F_TMP = (282, 658, 206, 104)
F_NET = (62, 768, 426, 118)
F_STO = (62, 892, 426, 132)

# NAS estimated non-CPU platform draw (motherboard / RAM / drives / fans / PSU)
NAS_BASE_POWER_W = float(os.environ.get("NAS_BASE_POWER_W", "30.0"))


def card_poly(box, off_y=0):
    x, y, w, h = box
    c = CHAMFER
    y += off_y
    return [(x + c, y), (x + w, y), (x + w, y + h - c), (x + w - c, y + h), (x, y + h), (x, y + c)]


def card(d, box):
    d.polygon(card_poly(box, 8), fill=(3, 6, 16))
    pts = card_poly(box)
    d.polygon(pts, fill=CARD)
    d.line(pts + [pts[0]], fill=BORDER, width=2, joint="curve")


def card_accents(d, box, accent):
    x, y, w, h = box
    acc = mix(CARD, accent, 0.68)
    d.line((x + CHAMFER - 2, y + 4, x + 4, y + CHAMFER - 2), fill=acc, width=2)
    d.line((x + w - 4, y + h - CHAMFER + 2, x + w - CHAMFER + 2, y + h - 4), fill=acc, width=2)


def card_pulse(img, d, t, box, accent, idx):
    """Data pulse travelling along the top border of a card."""
    x, y, w, h = box
    period = 8.5 + (idx % 3) * 1.4
    u = ((t + idx * 1.37) % period) / period
    hx = x + 58 + u * (w - 120)
    for k in range(6):
        a0 = hx - 10 * (k + 1)
        a1 = hx - 10 * k
        if a0 < x + CHAMFER + 4:
            continue
        col = mix(CARD, accent, 0.85 * (1.0 - k / 6.0) ** 1.6)
        d.line((a0, y + 1, a1, y + 1), fill=col, width=2)
    paste_glow(img, hx, y + 1, 10, accent, 0.55)
    d.ellipse((hx - 2.5, y - 1.5, hx + 2.5, y + 3.5), fill=mix(accent, (255, 255, 255), 0.55))


def card_title(d, box, accent, title):
    x, y, _, _ = box
    d.rounded_rectangle((x + 26, y + 24, x + 30, y + 50), radius=2, fill=accent)
    zh(d, (x + 42, y + 22), title, 24, TITLE_FG, bold=True)


def subcard(d, box):
    x, y, w, h = box
    d.rounded_rectangle((x, y, x + w, y + h), radius=14, fill=CARD2, outline=(33, 50, 94), width=1)


def sub_title(d, x, y, accent, title, en):
    d.rounded_rectangle((x, y - 9, x + 4, y + 9), radius=2, fill=accent)
    zh(d, (x + 12, y), title, 17, TITLE_FG, anchor="lm", bold=True)
    tw = d.textlength(title, font=F("zhb", 17))
    d.text((x + 12 + tw + 8, y + 1), en, font=F("mono", 11), fill=FAINT, anchor="lm")


def draw_pill(d, x, y, h, text, fnt, fg, bg=(16, 27, 58), outline=(40, 60, 106), padx=16):
    w = int(d.textlength(text, font=fnt)) + padx * 2
    d.rounded_rectangle((x, y, x + w, y + h), radius=h // 2, fill=bg, outline=outline, width=1)
    d.text((x + w / 2.0, y + h / 2.0), text, font=fnt, fill=fg, anchor="mm")
    return w


def bar_fill(img, d, x, y, w, h, pct, color):
    """Dynamic part of a storage bar (the track is part of the static chrome)."""
    if pct <= 0.02:
        return
    fw = int(w * min(pct, 100.0) / 100.0)
    fw = max(fw, h + 4)
    d.rounded_rectangle((x, y, x + fw, y + h), radius=h // 2, fill=color)
    if fw > h + 8:
        d.line((x + h // 2, y + 2, x + fw - h // 2, y + 2), fill=mix(color, (255, 255, 255), 0.5), width=1)
    paste_glow(img, x + fw, y + h / 2.0, h * 2, color, 0.6)


def seg_bar_fill(d, x, y, w, h, pct, color, segs=12):
    """Lit cells of a segmented HUD energy bar (dim cells are in static chrome)."""
    gap = 2
    sw = (w - gap * (segs - 1)) / float(segs)
    lit = max(0.0, min(100.0, pct)) / 100.0 * segs
    if lit <= 0.04:
        return
    hot = mix(color, (240, 252, 255), 0.5)
    lead = min(segs - 1, max(0, int(math.ceil(lit)) - 1))
    n = min(segs, int(math.ceil(lit - 0.04)))
    for i in range(n):
        sx = x + i * (sw + gap)
        fr = lit - i
        if fr >= 1.0:
            c = hot if i == lead else color
        else:
            c = mix((21, 32, 64), hot, fr)
        d.rectangle((sx, y, sx + sw, y + h), fill=c)


def hud_ticks(d, cx, cy, r, color, t, n=48, spin=12.0, phase=0.0, inner=5, outer=10):
    """Rotating tick ring with a brightness wave orbiting the gauge."""
    step = 360.0 / n
    base_rot = t * spin + phase
    scan = t * 2.3 + phase
    c = math.radians(step)
    for k in range(n):
        a = k * step + base_rot
        ar = math.radians(a)
        long = (k % 4 == 0)
        r1 = r + inner
        r2 = r + (outer + 3 if long else outer - 1)
        wave = 0.5 + 0.5 * math.cos(k * c - scan)
        br = (0.38 if long else 0.18) + 0.52 * (wave ** 2.4)
        col = mix(CARD, color, min(0.95, br))
        ca, sa = math.cos(ar), math.sin(ar)
        d.line((cx + r1 * ca, cy + r1 * sa, cx + r2 * ca, cy + r2 * sa), fill=col, width=2 if long else 1)


def ring_value(img, d, cx, cy, r, pct, color, thickness=14):
    """Animated arc + glow + end knob of a ring gauge."""
    box = (cx - r, cy - r, cx + r, cy + r)
    p = max(0.0, min(100.0, pct))
    if p <= 0.2:
        return
    end = 135.0 + 270.0 * p / 100.0
    d.arc(box, 135, end, fill=mix(CARD, color, 0.20), width=thickness + 16)
    d.arc(box, 135, end, fill=mix(CARD, color, 0.42), width=thickness + 8)
    d.arc(box, 135, end, fill=color, width=thickness)
    for ang in (135.0, end):
        a = math.radians(ang)
        ex, ey = cx + r * math.cos(a), cy + r * math.sin(a)
        d.ellipse((ex - thickness / 2.0, ey - thickness / 2.0, ex + thickness / 2.0, ey + thickness / 2.0), fill=color)
    a = math.radians(end)
    ex, ey = cx + r * math.cos(a), cy + r * math.sin(a)
    paste_glow(img, ex, ey, int(thickness * 1.7), color, 0.55)
    d.ellipse((ex - 4, ey - 4, ex + 4, ey + 4), fill=(240, 250, 255))


# ---- scrollable charts -----------------------------------------------------
_alpha_strip_cache = {}
_solid_area_cache = {}


def _area_points(box, vals, vmax, shift=0.0):
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    n = len(vals)
    inv_span = 1.0 / (n - 1.0)
    inv_vmax = 1.0 / max(vmax, 1e-6)
    base = (n - 1) + shift
    pts = []
    append = pts.append
    for i in range(n):
        px = w - (base - i) * w * inv_span
        vv = vals[i] * inv_vmax
        if vv < 0.0:
            vv = 0.0
        elif vv > 1.0:
            vv = 1.0
        append((px, h - vv * h))
    return pts


def area_fill(img, box, vals, vmax, color, a_top=0.36, a_bot=0.03, shift=0.0):
    """Translucent gradient fill below the curve (real alpha blend onto img).

    The mask/paste is cropped to the rows actually covered by the curve.
    """
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    if len(vals) < 2 or w <= 2 or h <= 2:
        return
    pts = _area_points(box, vals, vmax, shift)
    top = int(min(py for _, py in pts)) - 1
    if top < 0:
        top = 0
    rows = h - top
    if rows <= 1:
        return
    mask = Image.new("L", (w, rows), 0)
    poly = [(0, rows)] + [(max(-w, px), py - top) for px, py in pts] + [(w, pts[-1][1] - top), (w, rows)]
    ImageDraw.Draw(mask).polygon(poly, fill=255)
    key = (w, h, a_top, a_bot)
    strip = _alpha_strip_cache.get(key)
    if strip is None:
        st = Image.new("L", (1, h))
        st.putdata([int(255 * (a_top + (a_bot - a_top) * i / (h - 1.0))) for i in range(h)])
        strip = st.resize((w, h))
        _alpha_strip_cache[key] = strip
    if top:
        strip = strip.crop((0, top, w, h))
    combined = ImageChops.multiply(mask, strip)
    solid = Image.new("RGBA", (w, rows), bgr(color) + (255,))
    img.paste(solid, (x0, y0 + top), combined)


def _line_pts(box, vals, vmax, shift=0.0):
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    out = []
    for px, py in _area_points(box, vals, vmax, shift):
        if px < -14 or px > w + 14:
            continue
        if px < 0.0:
            px = 0.0
        elif px > w:
            px = w
        if py < 0.0:
            py = 0.0
        elif py > h:
            py = h
        out.append((x0 + px, y0 + py))
    return out


def area_glow_line(d, box, vals, vmax, color, width=2, shift=0.0):
    """Neon polyline: wide halo + bright core, using every sample."""
    pts = _line_pts(box, vals, vmax, shift)
    if len(pts) < 2:
        return
    # wide halo without round joints (round joints on wide lines are very slow)
    d.line(pts, fill=mix(CARD, color, 0.34), width=width + 4)
    d.line(pts, fill=mix(color, (255, 255, 255), 0.16), width=width, joint="curve")


def _curve_point(box, vals, vmax, u, shift=0.0):
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    n = len(vals)
    dx = w / (n - 1.0)
    px = x0 + u * w
    fi = (n - 1) + shift - (x1 - px) / dx
    if fi < 0 or fi > n - 1:
        return None
    i0 = int(fi)
    i1 = min(n - 1, i0 + 1)
    fr = fi - i0
    v = vals[i0] * (1.0 - fr) + vals[i1] * fr
    py = y1 - max(0.0, min(1.0, v / max(vmax, 1e-6))) * h
    return px, py


# ----------------------------------------------------------------------------
# display
# ----------------------------------------------------------------------------
class Display:
    def __init__(self, stats, slow, feed=None):
        self.st = stats
        self.slow = slow
        self.feed = feed
        self.bg = Backdrop()
        self.anim = {"cpu": 0.0, "mem": 0.0, "cores": [0.0] * 8, "pools": [], "vmax": 0.0,
                     "cpu_vmax": 0.0, "pwr_vmax": 0.0, "pwr": None,
                     "pc_cpu": 0.0, "pc_mem": 0.0, "pc_gpu": 0.0,
                     "pc_cores": [0.0] * 64, "pc_cpu_vmax": 0.0, "pc_vmax": 0.0}
        self._pc_data = None
        self._pc_age = 999.0
        self._band_i = 0
        self._frame_no = 0
        self._chart_shift = 0.0
        self._feed_shift = 0.42
        self._build_scene()

    # -- static chrome -> tiles -> initial scene -----------------------------
    def _build_scene(self):
        chrome = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        cd = FastDraw(chrome)
        self._build_static(cd)
        # un-premultiply antialiased edges (text masks were alpha-blended onto transparency)
        arr = np.array(chrome)
        a = arr[..., 3].astype(np.uint16)
        m = (a > 0) & (a < 255)
        if m.any():
            for c in range(3):
                ch = arr[..., c]
                ch[m] = np.clip((ch[m].astype(np.uint16) * 255) // a[m], 0, 255).astype(np.uint8)
        chrome = Image.fromarray(arr, "RGBA")
        self._vis = (arr[..., 3] == 0)  # background-visible mask (for stars / meteor)
        self._tiles = []
        for bi in range(NB):
            y0 = bi * BAND_H
            lst = []
            for ty in range(0, BAND_H, TILE_H):
                for tx in range(0, W, TILE_W):
                    tile = chrome.crop((tx, y0 + ty, tx + TILE_W, y0 + ty + TILE_H))
                    ta = np.asarray(tile.getchannel("A"))
                    if ta.any():
                        lst.append((tile, tx, ty, bool((ta == 255).all())))
            self._tiles.append(lst)
        del chrome
        self.scene = Image.new("RGBA", (W, H), (0, 0, 0, 255))
        t0 = time.time()
        for bi in range(NB):
            self._refresh_band(t0, bi)

    @staticmethod
    def _mini_geo():
        x, y, w, h = C3
        return x + 30, y + 160, x + w - 30, y + 276

    @staticmethod
    def _big_geo():
        x, y, w, h = C6
        return x + 32, y + 82, x + w - 32, y + 210

    def _refresh_band(self, t, bi):
        band = self.bg.band(t, bi)
        for tile, tx, ty, opaque in self._tiles[bi]:
            if opaque:
                band.paste(tile, (tx, ty))
            else:
                band.paste(tile, (tx, ty), tile)
        self.scene.paste(band, (0, bi * BAND_H))

    def _chart_animate(self, dt, snap):
        """Smooth auto-scale: fast (but continuous) rise on spikes, slow decay afterwards."""
        st = self.st
        a = self.anim

        def step(key, target, floor):
            cur = a[key]
            if snap or cur <= 0.0:
                cur = target
            else:
                rate = 4.0 if target > cur else 0.45
                cur += (target - cur) * (1.0 - math.exp(-dt * rate))
            if cur < floor:
                cur = floor
            a[key] = cur

        step("vmax", max(max(st.rx_hist), max(st.tx_hist), 4.0) * 1.15, 4.4)
        step("cpu_vmax", max(max(st.cpu_hist), 8.0) * 1.16, 9.0)
        step("pwr_vmax", max(max(st.power_hist), 2.0) * 1.25, 2.4)
        if self.feed is not None:
            step("pc_cpu_vmax", max(max(self.feed.cpu_hist), 8.0) * 1.16, 9.0)
            step("pc_vmax", max(max(self.feed.rx_hist), max(self.feed.tx_hist), 4.0) * 1.15, 4.4)

    def _chart_draw(self, img, d, box, rx, tx, vmax, shift):
        """Draw both filled series + neon lines for one chart (smooth scrolling)."""
        area_fill(img, box, rx, vmax, CYAN, 0.34, 0.02, shift=shift)
        area_fill(img, box, tx, vmax, PINK, 0.36, 0.04, shift=shift)
        area_glow_line(d, box, rx, vmax, CYAN, 2, shift=shift)
        area_glow_line(d, box, tx, vmax, PINK, 2, shift=shift)

    # -- static layer ---------------------------------------------------------
    def _build_static(self, cd):
        st = self.st
        # ---- HUD frame ----
        dim = (52, 112, 148)
        L = 30
        for cx, cy, sx, sy in ((16, 14, 1, 1), (W - 16, 14, -1, 1), (16, H - 14, 1, -1), (W - 16, H - 14, -1, -1)):
            cd.line((cx + sx * L, cy, cx, cy, cx, cy + sy * L), fill=dim, width=2)
        for i, x in enumerate(range(120, W - 119, 60)):
            ln = 6 if i % 5 == 0 else 3
            cd.line((x, 12, x, 12 + ln), fill=(38, 70, 110), width=1)
            cd.line((x, H - 12, x, H - 12 - ln), fill=(38, 70, 110), width=1)

        # ---- header ----
        lx, ly, lr = 78, 62, 31
        self._logo = (lx, ly, lr)
        cd.ellipse((lx - lr, ly - lr, lx + lr, ly + lr), outline=(30, 48, 94), width=4)
        cd.ellipse((lx - lr + 8, ly - lr + 8, lx + lr - 8, ly + lr - 8), fill=(11, 19, 46), outline=(44, 64, 112), width=1)
        cd.text((lx, ly + 1), "fn", font=F("num", 25), fill=(214, 242, 255), anchor="mm")
        zh(cd, (132, 24), "飞牛私有云 NAS", 34, (240, 247, 255), bold=True)
        sub = f"{st.hostname.upper()}   /   {st.osver}   /   {st.cpumodel}"
        cd.text((134, 82), sub, font=F("mono", 15), fill=MUTED, anchor="lm")
        cd.line((132, 99, 1880, 99), fill=(24, 42, 82), width=1)
        py, ph = 43, 38
        uf = F("mono", 17)
        url = f"http://{st.ip}:5666"
        w1 = int(cd.textlength(url, font=uf)) + 34
        xr = 1880
        cd.rounded_rectangle((xr - w1, py, xr, py + ph), radius=ph // 2, fill=(14, 24, 54), outline=(40, 60, 108), width=1)
        cd.text(((xr - w1 + xr) / 2.0, py + ph / 2.0), url, font=uf, fill=(125, 211, 252), anchor="mm")
        label = "系统在线"
        zf = F("zh", 19)
        tw = cd.textlength(label, font=zf)
        w2 = int(tw) + 34 + 24
        x2 = xr - w1 - 12 - w2
        cd.rounded_rectangle((x2, py, x2 + w2, py + ph), radius=ph // 2, fill=(13, 32, 44), outline=(30, 90, 74), width=1)
        zh(cd, (x2 + 24 + 13, py + ph / 2.0), label, 19, (134, 239, 172), anchor="lm")
        self._hdr_dot = (x2 + 24, py + ph / 2.0)

        # ---- clock card ----
        x, y, w, h = C1
        card(cd, C1)
        card_accents(cd, C1, CYAN)
        card_title(cd, C1, CYAN, "当前时间")
        cd.text((x + w - 28, y + 37), "LOCAL TIME", font=F("mono", 15), fill=FAINT, anchor="rm")
        tm = st.tm
        wd = ("星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日")[tm.tm_wday]
        zh(cd, (x + 30, y + 180), f"{tm.tm_year}年{tm.tm_mon}月{tm.tm_mday}日   {wd}", 27, (206, 218, 236))
        bx0, by0, bw = x + 30, y + h - 22, w - 60
        cd.rounded_rectangle((bx0, by0, bx0 + bw, by0 + 4), radius=2, fill=(22, 34, 68))

        # ---- resources card ----
        x, y, w, h = C2
        card(cd, C2)
        card_accents(cd, C2, VIOLET)
        card_title(cd, C2, VIOLET, "资源占用")
        cd.text((x + w - 28, y + 37), "CPU / MEMORY", font=F("mono", 15), fill=FAINT, anchor="rm")
        cy, r, cx1, cx2 = y + 176, 52, x + 84, x + 200
        for cx in (cx1, cx2):
            cd.arc((cx - r, cy - r, cx + r, cy + r), 135, 405, fill=(24, 36, 72), width=12)
        cd.text((cx1, cy + 21), "CPU", font=F("mono", 18), fill=(158, 176, 208), anchor="mm")
        zh(cd, (cx2, cy + 21), "内存", 18, (158, 176, 208), anchor="mm")
        zh(cd, (cx1, cy + r + 25), f"{st.ncores} 线程", 17, MUTED, anchor="mm")
        xr = x + 276
        zh(cd, (xr, y + 70), "核心负载", 18, (176, 194, 224), anchor="lm")
        core_w = 92
        sw = (core_w - 2 * 11) / 12.0
        for i in range(min(4, st.ncores)):
            cyi = y + 104 + i * 30
            cd.text((xr, cyi), f"C{i}", font=F("mono", 15), fill=FAINT, anchor="lm")
            for k in range(12):
                sxx = xr + 30 + k * (sw + 2)
                cd.rectangle((sxx, cyi - 5, sxx + sw, cyi + 5), fill=(21, 32, 64))
        zh(cd, (xr, y + 234), "负载", 16, MUTED, anchor="lm")

        # ---- network card ----
        x, y, w, h = C3
        card(cd, C3)
        card_accents(cd, C3, CYAN)
        card_title(cd, C3, CYAN, "实时网络")
        cd.text((x + w - 28, y + 37), f"{st.iface}  /  {st.ip}", font=F("mono", 15), fill=FAINT, anchor="rm")
        for bx, zlabel, en in ((x + 24, "下行", "RECEIVE"), (x + 196, "上行", "TRANSMIT")):
            zh(cd, (bx + 24, y + 88), zlabel, 19, (188, 204, 232), anchor="lm")
            cd.text((bx + 70, y + 88), en, font=F("mono", 14), fill=FAINT, anchor="lm")
        mx0, my0, mx1, my1 = x + 24, y + 160, x + w - 24, y + 276
        cd.line((mx0, my1, mx1, my1), fill=(30, 46, 86), width=1)
        yy = my0 + (my1 - my0) * 0.5
        cd.line((mx0, yy, mx1, yy), fill=(20, 31, 62), width=1)
        for k in range(19):
            txp = mx0 + (mx1 - mx0) * k / 18.0
            cd.line((txp, my1 + 1, txp, my1 + (5 if k % 3 == 0 else 3)), fill=(30, 48, 88), width=1)

        # ---- storage card ----
        x, y, w, h = C4
        card(cd, C4)
        card_accents(cd, C4, GREEN)
        card_title(cd, C4, GREEN, "存储池")
        rcx, rcy, rr = x + 130, y + 178, 76
        cd.arc((rcx - rr, rcy - rr, rcx + rr, rcy + rr), 135, 405, fill=(24, 36, 72), width=16)
        zh(cd, (rcx, rcy + 21), "已用", 18, (158, 176, 208), anchor="mm")
        zh(cd, (rcx, rcy + rr + 30), "总使用率", 18, MUTED, anchor="mm")
        x0, bar_w = x + 240, w - 240 - 30
        for i, p in enumerate(st.pools[:3]):
            ty = y + 72 + i * 80
            zh(cd, (x0, ty), p["label"], 21, (236, 244, 255), bold=True)
            lw = cd.textlength(p["label"], font=F("zh", 21))
            cd.text((x0 + lw + 14, ty + 12), f"{p['mount']}  /  {p['fs']}", font=F("zh", 17), fill=FAINT, anchor="lm")
            by = ty + 36
            cd.rounded_rectangle((x0, by, x0 + bar_w, by + 12), radius=6, fill=(22, 33, 66))
            for k in range(21):
                txp = x0 + bar_w * k / 20.0
                if k % 5 == 0:
                    cd.line((txp, by + 16, txp, by + 21), fill=(54, 78, 128), width=1)
                else:
                    cd.line((txp, by + 17, txp, by + 20), fill=(30, 46, 86), width=1)

        # ---- system card ----
        x, y, w, h = C5
        card(cd, C5)
        card_accents(cd, C5, AMBER)
        card_title(cd, C5, AMBER, "温度与系统")
        zh(cd, (x + w - 150, y + 37), "NAS 整机功耗（估算）", 14, (150, 168, 200), anchor="rm")
        tw, th = (w - 56 - 16) // 2, 62
        tx0, ty0 = x + 28, y + 72
        for i, lab in enumerate(("处理器", "主板", "显卡", "硬盘")):
            rr_, cc = divmod(i, 2)
            tx, ty = tx0 + cc * (tw + 16), ty0 + rr_ * (th + 12)
            cd.rounded_rectangle((tx, ty, tx + tw, ty + th), radius=16, fill=CARD2, outline=(34, 50, 94), width=1)
            zh(cd, (tx + 18, ty + th / 2.0), lab, 19, (182, 197, 224), anchor="lm")
        cd.line((x + 28, y + 224, x + w - 28, y + 224), fill=(30, 45, 84), width=1)
        for cx, lab in ((x + 26, "运行时间"), (x + 196, "内核版本"), (x + 376, "系统负载")):
            zh(cd, (cx, y + 244), lab, 16, (140, 158, 192), anchor="lm")

        # ---- traffic card ----
        x, y, w, h = C6
        card(cd, C6)
        card_accents(cd, C6, CYAN)
        card_title(cd, C6, CYAN, "网络流量 / 近 90 秒")
        x0, x1 = x + 32, x + w - 32
        y0, y1 = y + 82, y + 210
        for frac in (0.25, 0.5, 0.75):
            yy = y1 - frac * (y1 - y0)
            cd.line((x0, yy, x1, yy), fill=(21, 33, 66), width=1)
        for frac in (0.25, 0.5, 0.75):
            xx = x0 + frac * (x1 - x0)
            cd.line((xx, y0, xx, y1), fill=(18, 28, 58), width=1)
        cd.line((x0, y1, x1, y1), fill=(34, 52, 96), width=1)
        for k in range(37):
            txp = x0 + (x1 - x0) * k / 36.0
            cd.line((txp, y1 + 1, txp, y1 + (6 if k % 6 == 0 else 3)), fill=(30, 48, 88), width=1)
        ly = y1 + 22
        for frac, txt, anchor in ((0.0, "-90 秒", "la"), (1.0 / 3.0, "-60 秒", "ma"), (2.0 / 3.0, "-30 秒", "ma"), (1.0, "现在", "ra")):
            zh(cd, (x0 + frac * (x1 - x0), ly), txt, 15, (122, 140, 176), anchor=anchor)

        self._feather_static(cd)

    # -- Feather panel static chrome (local PC telemetry) ---------------------
    def _feather_static(self, cd):
        x, y, w, h = FE
        card(cd, FE)
        card_accents(cd, FE, CYAN)
        # header
        ix, iy, isz = x + 22, y + 20, 44
        cd.rounded_rectangle((ix, iy, ix + isz, iy + isz), radius=12, fill=(14, 29, 64), outline=(46, 96, 150), width=2)
        pts = [(ix + 4 + px, iy + 2 + py) for px, py in ((0, 20), (9, 20), (13, 11), (19, 30), (24, 15), (29, 23), (36, 23))]
        cd.line(pts, fill=CYAN, width=2, joint="curve")
        paste_glow(cd._img, ix + 23, iy + 21, 26, CYAN, 0.30)
        cd.text((ix + isz + 12, iy - 3), "Feather", font=F("num", 25), fill=(240, 248, 255), anchor="la")
        zh(cd, (ix + isz + 14, iy + 29), "本机实时监控", 13, MUTED, anchor="la")
        cd.text((x + w - 22, y + 32), "LOCAL PC", font=F("mono", 11), fill=FAINT, anchor="rm")
        cd.line((x + 22, y + 74, x + w - 22, y + 74), fill=(26, 42, 82), width=1)

        # CPU card
        sx, sy, sw, sh = F_CPU
        subcard(cd, F_CPU)
        sub_title(cd, sx + 18, sy + 22, CYAN, "处理器", "CPU")
        cx, cy, r = sx + 88, sy + 112, 50
        cd.arc((cx - r, cy - r, cx + r, cy + r), 135, 405, fill=(24, 36, 72), width=12)
        zh(cd, (cx, cy + 20), "CPU 负载", 12, (150, 168, 200), anchor="mm")
        x0, x1 = sx + 182, sx + sw - 18
        for yy in (sy + 50, sy + 80, sy + 110):
            cd.line((x0, yy, x1, yy), fill=(28, 44, 82) if yy == sy + 110 else (19, 30, 60), width=1)
        zh(cd, (x0, sy + 145), "线程", 13, (150, 168, 200), anchor="lm")
        slot = (x1 - (x0 + 36)) / 20.0
        for i in range(20):
            bxc = x0 + 36 + (i + 0.5) * slot
            cd.rounded_rectangle((bxc - 2.5, sy + 130, bxc + 2.5, sy + 160), radius=2, fill=(21, 32, 64))

        # CPU realtime metrics card: clock / temperature / package power
        sx, sy, sw, sh = F_PWR
        subcard(cd, F_PWR)
        sub_title(cd, sx + 18, sy + 22, AMBER, "CPU 实时", "CLOCK / TEMP / POWER")
        for dx in (sx + 148, sx + 278):
            cd.line((dx, sy + 44, dx, sy + 108), fill=(28, 44, 82), width=1)
        for cxi, lab in ((sx + 83, "CPU 频率"), (sx + 213, "CPU 温度"), (sx + 343, "CPU 封装功耗")):
            zh(cd, (cxi, sy + 56), lab, 13, (150, 168, 200), anchor="mm")
        cd.line((sx + 18, sy + 112, sx + sw - 18, sy + 112), fill=(28, 44, 82), width=1)
        zh(cd, (sx + 18, sy + 126), "CPU 风扇", 14, (166, 184, 214), anchor="lm")

        # GPU card
        sx, sy, sw, sh = F_GPU
        subcard(cd, F_GPU)
        sub_title(cd, sx + 18, sy + 22, GREEN, "显卡", "GPU")
        zh(cd, (sx + 18, sy + 40), "利用率", 12, (150, 168, 200), anchor="lm")
        zh(cd, (sx + 134, sy + 40), "显存", 12, (150, 168, 200), anchor="lm")
        cd.rounded_rectangle((sx + 134, sy + 54, sx + sw - 18, sy + 64), radius=5, fill=(22, 33, 66))

        # memory card
        sx, sy, sw, sh = F_MEM
        subcard(cd, F_MEM)
        sub_title(cd, sx + 18, sy + 22, VIOLET, "内存", "RAM")
        cd.rounded_rectangle((sx + 18, sy + 60, sx + sw - 18, sy + 70), radius=5, fill=(22, 33, 66))

        # temperature card
        sx, sy, sw, sh = F_TMP
        subcard(cd, F_TMP)
        sub_title(cd, sx + 18, sy + 22, PINK, "温度", "TEMP")
        for i, lab in enumerate(("显卡", "主板")):
            zh(cd, (sx + 18, sy + 52 + i * 29), lab, 14, (176, 193, 222), anchor="lm")

        # network card
        sx, sy, sw, sh = F_NET
        subcard(cd, F_NET)
        sub_title(cd, sx + 18, sy + 22, CYAN, "网络", "NETWORK")
        zh(cd, (sx + 18, sy + 42), "↓ 下载", 13, CYAN, anchor="lm")
        zh(cd, (sx + 202, sy + 42), "↑ 上传", 13, PINK, anchor="lm")
        nx0, ny0, nx1, ny1 = sx + 18, sy + 80, sx + sw - 18, sy + 110
        cd.line((nx0, ny0, nx1, ny0), fill=(19, 30, 60), width=1)
        cd.line((nx0, ny1, nx1, ny1), fill=(28, 44, 82), width=1)

        # storage card
        sx, sy, sw, sh = F_STO
        subcard(cd, F_STO)
        sub_title(cd, sx + 18, sy + 22, GREEN, "存储", "STORAGE")

    # -- per-frame ------------------------------------------------------------
    @staticmethod
    def _ease(cur, tgt, dt, rate=5.5):
        return cur + (tgt - cur) * (1.0 - math.exp(-dt * rate))

    def render(self, now, t, dt, preview=False):
        st = self.st
        refresh = (self._frame_no & 1) == 0
        if refresh:
            bi = self._band_i
            self._refresh_band(t, bi)
            self._band_i = (bi + 1) % NB
        self._frame_no += 1
        img = self.scene.copy()
        d = FastDraw(img)
        self._sky(img, d, t)

        a = self.anim
        snap = preview
        a["cpu"] = st.cpu_pct if snap else self._ease(a["cpu"], st.cpu_pct, dt)
        a["mem"] = st.mem_pct if snap else self._ease(a["mem"], st.mem_pct, dt)
        for i in range(min(len(a["cores"]), len(st.cores))):
            a["cores"][i] = st.cores[i] if snap else self._ease(a["cores"][i], st.cores[i], dt, rate=2.0)
        if len(a["pools"]) != len(st.pools):
            a["pools"] = [p["pct"] for p in st.pools]
        for i, p in enumerate(st.pools):
            a["pools"][i] = p["pct"] if snap else self._ease(a["pools"][i], p["pct"], dt)
        if snap:
            self._chart_shift = 0.42
        else:
            self._chart_shift = max(0.0, min(0.999, (now - st._last_net_t) / 0.5))
        target_pwr = st.power_w.get("pkg")
        if target_pwr is None:
            a["pwr"] = None
        elif snap or a["pwr"] is None:
            a["pwr"] = target_pwr
        else:
            a["pwr"] = self._ease(a["pwr"], target_pwr, dt, rate=3.0)

        # ---- local PC telemetry (Feather column) ----
        data, age = (None, 999.0)
        raw = None
        if self.feed is not None:
            if not preview:
                self.feed.sample_hist(now)
                self._feed_shift = max(0.0, min(0.999, (now - self.feed._last_hist_t) / 0.5))
            data, age = self.feed.display_snapshot(now)
            raw, _ = self.feed.snapshot()
        self._pc_data = raw if raw is not None else data
        self._pc_age = age
        dmap = data or {}

        def pnum(key, default=0.0):
            v = dmap.get(key, default)
            try:
                return float(v)
            except Exception:
                return default

        a["pc_cpu"] = pnum("cpu_total") if snap else self._ease(a["pc_cpu"], pnum("cpu_total"), dt)
        a["pc_mem"] = pnum("mem_pct") if snap else self._ease(a["pc_mem"], pnum("mem_pct"), dt)
        gpu_u = max(0.0, min(100.0, pnum("gpu_util")))
        a["pc_gpu"] = gpu_u if snap else self._ease(a["pc_gpu"], gpu_u, dt)
        threads = dmap.get("threads") or []
        for i in range(len(a["pc_cores"])):
            try:
                tv = max(0.0, min(100.0, float(threads[i]))) if i < len(threads) else 0.0
            except Exception:
                tv = 0.0
            a["pc_cores"][i] = tv if snap else self._ease(a["pc_cores"][i], tv, dt, rate=2.0)
        self._chart_animate(dt, snap)

        self._header_dyn(img, d, t)
        self._clock_dyn(img, d, t)
        self._resources_dyn(img, d, t)
        self._network_dyn(img, d, t)
        self._storage_dyn(img, d, t)
        self._system_dyn(img, d, t)
        self._traffic_dyn(img, d, t)
        self._feather_dyn(img, d, t)
        return img

    def _sky(self, img, d, t):
        """Per-frame twinkling stars and occasional meteor, clipped to visible background."""
        vis = self._vis
        for sx, sy, spd, br, ph, tws in self.bg.stars:
            y = (sy - t * spd) % H
            x = sx + 8.0 * math.sin(t * 0.3 + ph)
            ix, iy = int(x), int(y)
            if ix < 0 or ix >= W or iy < 0 or iy >= H or not vis[iy, ix]:
                continue
            tw = 0.5 + 0.5 * math.sin(t * tws + ph)
            col = mix(BG_BOT, (175, 205, 255), min(1.0, 0.15 + 0.58 * br * tw))
            rr = 1.0 if br < 0.7 else (1.7 if br < 1.05 else 2.2)
            d.ellipse((x - rr, y - rr, x + rr, y + rr), fill=col)
        cyc = 7.5
        u = (t % cyc) / cyc
        if u < 0.10:
            k = u / 0.10
            seed = (int(t / cyc) * 37 % 100) / 100.0
            sx0 = W * (0.10 + 0.78 * seed)
            sy0 = H * (0.04 + 0.30 * ((seed * 7.3) % 1.0))
            dxs, dys = 330.0, 110.0
            hx, hy = sx0 + dxs * k, sy0 + dys * k
            fade = math.sin(min(1.0, k * 1.15) * math.pi) ** 0.6
            if fade > 0.02:
                nseg = 14
                for j in range(nseg):
                    f1 = j / float(nseg)
                    f0 = max(0.0, f1 - 1.0 / nseg)
                    px1, py1 = hx - dxs * 0.16 * f1, hy - dys * 0.16 * f1
                    px0, py0 = hx - dxs * 0.16 * f0, hy - dys * 0.16 * f0
                    mxp, myp = int((px0 + px1) * 0.5), int((py0 + py1) * 0.5)
                    if 0 <= mxp < W and 0 <= myp < H and vis[myp, mxp]:
                        al = (0.25 + 0.55 * (1.0 - f1)) * fade
                        d.line((px0, py0, px1, py1), fill=mix(BG_BOT, (190, 235, 255), al), width=2 if f1 < 0.45 else 1)
                ix, iy = int(hx), int(hy)
                if 0 <= ix < W and 0 <= iy < H and vis[iy, ix]:
                    paste_glow(img, hx, hy, 14, (120, 220, 255), 0.55 * fade)
                    d.ellipse((hx - 2, hy - 2, hx + 2, hy + 2), fill=(235, 250, 255))

    def _header_dyn(self, img, d, t):
        lx, ly, lr = self._logo
        box = (lx - lr, ly - lr, lx + lr, ly + lr)
        a1 = (t * 80.0) % 360.0
        d.arc(box, a1, a1 + 130.0, fill=CYAN, width=4)
        a2 = (-t * 55.0) % 360.0
        d.arc(box, a2, a2 + 70.0, fill=VIOLET, width=4)
        ang = t * 2.0
        gx, gy = lx + (lr + 10) * math.cos(ang), ly + (lr + 10) * math.sin(ang)
        paste_glow(img, gx, gy, 10, CYAN, 0.6)
        d.ellipse((gx - 2.5, gy - 2.5, gx + 2.5, gy + 2.5), fill=(235, 250, 255))
        by = 99
        bx = 132 + ((t * 230.0) % 1748.0)
        for k in range(4):
            x1b = max(132.0, bx - 20 * k)
            x0b = max(132.0, bx - 20 * (k + 1))
            if x1b - x0b > 0.5:
                d.line((x0b, by, x1b, by), fill=mix((10, 18, 40), CYAN, 0.9 - k * 0.2), width=2)
        paste_glow(img, bx, by, 9, CYAN, 0.55)
        d.ellipse((bx - 2, by - 2, bx + 2, by + 2), fill=(225, 248, 255))
        dx, dy = self._hdr_dot
        pulse = 0.5 + 0.5 * math.sin(t * 3.2)
        paste_glow(img, dx, dy, int(11 + 4 * pulse), GREEN, 0.25 + 0.35 * pulse)
        d.ellipse((dx - 4.5, dy - 4.5, dx + 4.5, dy + 4.5), fill=GREEN)

    def _clock_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C1
        tm = st.tm
        ty = y + 62
        hcx, hcy = x + w // 2 - 10, y + 180
        for k, (rad, spd, seg, col_k, alpha) in enumerate(
            ((84, 18.0, 120, CYAN, 0.24), (95, -26.0, 70, VIOLET, 0.22), (106, 12.0, 150, CYAN, 0.15))
        ):
            a0 = (t * spd + k * 40.0) % 360.0
            d.arc((hcx - rad, hcy - rad, hcx + rad, hcy + rad), a0, a0 + seg, fill=mix(CARD, col_k, alpha), width=2)
        for k in range(12):
            a = math.radians(k * 30.0 + t * 7.0)
            ca, sa = math.cos(a), math.sin(a)
            d.line((hcx + 108 * ca, hcy + 108 * sa, hcx + 112 * ca, hcy + 112 * sa), fill=mix(CARD, CYAN, 0.22), width=1)
        paste_glow(img, x + w // 2 - 16, ty + 44, 150, (26, 84, 150), 0.36 + 0.05 * math.sin(t * 2.0))
        f = F("num", 74)
        blink = (time.time() % 1.0) < 0.55
        colon_main = (150, 214, 255) if blink else (44, 74, 128)

        def draw_time(ox, main_col, colon_col):
            cx2 = x + 30 + ox
            for part in (f"{tm.tm_hour:02d}", ":", f"{tm.tm_min:02d}", ":", f"{tm.tm_sec:02d}"):
                if part == ":":
                    d.text((cx2 - 3, ty), part, font=f, fill=colon_col, anchor="la")
                    cx2 += d.textlength(part, font=f) - 3
                else:
                    d.text((cx2, ty), part, font=f, fill=main_col, anchor="la")
                    cx2 += d.textlength(part, font=f)

        draw_time(0, (240, 249, 255), colon_main)

        up = st.uptime_s
        days, rem = divmod(int(up), 86400)
        hrs, rem = divmod(rem, 3600)
        mins = rem // 60
        ut = f"已运行 {days} 天 {hrs} 小时 {mins} 分" if days else f"已运行 {hrs} 小时 {mins} 分"
        px, py = x + 30, y + 216
        w1 = draw_pill(d, px, py, 36, ut, F("zh", 15), (208, 222, 244))
        draw_pill(d, px + w1 + 10, py, 36, st.ip, F("mono", 14), (125, 211, 252))

        frac = (time.time() % 60.0) / 60.0
        bx0, by0, bw = x + 30, y + h - 22, w - 60
        fw = int(bw * frac)
        if fw > 4:
            d.rounded_rectangle((bx0, by0, bx0 + fw, by0 + 4), radius=2, fill=CYAN)

    def _resources_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C2
        cy, r, cx1, cx2 = y + 176, 52, x + 84, x + 200
        hud_ticks(d, cx1, cy, r, CYAN, t, spin=14.0, phase=0.0, inner=4, outer=8)
        hud_ticks(d, cx2, cy, r, VIOLET, t, spin=-11.0, phase=40.0, inner=4, outer=8)
        ring_value(img, d, cx1, cy, r, self.anim["cpu"], CYAN, thickness=12)
        ring_value(img, d, cx2, cy, r, self.anim["mem"], VIOLET, thickness=12)
        d.text((cx1, cy - 8), f"{int(round(self.anim['cpu']))}%", font=F("num", 26), fill=TEXT, anchor="mm")
        d.text((cx2, cy - 8), f"{int(round(self.anim['mem']))}%", font=F("num", 26), fill=TEXT, anchor="mm")
        mem_txt = f"{st.mem_used_kb / 1048576.0:.1f} / {st.mem_total_kb / 1048576.0:.1f} GB"
        d.text((cx2, cy + r + 25), mem_txt, font=F("mono", 15), fill=MUTED, anchor="mm")
        xr = x + 276
        for i in range(min(4, st.ncores)):
            cyi = y + 104 + i * 30
            v = self.anim["cores"][i] if i < len(self.anim["cores"]) else st.cores[i]
            seg_bar_fill(d, xr + 30, cyi - 5, 92, 10, v, CYAN, segs=12)
            if v > 0.5:
                paste_glow(img, xr + 30 + 92 * min(100.0, v) / 100.0, cyi, 9, CYAN, 0.40)
            d.text((x + w - 16, cyi), f"{v:.0f}%", font=F("mono", 15), fill=(208, 222, 244), anchor="rm")
        ld = st.load
        d.text((x + w - 16, y + 234), f"{ld[0]:.2f}  {ld[1]:.2f}  {ld[2]:.2f}", font=F("mono", 14), fill=(208, 222, 244), anchor="rm")

    def _network_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C3
        cols = (
            (x + 24, CYAN, st.rx_bps, True),
            (x + 196, PINK, st.tx_bps, False),
        )
        for bx, col, val, is_rx in cols:
            ly = y + 88
            for k in range(3):
                ph = (t * 2.4 + k / 3.0) % 1.0
                cyv = (ly - 7 + ph * 14.0) if is_rx else (ly + 7 - ph * 14.0)
                wv = 0.22 + 0.78 * math.sin(ph * math.pi)
                cc = mix(CARD, col, wv)
                if is_rx:
                    d.line(((bx + 1, cyv - 3), (bx + 8, cyv + 4), (bx + 15, cyv - 3)), fill=cc, width=2, joint="curve")
                else:
                    d.line(((bx + 1, cyv + 3), (bx + 8, cyv - 4), (bx + 15, cyv + 3)), fill=cc, width=2, joint="curve")
            d.text((bx, y + 104), fmt_rate(val), font=F("num", 26), fill=(238, 248, 255), anchor="la")
        mx0, my0, mx1, my1 = x + 24, y + 160, x + w - 24, y + 276
        rx = list(st.rx_hist)
        tx = list(st.tx_hist)
        vmax = self.anim["vmax"]
        shift = self._chart_shift
        self._chart_draw(img, d, (mx0, my0, mx1, my1), rx, tx, vmax, shift)
        dx = (mx1 - mx0) / (len(rx) - 1.0)
        for vals, col in ((tx, PINK), (rx, CYAN)):
            ex = mx1 - shift * dx
            ey = my1 - max(0.0, min(1.0, vals[-1] / vmax)) * (my1 - my0)
            paste_glow(img, ex, ey, 13, col, 0.60 + 0.2 * math.sin(t * 4.0))
            d.ellipse((ex - 4, ey - 4, ex + 4, ey + 4), fill=(245, 250, 255), outline=col, width=1)

    def _storage_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C4
        tot = sum(p["total"] for p in st.pools) or 1
        used = sum(p["used"] for p in st.pools)
        pct = 100.0 * used / tot
        right = f"总容量 {fmt_bytes(tot)}   /   已用 {fmt_bytes(used)}   /   {pct:.1f}%"
        zh(d, (x + w - 28, y + 37), right, 18, (146, 164, 198), anchor="rm")
        rcx, rcy, rr = x + 130, y + 178, 76
        hud_ticks(d, rcx, rcy, rr, GREEN, t, spin=9.0, phase=20.0)
        ring_value(img, d, rcx, rcy, rr, pct, GREEN, thickness=16)
        d.text((rcx, rcy - 8), f"{pct:.1f}%", font=F("num", 30), fill=TEXT, anchor="mm")
        x0, bar_w = x + 240, w - 240 - 30
        colors = (GREEN, CYAN, VIOLET)
        for i, p in enumerate(st.pools[:3]):
            ty = y + 72 + i * 80
            col = colors[i % len(colors)]
            if p["pct"] >= 90:
                col = RED
            elif p["pct"] >= 80:
                col = AMBER
            d.text((x0 + bar_w, ty + 2), f"{p['pct']:.1f}%", font=F("num", 20), fill=col, anchor="ra")
            utxt = f"{fmt_bytes(p['used'])} / {fmt_bytes(p['total'])}"
            d.text((x0 + bar_w - 92, ty + 13), utxt, font=F("mono", 17), fill=(186, 200, 226), anchor="rm")
            cur = self.anim["pools"][i] if i < len(self.anim["pools"]) else p["pct"]
            bar_fill(img, d, x0, ty + 36, bar_w, 12, cur, col)

    def _system_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C5
        tp = st.temps
        drives = tp.get("drives") or []
        tiles = (
            tp.get("cpu"),
            tp.get("board"),
            tp.get("gpu"),
            max(drives) if drives else None,
        )
        tw, th = (w - 56 - 16) // 2, 62
        tx0, ty0 = x + 28, y + 72
        pkg_w = self.anim.get("pwr")
        total_w = pkg_w + NAS_BASE_POWER_W if pkg_w is not None else None
        d.text((x + w - 28, y + 37), f"≈ {total_w:.0f} W" if total_w is not None else "-- W",
               font=F("num", 24), fill=(255, 236, 190) if total_w is not None else FAINT, anchor="rm")
        for i, v in enumerate(tiles):
            rr_, cc = divmod(i, 2)
            tx, ty = tx0 + cc * (tw + 16), ty0 + rr_ * (th + 12)
            val = f"{v:.0f}°C" if v is not None else "--"
            d.text((tx + tw - 18, ty + th / 2.0), val, font=F("num", 26), fill=temp_color(v), anchor="rm")
        up = st.uptime_s
        days, rem = divmod(int(up), 86400)
        hrs, rem = divmod(rem, 3600)
        mins = rem // 60
        utxt = f"{days}天 {hrs}小时 {mins}分" if days else f"{hrs}小时 {mins}分"
        ld = st.load
        ltxt = f"{ld[0]:.2f}/{ld[1]:.2f}/{ld[2]:.2f}"
        for cx, val, kind, size in (
            (x + 26, utxt, "zh", 18),
            (x + 196, st.kernel, "mono", 15),
            (x + 376, ltxt, "mono", 15),
        ):
            if kind == "zh":
                zh(d, (cx, y + 274), val, size, (232, 240, 252), anchor="lm")
            else:
                d.text((cx, y + 274), val, font=F(kind, size), fill=(232, 240, 252), anchor="lm")

    def _traffic_dyn(self, img, d, t):
        st = self.st
        x, y, w, h = C6
        svc = self.slow.snapshot()
        chips = (
            ("Web 后台", bool(svc.get("web"))),
            ("SMB 共享", bool(svc.get("smb"))),
            ("SSH", bool(svc.get("ssh"))),
            (f"Docker {svc.get('containers', 0)}", bool(svc.get("docker"))),
        )
        cf = F("zh", 17)
        cx = x + w - 28
        for j, (label, ok) in enumerate(reversed(chips)):
            cw = int(d.textlength(label, font=cf)) + 46
            x_start = cx - cw
            col = GREEN if ok else RED
            d.rounded_rectangle((x_start, y + 19, cx, y + 53), radius=17, fill=(14, 24, 52), outline=(36, 54, 100), width=1)
            dy = y + 36
            pu = 0.5 + 0.5 * math.sin(t * 3.0 + j * 0.9)
            paste_glow(img, x_start + 18, dy, int(8 + 3 * pu), col, 0.25 + 0.35 * pu)
            d.ellipse((x_start + 14, dy - 4, x_start + 22, dy + 4), fill=col)
            d.text((x_start + 31, dy), label, font=cf, fill=(214, 228, 248), anchor="lm")
            cx = x_start - 10
        x0, x1 = x + 32, x + w - 32
        y0, y1 = y + 82, y + 210
        d.text((x1, y0 - 15), f"峰值 {max(max(st.rx_hist), max(st.tx_hist)):.1f} KB/s", font=F("zh", 15), fill=FAINT, anchor="rm")
        rx = list(st.rx_hist)
        tx = list(st.tx_hist)
        vmax = self.anim["vmax"]
        shift = self._chart_shift
        box = (x0, y0, x1, y1)
        sx = x0 + ((t * 0.085) % 1.0) * (x1 - x0)
        d.line((sx, y0, sx, y1), fill=(34, 70, 116), width=1)
        self._chart_draw(img, d, box, rx, tx, vmax, shift)
        for vals, col, offs in ((rx, CYAN, 0.0), (tx, PINK, 0.37)):
            for k in range(2):
                u = (t * 0.16 + k * 0.5 + offs) % 1.0
                pt = _curve_point(box, vals, vmax, u, shift)
                if pt is None:
                    continue
                paste_glow(img, pt[0], pt[1], 12, col, 0.68)
                d.ellipse((pt[0] - 2.5, pt[1] - 2.5, pt[0] + 2.5, pt[1] + 2.5), fill=(250, 254, 255))
        dx = (x1 - x0) / (len(rx) - 1.0)
        for vals, col in ((tx, PINK), (rx, CYAN)):
            ex = x1 - shift * dx
            ey = y1 - max(0.0, min(1.0, vals[-1] / vmax)) * (y1 - y0)
            paste_glow(img, ex, ey, 15, col, 0.62 + 0.2 * math.sin(t * 4.0))
            d.ellipse((ex - 4, ey - 4, ex + 4, ey + 4), fill=(245, 250, 255), outline=col, width=1)

    def _feather_offline(self, img, d, t, host, age, has_last):
        """Whole Feather column becomes a clear 'device disconnected' state."""
        fx, fy, fw, fh = FE
        cx = fx + fw / 2.0
        d.rounded_rectangle((fx + 14, fy + 82, fx + fw - 14, fy + fh - 12), radius=16,
                            fill=(8, 13, 30), outline=(43, 61, 104), width=1)
        d.text((cx, fy + 575), "OFFLINE", font=F("num", 72), fill=(17, 24, 49), anchor="mm")
        cy = fy + 370
        pulse = 0.5 + 0.5 * math.sin(t * 2.4)
        paste_glow(img, cx, cy, 90, RED, 0.12 + 0.05 * pulse)
        r = 46
        d.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(20, 16, 30),
                  outline=(132, 56, 68), width=3)
        q = 20
        d.line((cx - q, cy - q, cx + q, cy + q), fill=(248, 113, 113), width=6)
        d.line((cx + q, cy - q, cx - q, cy + q), fill=(248, 113, 113), width=6)
        title = "设备已丢失连接" if has_last else "等待本机连接…"
        zh(d, (cx, fy + 478), title, 30, (255, 198, 198) if has_last else (225, 235, 250),
           anchor="mm", bold=True)
        d.text((cx, fy + 518), "DEVICE CONNECTION LOST" if has_last else "WAITING FOR LOCAL PC",
               font=F("mono", 13), fill=(142, 99, 110) if has_last else FAINT, anchor="mm")
        if host:
            d.text((cx, fy + 568), host, font=F("mono", 17), fill=(208, 222, 244), anchor="mm")
        if has_last:
            last_ts = time.strftime("%H:%M:%S", time.localtime(max(0.0, t - age)))
            d.text((cx, fy + 604), f"最后通信 {last_ts}  ·  已断开 {int(age)} 秒",
                   font=F("zh", 14), fill=(154, 172, 200), anchor="mm")
        d.line((cx - 128, fy + 632, cx + 128, fy + 632), fill=(40, 56, 96), width=1)
        zh(d, (cx, fy + 670), "等待本机重新连接…", 17, (214, 228, 248), anchor="mm")
        zh(d, (cx, fy + 708), "请确认 PC 上的 FeatherMonitor 推送正在运行", 13, (116, 134, 164), anchor="mm")

    def _feather_dyn(self, img, d, t):
        """Feather column: telemetry pushed by the local PC (CPU/GPU/RAM/net/disk/temps/power)."""
        a = self.anim
        feed = self.feed
        fx, fy, fw, fh = FE
        sh = self._feed_shift
        data = self._pc_data
        age = self._pc_age
        online = data is not None and age < PC_OFFLINE_S
        dmap = data or {}

        def num(key, default=None):
            v = dmap.get(key)
            if isinstance(v, (int, float)):
                return float(v)
            return default

        def deg(key):
            v = num(key)
            return v if v is not None and v >= 0 else None

        # header: live / offline indicator + host
        label = "LIVE" if online else "OFFLINE"
        hcol = GREEN if online else RED
        lf = F("mono", 12)
        lw = d.textlength(label, font=lf)
        tx_r = fx + fw - 22
        dotx, doty = tx_r - lw - 10, fy + 56
        pu = 0.5 + 0.5 * math.sin(t * 3.0)
        paste_glow(img, dotx, doty, int(6 + 3 * pu), hcol, 0.25 + 0.3 * pu)
        d.ellipse((dotx - 3, doty - 3, dotx + 3, doty + 3), fill=hcol)
        d.text((tx_r, doty), label, font=lf, fill=hcol, anchor="rm")
        host = str(dmap.get("host") or "")
        if host:
            d.text((dotx - 12, doty), host, font=F("mono", 11), fill=(150, 168, 200) if online else FAINT, anchor="rm")

        if not online:
            self._feather_offline(img, d, t, host, age, data is not None)
            return

        # ---- CPU ----
        sx, sy, sw, shh = F_CPU
        cx, cy, r = sx + 88, sy + 112, 50
        hud_ticks(d, cx, cy, r, CYAN, t, n=36, spin=16.0, phase=0.0, inner=5, outer=9)
        ring_value(img, d, cx, cy, r, a["pc_cpu"], CYAN, thickness=11)
        d.text((cx, cy - 8), f"{int(round(num('cpu_total', 0.0) or 0.0))}%", font=F("num", 26), fill=TEXT, anchor="mm")
        x0, x1 = sx + 182, sx + sw - 18
        if data is not None:
            d.text((sx + sw - 18, sy + 22), f"{int(num('cpu_cores', 0) or 0)} 核 · {int(num('cpu_threads', 0) or 0)} 线程",
                   font=F("zh", 13), fill=(140, 158, 192), anchor="rm")
        else:
            zh(d, (sx + sw - 18, sy + 22), "等待本机数据", 13, FAINT, anchor="rm")
        hist = list(feed.cpu_hist) if feed is not None else [0.0] * HIST
        box = (x0, sy + 50, x1, sy + 110)
        vmax = a["pc_cpu_vmax"]
        area_fill(img, box, hist, vmax, CYAN, 0.32, 0.02, shift=sh)
        area_glow_line(d, box, hist, vmax, CYAN, 2, shift=sh)
        dx = (x1 - x0) / (len(hist) - 1.0)
        ex = x1 - sh * dx
        ey = box[3] - max(0.0, min(1.0, hist[-1] / vmax)) * (box[3] - box[1])
        paste_glow(img, ex, ey, 10, CYAN, 0.55 + 0.15 * math.sin(t * 4.0))
        d.ellipse((ex - 3, ey - 3, ex + 3, ey + 3), fill=(245, 250, 255), outline=CYAN, width=1)
        slot = (x1 - (x0 + 36)) / 20.0
        for i in range(20):
            bxc = x0 + 36 + (i + 0.5) * slot
            v = a["pc_cores"][i] if i < len(a["pc_cores"]) else 0.0
            v = max(0.0, min(100.0, v))
            hh = int(round(30 * v / 100.0))
            if hh > 1:
                d.rounded_rectangle((bxc - 2.5, sy + 160 - hh, bxc + 2.5, sy + 160), radius=2,
                                    fill=mix(CYAN, (150, 225, 255), 0.25))

        # ---- CPU clock / temperature / package power ----
        sx, sy, sw, shh = F_PWR

        def metric(cx, s, unit, col):
            bf, sf = F("num", 26), F("num", 15)
            wb = d.textlength(s, font=bf)
            wu = d.textlength(unit, font=sf) if unit else 0.0
            gap = 5 if unit else 0
            left = cx - (wb + gap + wu) / 2.0
            d.text((left, sy + 104), s, font=bf, fill=col, anchor="ls")
            if unit:
                d.text((left + wb + gap, sy + 104), unit, font=sf, fill=col, anchor="ls")

        mhz = num("cpu_mhz") or 0.0
        if mhz > 0:
            metric(sx + 83, f"{mhz:.0f}", "MHz", TEXT)
        else:
            metric(sx + 83, "--", "", FAINT)
        ct = deg("cpu_temp")
        if ct is None:
            ct = deg("temp_cpu")
        if ct is not None:
            metric(sx + 213, f"{ct:.1f}", "°C", temp_color(ct))
        else:
            metric(sx + 213, "--", "", FAINT)
        pw = deg("pwr_cpu")
        if pw is not None:
            metric(sx + 343, f"{pw:.1f}", "W", (255, 236, 190))
        else:
            metric(sx + 343, "--", "", FAINT)
        fan = num("cpu_fan_rpm")
        if fan is not None and fan >= 0:
            fan_txt, fcol = f"{int(round(fan))} RPM", (238, 248, 255)
        else:
            fan_txt, fcol = "-- RPM", FAINT
        d.text((sx + sw - 18, sy + 126), fan_txt, font=F("num", 18), fill=fcol, anchor="rm")

        # ---- GPU ----
        sx, sy, sw, shh = F_GPU
        gname = str(dmap.get("gpu_name") or "")
        if gname:
            d.text((sx + sw - 18, sy + 23), gname, font=F("mono", 11), fill=FAINT, anchor="rm")
        d.text((sx + 18, sy + 70), f"{int(round(num('gpu_util', 0.0) or 0.0))}%", font=F("num", 26), fill=TEXT, anchor="lm")
        gm_used, gm_total = num("gpu_mem_used"), num("gpu_mem_total")
        xg = sx + 134
        if gm_used is not None and gm_total and gm_total > 0:
            pct = max(0.0, min(100.0, 100.0 * gm_used / gm_total))
            d.text((sx + sw - 18, sy + 43), f"{gm_used / 1073741824.0:.1f} / {gm_total / 1073741824.0:.1f} GB",
                   font=F("mono", 13), fill=(186, 204, 232), anchor="rm")
            bar_fill(img, d, xg, sy + 54, sx + sw - 18 - xg, 10, pct, GREEN)
        else:
            d.text((sx + sw - 18, sy + 43), "--", font=F("mono", 13), fill=FAINT, anchor="rm")
        gt, gp, gc = deg("gpu_temp"), deg("gpu_power"), deg("gpu_clock")
        parts = [
            f"{gt:.1f}°C" if gt is not None else "温度 --",
            f"{int(round(gc))} MHz" if gc is not None else "频率 --",
            f"{gp:.1f} W" if gp is not None else "功耗 --",
        ]
        d.text((xg, sy + 86), "  ·  ".join(parts), font=F("zh", 13), fill=(170, 188, 218), anchor="lm")

        # ---- memory ----
        sx, sy, sw, shh = F_MEM
        used_gb = (num("mem_used", 0.0) or 0.0) / 1073741824.0
        total_gb = (num("mem_total", 0.0) or 0.0) / 1073741824.0
        avail_gb = (num("mem_avail", 0.0) or 0.0) / 1073741824.0
        x0, x1 = sx + 18, sx + sw - 18
        if data is not None:
            d.text((x0, sy + 44), f"{used_gb:.1f}", font=F("num", 22), fill=(240, 248, 255), anchor="lm")
            wnum = d.textlength(f"{used_gb:.1f}", font=F("num", 22))
            d.text((x0 + wnum + 6, sy + 46), f"/ {total_gb:.1f} GB", font=F("mono", 13), fill=MUTED, anchor="lm")
            bar_fill(img, d, x0, sy + 60, x1 - x0, 10, a["pc_mem"], VIOLET)
            zh(d, (x0, sy + 88), f"可用 {avail_gb:.1f} GB", 12, MUTED, anchor="lm")
            d.text((x1, sy + 88), f"{int(round(num('mem_pct', 0.0) or 0.0))}%", font=F("num", 14), fill=VIOLET, anchor="rm")
        else:
            d.text((x0, sy + 44), "-- GB", font=F("num", 20), fill=FAINT, anchor="lm")
            zh(d, (x0, sy + 88), "等待本机数据", 12, FAINT, anchor="lm")

        # ---- temperature ----
        sx, sy, sw, shh = F_TMP
        gt, bt = deg("gpu_temp"), deg("temp_board")
        for i, v in enumerate((gt, bt)):
            yy = sy + 52 + i * 29
            if v is None:
                d.text((sx + sw - 16, yy), "--", font=F("num", 18), fill=FAINT, anchor="rm")
            else:
                d.text((sx + sw - 16, yy), f"{v:.1f}°C", font=F("num", 18), fill=temp_color(v), anchor="rm")

        # ---- network ----
        sx, sy, sw, shh = F_NET
        x0, x1 = sx + 18, sx + sw - 18
        nn = str(dmap.get("net_name") or "")
        if nn:
            zh(d, (sx + sw - 16, sy + 23), nn, 11, FAINT, anchor="rm")
        d.text((sx + 18, sy + 64), fmt_rate(num("net_down", 0.0) or 0.0), font=F("num", 20),
               fill=(238, 248, 255), anchor="lm")
        d.text((sx + 202, sy + 64), fmt_rate(num("net_up", 0.0) or 0.0), font=F("num", 20),
               fill=(238, 248, 255), anchor="lm")
        box = (x0, sy + 80, x1, sy + 110)
        hist_r = list(feed.rx_hist) if feed is not None else [0.0] * HIST
        hist_t = list(feed.tx_hist) if feed is not None else [0.0] * HIST
        vmax = a["pc_vmax"]
        area_fill(img, box, hist_r, vmax, CYAN, 0.30, 0.02, shift=sh)
        area_fill(img, box, hist_t, vmax, PINK, 0.32, 0.03, shift=sh)
        area_glow_line(d, box, hist_r, vmax, CYAN, 2, shift=sh)
        area_glow_line(d, box, hist_t, vmax, PINK, 2, shift=sh)
        ndx = (x1 - x0) / (len(hist_r) - 1.0)
        for series, col in ((hist_t, PINK), (hist_r, CYAN)):
            ex = x1 - sh * ndx
            ey = box[3] - max(0.0, min(1.0, series[-1] / vmax)) * (box[3] - box[1])
            d.ellipse((ex - 2.5, ey - 2.5, ex + 2.5, ey + 2.5), fill=(245, 250, 255), outline=col, width=1)

        # ---- storage ----
        sx, sy, sw, shh = F_STO
        dr, dw = num("disk_read", 0.0) or 0.0, num("disk_write", 0.0) or 0.0
        d.text((sx + sw - 16, sy + 23), f"R {fmt_rate(dr)} · W {fmt_rate(dw)}", font=F("mono", 11),
               fill=(150, 168, 200), anchor="rm")
        x0, x1 = sx + 18, sx + sw - 18
        vols = dmap.get("vols") or []
        colors = (GREEN, CYAN, VIOLET)
        for i, v in enumerate(vols[:3]):
            try:
                total = float(v.get("total") or 0.0)
                used = float(v.get("used") or 0.0)
            except Exception:
                total = used = 0.0
            pct = max(0.0, min(100.0, 100.0 * used / total)) if total > 0 else 0.0
            col = colors[i % len(colors)]
            if pct >= 90:
                col = RED
            elif pct >= 80:
                col = AMBER
            ry = sy + 44 + i * 26
            letter = str(v.get("l") or "")
            lab = str(v.get("label") or "")
            zh(d, (x0, ry), f"{letter}: {lab}" if lab else f"{letter}:", 13, (226, 236, 250), anchor="lm")
            d.text((x1 - 52, ry + 1), f"{fmt_bytes(used)} / {fmt_bytes(total)}", font=F("mono", 11),
                   fill=(176, 192, 220), anchor="rm")
            d.text((x1, ry), f"{pct:.1f}%", font=F("num", 13), fill=col, anchor="rm")
            d.rounded_rectangle((x0, ry + 9, x1, ry + 15), radius=3, fill=(22, 33, 66))
            bar_fill(img, d, x0, ry + 9, x1 - x0, 6, pct, col)
        if not vols:
            zh(d, (x0, sy + 44), "等待本机数据…", 13, FAINT, anchor="lm")


# ----------------------------------------------------------------------------
# framebuffer / tty
# ----------------------------------------------------------------------------
class TtyController:
    """Keep tty1 in normal KD_TEXT mode so VT switching (Ctrl+Alt+F2 etc.) always works."""

    def __init__(self, dev=TTY_DEV):
        self.dev = dev
        self.fd = os.open(dev, os.O_RDWR | os.O_NOCTTY)
        os.write(self.fd, b"\x1b[?25l\x1b[9;0]\x1b[14;0\x1b[2J\x1b[H")
        self.ready = True

    def active(self):
        return read_file("/sys/class/tty/tty0/active").strip() == os.path.basename(self.dev)

    def set_text(self):
        if self.ready:
            self.ready = False
            try:
                os.write(self.fd, b"\x1b[?25h")
            except Exception:
                pass
            try:
                fcntl.ioctl(self.fd, 0x4B3A, 0)
            except Exception:
                pass

    def close(self):
        try:
            os.close(self.fd)
        except Exception:
            pass


def pil_rgba_view(img, w, h):
    """Writable numpy view of a PIL RGBA image's pixel buffer (validated, None on mismatch).

    Layout follows Pillow 9.4: PyImagingObject { PyObject_HEAD; Imaging* im; } and
    ImagingMemoryInstance { mode[7]; type; depth; bands; xsize; ysize; palette;
    image8; image32; char **image; ...; pixelsize; linesize; }.
    """
    im_ptr = ctypes.c_void_p.from_address(id(img.im) + 16).value
    if not im_ptr:
        return None
    if ctypes.string_at(im_ptr, 4) != b"RGBA":
        return None
    if ctypes.c_int.from_address(im_ptr + 20).value != w or ctypes.c_int.from_address(im_ptr + 24).value != h:
        return None
    if ctypes.c_int.from_address(im_ptr + 80).value != 4 or ctypes.c_int.from_address(im_ptr + 84).value != w * 4:
        return None
    rowarr = ctypes.c_void_p.from_address(im_ptr + 56).value
    if not rowarr:
        return None
    row0 = ctypes.c_void_p.from_address(rowarr).value
    row1 = ctypes.c_void_p.from_address(rowarr + 8).value
    if not row0 or row1 != row0 + w * 4:
        return None
    buf = (ctypes.c_ubyte * (w * h * 4)).from_address(row0)
    return np.ctypeslib.as_array(buf).reshape(h, w, 4)


def capture_fb(path):
    with open(FB_DEV, "rb") as fh:
        raw = fh.read(W * H * 4)
    img = Image.frombuffer("RGB", (W, H), raw, "raw", "BGRX", 0, 1).copy()
    img.save(path)
    print("captured", path, img.size)


def save_preview(img, path):
    arr = np.asarray(img)[:, :, [2, 1, 0]]
    Image.fromarray(arr, "RGB").save(path)
    print("preview saved", path, (W, H))


def run_live(stats, fps, feed=None):
    # ---- cold-boot safety: wait for framebuffer / tty1 ----
    t_boot = time.monotonic()
    while not (os.path.exists(FB_DEV) and os.path.exists(TTY_DEV)):
        if time.monotonic() - t_boot > 60.0:
            raise RuntimeError("framebuffer or tty1 not available yet")
        time.sleep(0.2)
    # ---- warm-up: fnOS mounts/network may still be coming up at multi-user ----
    t_warm = time.monotonic()
    while True:
        if (not stats.ip) or stats.ip.startswith("127."):
            m = re.search(r"IPv4 for \S+:\s*([\d.]+)", read_file("/etc/issue"))
            ip_c = m.group(1) if m else ""
            if not ip_c or ip_c.startswith("127."):
                try:
                    ip_c = socket.gethostbyname(stats.hostname)
                except Exception:
                    ip_c = ""
            if ip_c and not ip_c.startswith("127."):
                stats.ip = ip_c
        now = time.monotonic()
        stats.update(now)
        stats._read_temps()
        stats._read_pools()
        ip_ok = bool(stats.ip) and not stats.ip.startswith("127.")
        if len(stats.pools) >= 3 and ip_ok:
            break
        if now - t_warm > 30.0:
            print(f"boot warm-up timeout: pools={len(stats.pools)} ip={stats.ip}", flush=True)
            break
        time.sleep(0.3)
    fh = open(FB_DEV, "r+b", buffering=0)
    mm = mmap.mmap(fh.fileno(), W * H * 4, access=mmap.ACCESS_WRITE)
    fb_arr = np.frombuffer(mm, dtype=np.uint8).reshape(H, W, 4)
    tty = TtyController()
    slow = SlowChecks()
    slow.start()
    if feed is not None:
        feed.start()
    stats.update(time.monotonic())  # populate pools/temps before static chrome is built
    dpy = Display(stats, slow, feed)
    stop = {"flag": False}

    def _sig(signum, frame):
        stop["flag"] = True

    signal.signal(signal.SIGTERM, _sig)
    signal.signal(signal.SIGINT, _sig)

    period = 1.0 / max(1.0, fps)
    last = time.monotonic()
    err_count = 0
    fast_blit = None  # decided on the first frame
    print("dashboard started", flush=True)
    try:
        while not stop["flag"]:
            loop_start = time.monotonic()
            if not tty.active():
                time.sleep(0.2)
                last = time.monotonic()
                continue
            dt = min(0.25, max(0.001, loop_start - last))
            last = loop_start
            try:
                stats.update(loop_start)
                img = dpy.render(loop_start, time.time(), dt)
                if fast_blit is None:
                    try:
                        view = pil_rgba_view(img, W, H)
                        fast_blit = view is not None and tuple(int(x) for x in view[5, 5]) == img.getpixel((5, 5))
                    except Exception:
                        fast_blit = False
                    if not fast_blit:
                        print("fast blit unavailable, using tobytes fallback", flush=True)
                if fast_blit:
                    fb_arr[:] = pil_rgba_view(img, W, H)
                else:
                    bb = img.tobytes("raw", "RGBA")
                    fb_arr[:] = np.frombuffer(bb, dtype=np.uint8).reshape(H, W, 4)
                err_count = 0
            except Exception:
                err_count += 1
                if err_count <= 3 or err_count % 50 == 0:
                    traceback.print_exc()
                time.sleep(0.5)
                continue
            spent = time.monotonic() - loop_start
            if spent < period:
                time.sleep(period - spent)
    finally:
        try:
            tty.set_text()
        except Exception:
            pass
        tty.close()
        try:
            mm.close()
            fh.close()
        except Exception:
            pass
        print("dashboard stopped", flush=True)


def main():
    gc.disable()  # deterministic frame times: no cyclic-GC pauses
    ap = argparse.ArgumentParser()
    ap.add_argument("--preview", help="render frames to PNG for inspection (does not touch fb0)")
    ap.add_argument("--frames", type=int, default=40)
    ap.add_argument("--capture", help="capture current /dev/fb0 to PNG")
    ap.add_argument("--fps", type=float, default=FPS)
    args = ap.parse_args()

    if args.capture:
        capture_fb(args.capture)
        return

    stats = Stats()
    slow = SlowChecks()
    feed = PcFeed()
    if args.preview:
        if feed.start():
            t_wait = time.monotonic()
            while time.monotonic() - t_wait < 1.6:
                d, _age = feed.snapshot()
                if d is not None:
                    break
                time.sleep(0.05)
        d, _age = feed.snapshot()
        if d is None:
            feed.seed_demo()
        now = time.monotonic()
        stats.update(now)
        time.sleep(0.6)
        now = time.monotonic()
        stats.update(now)
        stats.update(now + 2.1)
        stats.seed_demo()
        dpy = Display(stats, slow, feed)
        t0 = time.time()
        img = None
        for i in range(args.frames):
            t = t0 + i * 0.05
            img = dpy.render(time.monotonic() + i * 0.05, t, 0.05, preview=True)
        save_preview(img, args.preview)
        return

    run_live(stats, args.fps, feed)


if __name__ == "__main__":
    main()
