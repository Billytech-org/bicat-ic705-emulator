#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""IC-705 emulator front panel: one local web page that starts the emulator and is its front.

    python3 host/panel/panel.py [--port 6705] [--qemu PATH] [--data DIR] [--monitor unix|stdio]
                                [--idle-exit SECS] [--open]

Serves on 127.0.0.1 only:
  /                      the panel page (static/index.html), drawn from art/faces/ic705.{svg,json}
  /art/..., /static/...  the drawing, themes and scripts
  GET  /api/state        JSON: phase (off|booting|on), image list, chosen image, speed, ...
  POST /api/import?name= body = your own Icom IC-705 update file (.dat): checked and decoded by
                         host/tools/ic705_flash.py into a flash image + blank settings EEPROM in the data folder
  POST /api/start {image} /api/stop /api/reset {image} /api/delete {image}
  POST /api/key {key, down}       a front key (names as in KEYS below)
  POST /api/encoder {enc, steps}  knob encoder 0 TWIN PBT, 1 AF/RF-SQL, 2 MULTI
  POST /api/dial {counts}         main dial (4 counts = 1 detent)
  POST /api/touch {x, y} | {up}   the touch panel in screen pixels (480 x 272)
  GET  /api/frame?since=N         the screen as raw RGB (X-Seq, X-Width, X-Height headers); 204 if not newer
  GET  /api/presence              an event stream the page keeps open (--idle-exit stops when no page is open)

