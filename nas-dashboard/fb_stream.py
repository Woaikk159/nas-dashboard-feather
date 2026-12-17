#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Read-only live MJPEG view of the server framebuffer (/dev/fb0).

Runs next to dashboard.py without touching framebuffer writes: it only reads
/dev/fb0, encodes the latest frame as JPEG and broadcasts it to web clients,
so whatever is on the physical monitor (tty1 dashboard, text console, ...) can
be watched live from another machine's browser.

Endpoints
    /               responsive viewer page (auto-reconnect, F fullscreen, H hud)
    /stream         multipart/x-mixed-replace MJPEG stream
    /snapshot.jpg   one JPEG frame
    /stats          JSON: measured fps, viewers, size, frame bytes

Usage
    python3 fb_stream.py                  # 0.0.0.0:8090, 12 fps, 1280x720
    python3 fb_stream.py --width 0        # native resolution
    python3 fb_stream.py --port 9000 --fps 10 --quality 70
"""

import argparse
import io
import json
import os
import signal
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from PIL import Image

RESAMPLE = getattr(Image, "Resampling", Image).BILINEAR


def detect_geometry(fb_path):
    """Return (width, height, stride_bytes) of a Linux framebuffer device."""
    base = "/sys/class/graphics/" + os.path.basename(fb_path)
    w, h, stride = 1920, 1080, 1920 * 4
    try:
        with open(base + "/virtual_size") as fh:
            parts = fh.read().strip().split(",")
        w, h = int(parts[0]), int(parts[1])
    except Exception:
        pass
    try:
        with open(base + "/stride") as fh:
            stride = int(fh.read().strip())
    except Exception:
        pass
    if stride < w * 4:
        stride = w * 4
    return max(1, w), max(1, h), stride


class FrameSource:
    """Single capture/encode thread shared by all clients."""

    def __init__(self, fb_path, out_width, fps, quality):
        self.fb_path = fb_path
        self.fps = max(1.0, min(60.0, float(fps)))
        self.quality = int(max(20, min(95, int(quality))))
        self.fb_w, self.fb_h, self.stride = detect_geometry(fb_path)
        if 0 < int(out_width) < self.fb_w:
            self.out_w = int(out_width)
            self.out_h = max(2, int(round(self.fb_h * self.out_w / float(self.fb_w) / 2.0)) * 2)
        else:
            self.out_w, self.out_h = self.fb_w, self.fb_h
        self.fb_size = self.stride * self.fb_h

        self.fd = os.open(fb_path, os.O_RDONLY)
        self._cond = threading.Condition()
        self._stop = threading.Event()
        self._seq = 0
        self._jpeg = None
        self._ts = 0.0
        self._demand = 0      # streams + snapshot waiters currently wanting frames
        self._streams = 0     # long-lived MJPEG viewers (for /stats)
        self._fps_ema = 0.0
        self._enc_ms = 0.0
        self._thread = threading.Thread(target=self._producer, name="fb-producer", daemon=True)

    # -- lifecycle -----------------------------------------------------------
    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()
        with self._cond:
            self._cond.notify_all()
        if self._thread.is_alive():
            self._thread.join(timeout=2.0)
        try:
            os.close(self.fd)
        except OSError:
            pass

    def is_stopping(self):
        return self._stop.is_set()

    # -- capture / encode ----------------------------------------------------
    def _read_raw(self):
        raw = b""
        try:
            raw = os.pread(self.fd, self.fb_size, 0)
        except OSError:
            raw = b""
        if len(raw) != self.fb_size:
            chunks = []
            off = 0
            while off < self.fb_size:
                try:
                    part = os.pread(self.fd, self.fb_size - off, off)
                except OSError:
                    break
                if not part:
                    break
                chunks.append(part)
                off += len(part)
            raw = b"".join(chunks)
            if len(raw) < self.fb_size:
                raw += b"\x00" * (self.fb_size - len(raw))
        return raw

    def encode(self):
        t0 = time.perf_counter()
        raw = self._read_raw()
        img = Image.frombuffer("RGB", (self.fb_w, self.fb_h), raw, "raw", "BGRX", 0, self.stride)
        if (self.out_w, self.out_h) != (self.fb_w, self.fb_h):
            img = img.resize((self.out_w, self.out_h), RESAMPLE)
        buf = io.BytesIO()
        img.save(buf, "JPEG", quality=self.quality, subsampling=2)
        self._enc_ms = (time.perf_counter() - t0) * 1000.0
        return buf.getvalue()

    def _producer(self):
        period = 1.0 / self.fps
        nxt = time.monotonic()
        prev_t = 0.0
        while not self._stop.is_set():
            with self._cond:
                while self._demand <= 0 and not self._stop.is_set():
                    self._cond.wait(0.5)
                    nxt = time.monotonic()
                    prev_t = 0.0
                if self._stop.is_set():
                    break
            try:
                jpeg = self.encode()
            except Exception as exc:  # never kill the producer permanently
                print("fb-stream encode error:", repr(exc), flush=True)
                self._stop.wait(0.5)
                nxt = time.monotonic()
                continue
            now = time.monotonic()
            if prev_t:
                inst = 1.0 / max(1e-3, now - prev_t)
                self._fps_ema = inst if self._fps_ema <= 0 else self._fps_ema * 0.85 + inst * 0.15
            prev_t = now
            with self._cond:
                self._jpeg = jpeg
                self._seq += 1
                self._ts = time.time()
                self._cond.notify_all()
            nxt += period
            delay = nxt - time.monotonic()
            if delay > 0:
                self._stop.wait(delay)
            elif delay < -period:
                nxt = time.monotonic()

    # -- client helpers ------------------------------------------------------
    def wait_frame(self, after_seq, timeout):
        deadline = time.monotonic() + timeout
        with self._cond:
            while self._seq == after_seq and not self._stop.is_set():
                rem = deadline - time.monotonic()
                if rem <= 0:
                    break
                self._cond.wait(min(rem, 0.5))
            return self._jpeg, self._seq, self._ts

    def acquire_stream(self):
        with self._cond:
            self._streams += 1
            self._demand += 1
            seq = self._seq
            self._cond.notify_all()
            return seq

    def release_stream(self):
        with self._cond:
            self._streams = max(0, self._streams - 1)
            self._demand = max(0, self._demand - 1)
            self._cond.notify_all()

    def snapshot(self, timeout=4.0):
        with self._cond:
            base = self._seq
            self._demand += 1
            self._cond.notify_all()
        try:
            jpeg, seq, ts = self.wait_frame(base, timeout)
            if jpeg is None:
                with self._cond:
                    jpeg, seq, ts = self._jpeg, self._seq, self._ts
            return jpeg, seq, ts
        finally:
            with self._cond:
                self._demand = max(0, self._demand - 1)
                self._cond.notify_all()

    def stats(self):
        with self._cond:
            return {
                "ok": self._jpeg is not None,
                "fps": round(self._fps_ema, 1),
                "clients": self._streams,
                "width": self.out_w,
                "height": self.out_h,
                "frame_bytes": len(self._jpeg) if self._jpeg else 0,
                "encode_ms": round(self._enc_ms, 1),
                "seq": self._seq,
                "age": round(time.time() - self._ts, 2) if self._ts else None,
                "fb": [self.fb_w, self.fb_h],
            }


PAGE = """<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NAS 屏幕实况</title>
<style>
  html,body{margin:0;height:100%;background:#000;overflow:hidden;font-family:system-ui,"Segoe UI","Microsoft YaHei",sans-serif}
  #v{position:fixed;inset:0;width:100%;height:100%;object-fit:contain;display:block;background:#000}
  #hud{position:fixed;left:50%;bottom:18px;transform:translateX(-50%);display:flex;gap:12px;align-items:center;padding:8px 16px;border-radius:999px;background:rgba(8,14,30,.74);border:1px solid rgba(90,130,200,.35);color:#cfe3ff;font-size:13px;letter-spacing:.3px;backdrop-filter:blur(6px);transition:opacity .4s;user-select:none;white-space:nowrap}
  #hud.hidden{opacity:0;pointer-events:none}
  #dot{width:8px;height:8px;border-radius:50%;background:#f87171;box-shadow:0 0 8px #f87171;transition:background .3s,box-shadow .3s}
  #dot.ok{background:#34d399;box-shadow:0 0 8px #34d399}
  #sep{width:1px;height:14px;background:rgba(120,150,200,.35)}
  #tip{position:fixed;right:16px;top:14px;color:#7c93b8;font-size:12px;transition:opacity .4s;user-select:none}
  #tip.hidden{opacity:0}
  body.idle{cursor:none}
</style>
</head>
<body>
<img id="v" alt="NAS 屏幕实况">
<div id="hud"><span id="dot"></span><span id="st">连接中…</span><span id="sep"></span><span id="meta"></span></div>
<div id="tip">F 全屏 · H 隐藏信息</div>
<script>
(function () {
  var img = document.getElementById('v');
  var dot = document.getElementById('dot');
  var st = document.getElementById('st');
  var meta = document.getElementById('meta');
  var hud = document.getElementById('hud');
  var tip = document.getElementById('tip');
  var retry = null, hideTimer = null;

  function connect() {
    img.src = '/stream?t=' + Date.now();
  }
  img.addEventListener('error', function () {
    dot.classList.remove('ok');
    st.textContent = '连接断开，重连中…';
    clearTimeout(retry);
    retry = setTimeout(connect, 1200);
  });

  function poll() {
    fetch('/stats', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (s) {
      dot.classList.add('ok');
      st.textContent = '实时';
      meta.textContent = s.fps.toFixed(0) + ' fps · ' + s.width + '×' + s.height +
        ' · ' + s.clients + ' 人观看 · ' + (s.frame_bytes / 1024).toFixed(0) + ' KB/帧';
    }).catch(function () {
      dot.classList.remove('ok');
      st.textContent = 'NAS 无响应，重试中…';
    }).then(function () { setTimeout(poll, 2000); });
  }

  function wake() {
    document.body.classList.remove('idle');
    hud.classList.remove('hidden');
    tip.classList.remove('hidden');
    clearTimeout(hideTimer);
    hideTimer = setTimeout(function () {
      hud.classList.add('hidden');
      tip.classList.add('hidden');
      document.body.classList.add('idle');
    }, 4000);
  }
  document.addEventListener('mousemove', wake);
  document.addEventListener('keydown', function (e) {
    if (e.key === 'f' || e.key === 'F') {
      if (document.fullscreenElement) { document.exitFullscreen(); }
      else { document.documentElement.requestFullscreen().catch(function () {}); }
    } else if (e.key === 'h' || e.key === 'H') {
      hud.classList.toggle('hidden');
      tip.classList.toggle('hidden');
    }
  });
  wake();
  connect();
  poll();
})();
</script>
</body>
</html>
"""


class StreamServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, fmt, *args):
        pass

    def setup(self):
        super().setup()
        try:
            self.connection.settimeout(8.0)
        except OSError:
            pass

    def _reply(self, code, ctype, body, cache="no-store"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", cache)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        src = self.server.source
        if path in ("/", "/index.html"):
            self._reply(200, "text/html; charset=utf-8", self.server.page)
        elif path == "/stats":
            self._reply(200, "application/json; charset=utf-8", json.dumps(src.stats()).encode("utf-8"))
        elif path in ("/snapshot.jpg", "/frame.jpg"):
            jpeg, _seq, _ts = src.snapshot()
            if not jpeg:
                self._reply(503, "text/plain; charset=utf-8", b"no frame yet")
                return
            self._reply(200, "image/jpeg", jpeg)
        elif path == "/stream":
            self._stream(src)
        else:
            self._reply(404, "text/plain; charset=utf-8", b"not found")

    def _stream(self, src):
        last = src.acquire_stream()
        try:
            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.send_header("Cache-Control", "no-cache, no-store, must-revalidate, max-age=0")
            self.send_header("Pragma", "no-cache")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            while not src.is_stopping():
                jpeg, seq, _ts = src.wait_frame(last, 8.0)
                if jpeg is None or seq == last:
                    continue
                head = (
                    b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: "
                    + str(len(jpeg)).encode("ascii")
                    + b"\r\n\r\n"
                )
                self.wfile.write(head)
                self.wfile.write(jpeg)
                self.wfile.write(b"\r\n")
                self.wfile.flush()
                last = seq
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, socket.timeout, OSError, ValueError):
            pass
        finally:
            src.release_stream()


def main():
    ap = argparse.ArgumentParser(description="Live MJPEG stream of /dev/fb0")
    ap.add_argument("--fb", default="/dev/fb0", help="framebuffer device or raw BGRX dump")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8090)
    ap.add_argument("--fps", type=float, default=12.0)
    ap.add_argument("--width", type=int, default=1280, help="output JPEG width, 0 = native")
    ap.add_argument("--quality", type=int, default=72, help="JPEG quality 20-95")
    args = ap.parse_args()

    src = FrameSource(args.fb, args.width, args.fps, args.quality)
    src.start()
    srv = StreamServer((args.host, args.port), Handler)
    srv.source = src
    srv.page = PAGE.encode("utf-8")
    print(
        "fb-stream: http://%s:%d/  fb=%s %dx%d -> %dx%d @ %gfps q=%d"
        % (args.host, args.port, args.fb, src.fb_w, src.fb_h, src.out_w, src.out_h, args.fps, src.quality),
        flush=True,
    )

    def _stop(signum, frame):
        threading.Thread(target=srv.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)
    try:
        srv.serve_forever(poll_interval=0.5)
    finally:
        src.stop()
        srv.server_close()
        print("fb-stream stopped", flush=True)


if __name__ == "__main__":
    main()
