#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""IC-705 virtual front panel server (runs in WSL next to the emulator).

Serves, on 127.0.0.1:6080 only:
  /            -> panel.html (faceplate + live screen)
  /novnc/...   -> the noVNC client (~/ic705-emu/novnc), used by the panel for the screen
  POST /cmd    -> body = one or more usbhost commands (';' separated), appended to
                  ~/ic705-emu/live_cmd.txt, which usbhost.py's 'listen' executes live
  GET /status  -> JSON: emulator running?, last log lines
  /bench.html  -> the test bench (per-app RX stimulus / TX capture), API /bench/* in bench/bench_api.py
The emulator itself (usbhost.py + QEMU, VNC websocket on 5700) is started by ic705-live.sh.
"""
import http.server, json, mimetypes, os, subprocess, socketserver, sys, traceback, urllib.parse
sys.path.insert(0, os.path.expanduser("~/ic705-emu/bench"))
try:
    import bench_api
except Exception:                       # bench files missing: the faceplate still works
    bench_api = None

E = os.path.expanduser("~/ic705-emu")
PANEL = os.path.join(E, "panel")
NOVNC = os.path.join(E, "novnc")
LIVE = os.path.join(E, "live_cmd.txt")
LOG = os.path.join(E, "live.log")
ALLOWED = ("key", "keys", "keyadc", "adc", "enc", "dial", "dialrel", "touch", "untouch", "tap",
           "pin", "smeter", "smcal", "out", "in", "wait", "shot", "x")


class H(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def translate_path(self, path):
        path = path.split("?", 1)[0].split("#", 1)[0]
        if path.startswith("/novnc/"):
            root, rel = NOVNC, path[len("/novnc/"):]
        else:
            root, rel = PANEL, path.lstrip("/") or "panel.html"
        full = os.path.realpath(os.path.join(root, rel))
        return full if full.startswith(os.path.realpath(root)) else os.path.join(root, "404")

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def _json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code); self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)

    def _bench(self, table, q):
        if bench_api is None:
            return self._json({"error": "bench not installed"}, 503)
        u = urllib.parse.urlparse(self.path)
        if u.path == "/bench/file":
            p = bench_api.file_path(urllib.parse.parse_qs(u.query).get("p", [""])[0])
            if not p:
                return self.send_error(404)
            data = open(p, "rb").read()
            self.send_response(200)
            self.send_header("Content-Type", mimetypes.guess_type(p)[0] or "application/octet-stream")
            self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)
            return
        fn = getattr(bench_api, table).get(u.path)
        if not fn:
            return self._json({"error": "no such endpoint"}, 404)
        try:
            self._json(fn(q))
        except Exception as e:
            self._json({"error": f"{type(e).__name__}: {e}", "trace": traceback.format_exc()[-800:]}, 500)

    def do_GET(self):
        if self.path.startswith("/bench/"):
            return self._bench("GET", {})
        if self.path.startswith("/status"):
            running = subprocess.run(["pgrep", "-f", "usbhost.py"], capture_output=True).returncode == 0
            tail, booted = [], False
            try:
                txt = open(LOG, errors="replace").read()
                tail, booted = txt.splitlines()[-6:], "smeter ->" in txt
            except OSError:
                pass
            body = json.dumps({"running": running, "booted": booted, "log": tail}).encode()
            self.send_response(200); self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
            return
        super().do_GET()

    def do_POST(self):
        if self.path.startswith("/bench/"):
            n = int(self.headers.get("Content-Length", "0") or 0)
            try:
                q = json.loads(self.rfile.read(min(n, 1 << 20)) or b"{}")
            except ValueError:
                return self._json({"error": "bad JSON"}, 400)
            return self._bench("POST", q)
        if self.path != "/cmd":
            self.send_error(404); return
        n = int(self.headers.get("Content-Length", "0") or 0)
        text = self.rfile.read(min(n, 4096)).decode("utf-8", "replace")
        cmds = [c.strip() for c in text.replace("\n", ";").split(";") if c.strip()]
        bad = [c for c in cmds if c.split()[0] not in ALLOWED]
        if bad:
            self.send_error(400, f"not allowed: {bad[0][:40]}"); return
        with open(LIVE, "a") as f:
            f.write(";".join(cmds) + "\n")
        self.send_response(204); self.end_headers()


class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 6080
    S(("127.0.0.1", port), H).serve_forever()