QEMU's monitor (HMP) is a unix socket in the run folder, or QEMU's own stdin/stdout (--monitor stdio, the Windows
default: Python on Windows has no AF_UNIX, and a TCP monitor would be open to every local program).
The data folder (default ~/.ic705-emulator, %LOCALAPPDATA%\\ic705-emulator on Windows) holds what is made from your
firmware file: images/<name>/flash.bin and images/<name>/ee705_{0..3}.bin (the radio's settings, kept between runs).
Nothing from Icom is in this program.
"""
import argparse
import http.server
import json
import os
import queue
import re
import shutil
import socket
import socketserver
import subprocess
import sys
import threading
import time
import urllib.parse
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]                                       # the repository (or the install folder)
sys.path.insert(0, str(ROOT / "host" / "tools"))
import ic705_flash  # noqa: E402

WINDOWS = sys.platform == "win32"
VERSION = "0.1.2"
# QEMU -icount shift: guest time per instruction is 2**shift ns. With 1 (500 MIPS, faster than the radio's
# 400 MHz Cortex-A9) the firmware's timed waits cost twice the host work they cost with 2 (250 MIPS), so 2 reaches
# the first screen in about half the time (measured 151 s against 300-310 s). 3 is too slow: the firmware no
# longer answers the CI-V power-on.
SHIFT_DEFAULT = 2

# Front keys. sub: sub-CPU front switch bit (scif3 keys705). adc: resistor-ladder key [channel, level].
# From the emulator's earlier panel (host/live/panel/panel.html), each checked by pressing it in the emulator.
KEYS = {
    "TWIN PBT": {"sub": 0}, "MULTI": {"sub": 1}, "RIT/ΔTX": {"sub": 2}, "MENU": {"sub": 3},
    "AF/RF-SQL": {"sub": 4}, "CALL/DR": {"sub": 5}, "VOX/BK-IN": {"sub": 6}, "FUNCTION": {"sub": 7},
    "M.SCOPE": {"sub": 8}, "QUICK": {"sub": 9}, "EXIT": {"sub": 10}, "SPEECH/LOCK": {"sub": 11},
    "AUTO TUNE": {"sub": 12}, "SCAN": {"sub": 13}, "MPAD": {"sub": 14}, "XFC": {"sub": 15},
    "UP": {"adc": [6, 350]}, "DN": {"adc": [6, 550]}, "V/M": {"adc": [6, 64]},
    "POWER": {"pin": "3.9"},
}
NAME_OK = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._ -]{0,63}$")


def log(*a):
    if sys.stderr is not None:
        print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)


def data_dir(arg=None):
    if arg:
        return Path(arg)
    if os.environ.get("IC705_DATA"):
        return Path(os.environ["IC705_DATA"])
    if WINDOWS:
        return Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData/Local")) / "ic705-emulator"
    return Path.home() / ".ic705-emulator"


def default_qemu():
    for p in (ROOT / "qemu" / "qemu-system-arm.exe", ROOT / "qemu-machine/qemu-src/build/qemu-system-arm"):
        if p.exists():
            return str(p)
    return shutil.which("qemu-system-arm") or "qemu-system-arm"


# ------------------------------------------------------------------ QEMU monitor (HMP)
class Monitor:
    """One persistent connection to QEMU's HMP monitor (a unix socket)."""

    def __init__(self, path):
        self.path, self.sock, self.lock = str(path), None, threading.Lock()

    def _connect(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(20)
        s.connect(self.path)
        self.sock = s
        self._read_prompt()

    def _read_prompt(self):
        buf = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            chunk = self.sock.recv(65536)
            if not chunk:
                raise OSError("monitor closed")
            buf += chunk
        return buf

    @staticmethod
    def _clean(out):
        out = out.decode(errors="replace").replace("\r", "")
        lines = [ln.split("\x1b[K")[-1] for ln in out.split("\n")]
        return "\n".join(ln for ln in lines[1:-1] if ln.strip())

    def cmd(self, c):
        with self.lock:
            for attempt in (0, 1):
                try:
                    if self.sock is None:
                        self._connect()
                    self.sock.sendall(c.encode() + b"\n")
                    return self._clean(self._read_prompt())
                except OSError:
                    self.close()
                    if attempt:
                        raise

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None


class StdioMonitor(Monitor):
    """QEMU's monitor on its own stdin/stdout (-monitor stdio): only this process can use it."""

    def __init__(self, proc):
        super().__init__("stdio")
        self.proc, self.q, self.pending, self.banner = proc, queue.Queue(), b"", False
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        fd = self.proc.stdout.fileno()
        while True:
            try:
                b = os.read(fd, 65536)
            except OSError:
                b = b""
            self.q.put(b)
            if not b:
                return

    def _read_prompt(self):
        buf, deadline = self.pending, time.time() + 20
        self.pending = b""
        while not buf.rstrip().endswith(b"(qemu)"):
            try:
                chunk = self.q.get(timeout=max(0.01, deadline - time.time()))
            except queue.Empty:
                raise OSError("monitor timeout")
            if not chunk:
                self.q.put(b"")
                raise OSError("monitor closed")
            buf += chunk
        return buf

    def cmd(self, c):
        with self.lock:
            if self.proc.poll() is not None:
                raise OSError("monitor closed")
            if not self.banner:
                self._read_prompt()
                self.banner = True
            self.proc.stdin.write(c.encode() + b"\n")
            self.proc.stdin.flush()
            return self._clean(self._read_prompt())

    def close(self):
        pass


class KillOnClose:
    """Windows: a job object that ends QEMU when this server ends, however it ends."""

    def __init__(self):
        self.job = None
        if not WINDOWS:
            return
        try:
            import ctypes
            from ctypes import wintypes
            k32 = ctypes.WinDLL("kernel32", use_last_error=True)

            class Basic(ctypes.Structure):
                _fields_ = [("a", ctypes.c_int64), ("b", ctypes.c_int64), ("LimitFlags", wintypes.DWORD),
                            ("c", ctypes.c_size_t), ("d", ctypes.c_size_t), ("e", wintypes.DWORD),
                            ("f", ctypes.c_size_t), ("g", wintypes.DWORD), ("h", wintypes.DWORD)]

            class Ext(ctypes.Structure):
                _fields_ = [("Basic", Basic), ("Io", ctypes.c_uint64 * 6), ("p", ctypes.c_size_t),
                            ("q", ctypes.c_size_t), ("r", ctypes.c_size_t), ("s", ctypes.c_size_t)]
            k32.CreateJobObjectW.restype = wintypes.HANDLE
            job = k32.CreateJobObjectW(None, None)
            info = Ext()
            info.Basic.LimitFlags = 0x2000                     # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if job and k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info)):
                k32.GetCurrentProcess.restype = wintypes.HANDLE
                k32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(k32.GetCurrentProcess()))
                self.job = job
        except (OSError, AttributeError, ValueError):
            self.job = None


# ------------------------------------------------------------------ the radio
class Radio:
    def __init__(self, qemu, data, monitor, shift=None):
        self.shift = shift or SHIFT_DEFAULT
        self.qemu, self.data, self.monitor_kind = qemu, data, monitor
        self.proc, self.mon, self.image, self.phase = None, None, None, "off"
        self.lock = threading.RLock()
        self.mask, self.frame, self.seq, self.t0, self.lit_since = 0, None, 0, 0.0, None
        self.frame_cond = threading.Condition()
        self.error, self.step, self.speed, self.vt = "", "", None, 0.0

    def images(self):
        d = self.data / "images"
        return sorted(p.name for p in d.iterdir() if (p / "flash.bin").exists()) if d.exists() else []

    def import_file(self, name, raw):
        stem = Path(name).stem or "firmware"
        stem = re.sub(r"[^A-Za-z0-9._-]", "_", stem)[:40]
        u = ic705_flash.open_update(raw)                      # Refused with a clear text if it is not one
        d = self.data / "images" / stem
        if self.image == stem:
            self.stop()
        ic705_flash.write_atomic(str(d / "flash.bin"), ic705_flash.stock_flash(u.body))
        ic705_flash.blank_eeprom(str(d), force=True)          # a new image starts with a factory radio
        (d / "version.txt").write_text(u.version.strip() + "\n")
        return stem, u.version.strip()

    def start(self, image):
        with self.lock:
            self.stop()
            d = self.data / "images" / image
            if not NAME_OK.match(image) or not (d / "flash.bin").exists():
                raise ValueError(f"no image {image!r}: import your IC-705 update file first")
            run = self.data / "run"
            run.mkdir(parents=True, exist_ok=True)
            cmd = [self.qemu, "-M", "rz-a1h", "-display", "none", "-kernel", str(d / "flash.bin"),
                   "-serial", "none", "-icount", f"shift={self.shift},sleep=off", "-rtc", "base=utc,clock=vm"]
            for n in range(4):
                cmd += ["-drive", f"if=none,id=ee705{n},format=raw,file={d / f'ee705_{n}.bin'}"]
            cmd += ["-global", "rza1h-riic.ee705-prefix=ee705"]
            stdio = self.monitor_kind == "stdio"
            sock = run / "monitor.sock"
            if stdio:
                cmd += ["-monitor", "stdio"]
            else:
                if sock.exists():
                    sock.unlink()
                cmd += ["-monitor", f"unix:{sock},server=on,wait=off"]
            env = dict(os.environ, RZA1H_SSIF_HZ="48000")
            logf = open(run / "qemu.log", "wb")
            flags = 0x08000000 if WINDOWS else 0                # CREATE_NO_WINDOW
            log("start", " ".join(cmd))
            self.proc = subprocess.Popen(cmd, cwd=run, env=env, stdin=subprocess.PIPE if stdio else subprocess.DEVNULL,
                                         stdout=subprocess.PIPE if stdio else logf, stderr=logf,
                                         creationflags=flags, start_new_session=not WINDOWS)
            if stdio:
                self.mon = StdioMonitor(self.proc)
            else:
                for _ in range(100):
                    if sock.exists():
                        break
                    time.sleep(0.05)
                self.mon = Monitor(sock)
            self.image, self.phase, self.t0, self.mask, self.lit_since, self.error = image, "booting", time.time(), 0, None, ""
            self.speed, self.vt = None, 0.0
            self.step = "power key"
            self.hmp("qom-set /machine/gpio pin 3.9=1")         # hold POWER 2 s, as on the radio
            threading.Thread(target=self._power_on, args=(self.proc,), daemon=True).start()
            threading.Thread(target=self._grabber, args=(self.proc,), daemon=True).start()

    def _usb(self, c, gap=0.15):
        """One host-side USB step, then a pause of at least GAP emulated seconds (and 0.4 s wall): early in the boot
        the emulated radio runs at a few percent of real time, and steps that came faster than the firmware's USB
        driver could take them left a control transfer open for good (the slow, ~140 s power-on)."""
        self.hmp(f"qom-set /machine/usb0 host {c}")
        self._vsleep(gap)
        return self.hmp("qom-get /machine/usb0 host")

    def _vsleep(self, gap, wall=20):
        t, v0 = time.time(), self._vt_now()
        time.sleep(0.4)
        while v0 is not None and time.time() - t < wall:
            v = self._vt_now()
            if v is None or v - v0 >= gap:
                break
            time.sleep(0.1)

    def _vt_now(self):
        v = self.hmp("qom-get /machine/mtu2 vt-ns").strip()
        return int(v) / 1e9 if v.isdigit() else None

    def _ctl_done(self, limit, wall=400):
        """Wait until the firmware has finished the control transfer (ctsq=0). The limit is in emulated seconds:
        early in the boot the firmware acknowledges SET_CONFIGURATION only after a few emulated seconds, and the
        emulator runs at a few percent of real time then, so a wall-clock limit gave up and sent the next request
        into a transfer that was still open (the slow, ~140 s power-on)."""
        t, v0 = time.time(), self._vt_now()
        while True:
            st = self.hmp("qom-get /machine/usb0 host")
            if re.search(r"ctsq=0", st):
                return True
            v = self._vt_now()
            if time.time() - t > wall or (v is not None and v0 is not None and v - v0 > limit):
                break
            time.sleep(0.3)
        log(f"USB: control transfer not finished after {limit} emulated s ({time.time() - t:.0f} s): {st.strip()[:160]}")
        return False

    def _power_on(self, proc):
        """The radio's power-up as the emulator's own host tools do it (usbhost.py BOOT1): the power key brings the
        firmware to standby; once its USB device is up, a USB host enumerates it, opens the CI-V port and sends
        CI-V 18 01 (power on), which the radio confirms with FB. Times are wall-clock and generous: the emulated
        radio runs at a fraction of real time."""
        try:
            time.sleep(2)
            self.hmp("qom-set /machine/gpio pin 3.9=0")
            self.step = "starting the firmware"
            t = time.time()
            while self.proc is proc and time.time() - t < 1800:
                m = re.search(r":\s*0x([0-9a-fA-F]+)", self.hmp("xp /1xh 0xe8010030"))
                if m and int(m.group(1), 16):
                    break
                time.sleep(1)
            else:
                return
            self.step = "USB link"
            log(f"USB: the firmware's USB driver is up after {time.time() - self.t0:.0f} s")
            for n in range(3):
                if self.proc is not proc:
                    return
                self._usb("attach"); time.sleep(1); self._usb("reset"); time.sleep(1)
                for c in ["setup 80 06 0100 0000 0040", "in 0", "status", "setup 00 05 0007 0000 0000",
                          "setup 80 06 0200 0000 00ff", "in 0", "in 0", "in 0", "status", "setup 00 09 0001 0000 0000"]:
                    self._usb(c); time.sleep(0.6)
                self._ctl_done(3)
                for itf in ("0000", "0002"):
                    self._usb(f"setup 21 20 0000 {itf} 0007"); time.sleep(0.6)
                    self._usb("out 0 00c20100000008"); time.sleep(0.6); self._usb("status"); self._ctl_done(2)
                    self._usb(f"setup 21 22 0003 {itf} 0000"); time.sleep(0.6); self._ctl_done(2)
                self.step = "power on (CI-V 18 01)"
                for _ in range(4):
                    self._usb("out 1 fefea4e01801fd"); time.sleep(3)
                    if "fbfd" in self._usb("in 2"):
                        self.step = "drawing the first screen"
                        log(f"power on confirmed after {time.time() - self.t0:.0f} s")
                        return
                log(f"power on: no answer (try {n + 1})")
            self.step = "the radio did not answer the power-on command"
        except OSError:
            pass

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def stop(self):
        with self.lock:
            p, self.proc = self.proc, None
            if p and p.poll() is None:
                try:
                    self.mon.cmd("quit")
                except OSError:
                    pass
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(5)
            if self.mon:
                self.mon.close()
            self.mon, self.phase = None, "off"

    def hmp(self, c):
        if not self.running() or not self.mon:
            raise OSError("the radio is off")
        return self.mon.cmd(c)

    def key(self, name, down):
        k = KEYS.get(name)
        if not k:
            raise ValueError(f"no key {name!r}")
        if "sub" in k:
            self.mask = (self.mask | (1 << k["sub"])) if down else (self.mask & ~(1 << k["sub"]))
            self.hmp(f"qom-set /machine/scif3 keys705 {self.mask}")
        elif "adc" in k:
            ch, v = k["adc"]
            self.hmp(f"qom-set /machine/adc an{ch} {v if down else 1023}")
        else:
            self.hmp(f"qom-set /machine/gpio pin {k['pin']}={1 if down else 0}")

    def encoder(self, enc, steps):
        if enc not in (0, 1, 2) or not -64 <= steps <= 64:
            raise ValueError("encoder 0..2, steps -64..64")
        self.hmp(f"qom-set /machine/gpio enc {enc},{steps}")

    def dial(self, counts):
        if not -4096 <= counts <= 4096:
            raise ValueError("counts -4096..4096")
        cur = self.hmp("qom-get /machine/mtu2 dial").strip()
        cur = int(cur, 0) if re.fullmatch(r"-?(0x[0-9a-fA-F]+|\d+)", cur) else 0
        self.hmp(f"qom-set /machine/mtu2 dial {(cur + counts) & 0xffffffff}")

    def touch(self, x, y):
        if x is None:
            self.hmp("qom-set /machine/gpio touch up")
            return
        x, y = int(x), int(y)
        if not (0 <= x < 480 and 0 <= y < 272):
            raise ValueError("touch inside 480 x 272")
        self.hmp(f"qom-set /machine/gpio touch {x},{y}")

    def _grabber(self, proc):
        """The screen, 4 times a second, by HMP screendump (PPM) into the run folder."""
        ppm = self.data / "run" / "screen.ppm"
        last_vt = None
        while self.proc is proc and proc.poll() is None:
            t = time.time()
            try:
                if last_vt is None or t - last_vt[1] >= 5:        # speed = virtual time / wall time, over 5 s
                    v = self.hmp("qom-get /machine/mtu2 vt-ns").strip()
                    if v.isdigit():
                        self.vt = int(v) / 1e9
                        if last_vt:
                            self.speed = round((int(v) - last_vt[0]) / 1e9 / (t - last_vt[1]), 3)
                        last_vt = (int(v), t)
                self.hmp(f"screendump {ppm}")
                raw = ppm.read_bytes()
                parts = raw.split(b"\n", 3)
                w, h = (int(v) for v in parts[1].split())
                rgb = parts[3][:w * h * 3]
                if self.frame is None or rgb != self.frame[2]:
                    with self.frame_cond:
                        self.seq += 1
                        self.frame = (w, h, rgb)
                        self.frame_cond.notify_all()
                    lit = sum(1 for i in range(0, len(rgb), 3 * 17) if rgb[i] | rgb[i + 1] | rgb[i + 2] > 40)
                    if self.phase == "booting" and lit > 500 and self.lit_since is None:   # main screen: ~840 of 7,680
                        self.lit_since = time.time()
                if self.phase == "booting" and self.lit_since and time.time() - self.lit_since > 10:
                    self.phase = "on"
            except (OSError, ValueError, IndexError):
                pass
            period = 0.25 if self.lit_since else 1.0            # 4 frames a second once the screen shows something
            time.sleep(max(0.05, period - (time.time() - t)))
        if self.proc is proc:
            self.phase, self.error = "off", "the emulator stopped (see run/qemu.log in the data folder)"

    def state(self):
        speed = self.speed if self.running() else None
        return {"phase": self.phase if self.running() or self.phase == "off" else "off", "image": self.image,
                "images": self.images(), "seq": self.seq, "error": self.error, "version": VERSION,
                "platform": sys.platform, "radio": "ic705", "step": self.step if self.running() else "", "elapsed": round(time.time() - self.t0, 1) if self.running() else 0,
                "speed": speed, "vt": round(self.vt, 1) if self.running() else 0}


# ------------------------------------------------------------------ presence (--idle-exit)
class Presence:
    def __init__(self):
        self.lock, self.open, self.since, self.seen = threading.Lock(), 0, time.time(), False

    def enter(self):
        with self.lock:
            self.open += 1
            self.seen = True

    def leave(self):
        with self.lock:
            self.open -= 1
            self.since = time.time()

    def watch(self, radio, grace):
        while True:
            time.sleep(1)
            with self.lock:
                idle = self.open == 0 and time.time() - self.since > (grace if self.seen else 120)
            if idle:
                log(f"no page open for {grace} s: stopping")
                radio.stop()
                os._exit(0)


# ------------------------------------------------------------------ HTTP
TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8", ".css": "text/css; charset=utf-8",
         ".svg": "image/svg+xml", ".json": "application/json", ".png": "image/png", ".ico": "image/x-icon"}
CSP = ("default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; script-src 'self'; "
       "connect-src 'self'; frame-ancestors 'none'")


def make_handler(radio, presence):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *a):
            pass

        def _send(self, code, body=b"", ctype="application/json", headers=None):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Security-Policy", CSP)
            self.send_header("X-Content-Type-Options", "nosniff")
            for k, v in (headers or {}).items():
                self.send_header(k, v)
            self.end_headers()
            if body:
                self.wfile.write(body)

        def _json(self, obj, code=200):
            self._send(code, json.dumps(obj).encode())

        def _host_ok(self):
            # only our own page: refuse requests made by other sites (DNS rebinding, cross-site POSTs)
            host = (self.headers.get("Host") or "").split(":")[0]
            origin = self.headers.get("Origin")
            if host not in ("127.0.0.1", "localhost"):
                return False
            return origin is None or re.match(r"^http://(127\.0\.0\.1|localhost)(:\d+)?$", origin) is not None

        def do_GET(self):
            if not self._host_ok():
                return self._send(403, b"forbidden", "text/plain")
            u = urllib.parse.urlparse(self.path)
            p = u.path
            if p == "/api/state":
                return self._json(radio.state())
            if p == "/api/frame":
                since = int((urllib.parse.parse_qs(u.query).get("since") or ["-1"])[0])
                with radio.frame_cond:
                    if radio.seq <= since:
                        radio.frame_cond.wait(1.0)
                    f, seq = radio.frame, radio.seq
                if f is None or seq <= since:
                    return self._send(204)
                w, h, rgb = f
                return self._send(200, rgb, "application/octet-stream",
                                  {"X-Seq": str(seq), "X-Width": str(w), "X-Height": str(h)})
            if p == "/api/presence":
                presence.enter()
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    while True:
                        self.wfile.write(b": keepalive\n\n")
                        self.wfile.flush()
                        time.sleep(10)
                except OSError:
                    pass
                finally:
                    presence.leave()
                return
            if p == "/":
                p = "/static/index.html"
            for prefix, root in (("/static/", HERE / "static"), ("/art/", HERE / "art")):
                if p.startswith(prefix):
                    full = (root / urllib.parse.unquote(p[len(prefix):])).resolve()
                    if root.resolve() in full.parents and full.is_file():
                        return self._send(200, full.read_bytes(), TYPES.get(full.suffix, "application/octet-stream"))
            self._send(404, b"not found", "text/plain")

        def do_POST(self):
            if not self._host_ok():
                return self._send(403, b"forbidden", "text/plain")
            u = urllib.parse.urlparse(self.path)
            n = int(self.headers.get("Content-Length") or 0)
            if u.path == "/api/import":
                if not 0 < n <= 64 << 20:
                    return self._json({"error": "the file must be an IC-705 update file (about 10 MB)"}, 400)
                raw = self.rfile.read(n)
                name = (urllib.parse.parse_qs(u.query).get("name") or ["firmware.dat"])[0]
                try:
                    image, version = radio.import_file(name, raw)
                except ic705_flash.Refused as x:
                    return self._json({"error": f"Not imported: {x}."}, 400)
                return self._json({**radio.state(), "ok": True, "image": image, "version": version})
            if n > 4096:
                return self._json({"error": "too large"}, 413)
            try:
                q = json.loads(self.rfile.read(n) or b"{}")
            except ValueError:
                return self._json({"error": "bad JSON"}, 400)
            try:
                if u.path == "/api/start":
                    radio.start(str(q.get("image") or radio.image or (radio.images() or [""])[0]))
                elif u.path == "/api/stop":
                    radio.stop()
                elif u.path == "/api/key":
                    radio.key(str(q.get("key")), bool(q.get("down")))
                elif u.path == "/api/encoder":
                    radio.encoder(int(q.get("enc", -1)), int(q.get("steps", 0)))
                elif u.path == "/api/dial":
                    radio.dial(int(q.get("counts", 0)))
                elif u.path == "/api/touch":
                    radio.touch(None if q.get("up") else q.get("x"), q.get("y"))
                elif u.path == "/api/delete":
                    img = str(q.get("image") or "")
                    if not NAME_OK.match(img):
                        raise ValueError("no such image")
                    if radio.image == img:
                        radio.stop()
                    shutil.rmtree(radio.data / "images" / img, ignore_errors=True)
                elif u.path == "/api/reset":                    # factory settings: blank EEPROM
                    img = str(q.get("image") or radio.image or "")
                    if not NAME_OK.match(img) or not (radio.data / "images" / img).exists():
                        raise ValueError("no such image")
                    if radio.image == img:
                        radio.stop()
                    ic705_flash.blank_eeprom(str(radio.data / "images" / img), force=True)
                else:
                    return self._json({"error": "no such endpoint"}, 404)
            except (ValueError, TypeError) as x:
                return self._json({**radio.state(), "error": str(x)}, 400)
            except OSError as x:
                return self._json({**radio.state(), "error": str(x)}, 409)
            self._json(radio.state())

    return H


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = not WINDOWS


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=6705)
    ap.add_argument("--qemu", default=os.environ.get("QEMU") or default_qemu())
    ap.add_argument("--data")
    ap.add_argument("--monitor", choices=("unix", "stdio"), default="stdio" if WINDOWS else "unix")
    ap.add_argument("--icount-shift", type=int, choices=(1, 2), default=int(os.environ.get("IC705_ICOUNT_SHIFT", SHIFT_DEFAULT)),
                    help="emulated CPU speed: 2 = 4 ns per instruction (250 MIPS, the default: twice as fast to the first "
                         "screen), 1 = 2 ns (500 MIPS)")
    ap.add_argument("--idle-exit", type=float, default=0, help="stop when no page has been open for SECS")
    ap.add_argument("--start", help="start this image at once")
    ap.add_argument("--open", action="store_true", help="open the page in the browser")
    a = ap.parse_args(argv)
    data = data_dir(a.data).resolve()
    if os.sep in a.qemu or "/" in a.qemu:                     # QEMU runs in the run folder: no relative path
        a.qemu = os.path.abspath(a.qemu)
    (data / "images").mkdir(parents=True, exist_ok=True)
    KillOnClose()
    radio, presence = Radio(a.qemu, data, a.monitor, a.icount_shift), Presence()
    srv = Server(("127.0.0.1", a.port), make_handler(radio, presence))
    if a.idle_exit:
        threading.Thread(target=presence.watch, args=(radio, a.idle_exit), daemon=True).start()
    if a.start:
        radio.start(a.start)
    url = f"http://127.0.0.1:{a.port}/"
    log(f"IC-705 emulator panel {VERSION} on {url} (data: {data})")
    if a.open:
        import webbrowser
        webbrowser.open(url)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        radio.stop()


if __name__ == "__main__":
    sys.exit(main())
