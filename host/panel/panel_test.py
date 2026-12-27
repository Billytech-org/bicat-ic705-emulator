#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end test of the front panel in Chromium (Playwright), with your own firmware file.

    python3 host/panel/panel_test.py FIRMWARE.dat OUTDIR [--qemu PATH] [--boot SECS] [--chromium PATH]

Starts panel.py on a free port with a fresh data folder in OUTDIR, then in the page: the import refuses a file that
is not an IC-705 update file, imports FIRMWARE.dat, the radio starts, screen frames arrive, all eight themes load
(the drawing's colours change, its ids are prefixed), keys, knobs, dial and touch reach the radio without an error.
With --boot SECS it also waits up to SECS for the main screen (more than 500 of 7,680 sampled pixels lit) and checks that MENU changes it. Screenshots go to
OUTDIR only (they show Icom's screen: keep them out of the repository). Exit 0 = all checks passed.
"""
import argparse
import json
import os
import socket
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
THEMES = ["radio", "franken", "franken-real", "night", "olive", "sand", "arctic", "hiviz"]


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("firmware")
    ap.add_argument("out")
    ap.add_argument("--qemu")
    ap.add_argument("--boot", type=float, default=0)
    ap.add_argument("--chromium", default="/usr/bin/chromium")
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    port = free_port()
    cmd = [sys.executable, str(HERE / "panel.py"), "--port", str(port), "--data", str(out / "data")]
    if a.qemu:
        cmd += ["--qemu", a.qemu]
    srv = subprocess.Popen(cmd, stderr=open(out / "panel.log", "w"))
    base = f"http://127.0.0.1:{port}"
    fails, t0 = [], time.time()

    def check(ok, what):
        print(("PASS " if ok else "FAIL ") + what, flush=True)
        if not ok:
            fails.append(what)

    def state():
        return json.loads(urllib.request.urlopen(base + "/api/state", timeout=10).read())

    try:
        for _ in range(100):
            try:
                state()
                break
            except OSError:
                time.sleep(0.1)
        from playwright.sync_api import sync_playwright
        with sync_playwright() as p:
            b = p.chromium.launch(executable_path=a.chromium, args=["--no-sandbox"])
            pg = b.new_page(viewport={"width": 1500, "height": 900})
            errors = []
            pg.on("pageerror", lambda e: errors.append(str(e)))
            pg.on("console", lambda m: m.type == "error" and "status of 400" not in m.text and errors.append(m.text))   # 400 = the refusal
            pg.goto(base + "/")
            pg.wait_for_selector(".skin[data-art=loaded]", timeout=15000)
            check(pg.is_visible("#import"), "the import page opens when there is no image")
            check(pg.locator(".key").count() == 14 and pg.locator(".turn").count() == 4, "14 keys and 4 knobs placed")
            check(pg.locator("[id^=art-]").count() > 0 and pg.locator("#knob").count() == 0, "drawing ids are prefixed")
            # refusal
            bad = out / "not-a-firmware.dat"
            bad.write_bytes(os.urandom(4096))
            pg.set_input_files("#import-file", str(bad))
            pg.click("#import-go")
            pg.wait_for_selector("#import-error:not(.hidden)", timeout=10000)
            check("Not imported" in pg.inner_text("#import-error"), "a wrong file is refused with a clear text: "
                  + pg.inner_text("#import-error"))
            pg.click("#import-close")
            # themes
            seen = set()
            for t in THEMES:
                pg.select_option("#theme", t)
                pg.wait_for_timeout(150)
                seen.add(pg.evaluate("getComputedStyle(document.querySelector('.skin')).getPropertyValue('--case')"))
            check(len(seen) == len(THEMES), f"eight themes, eight body colours ({len(seen)})")
            pg.click("#theme-edit")
            check(pg.locator("#theme-colors input[type=color]").count() == 8, "Colours: eight colour pickers")
            pg.select_option("#theme", "radio")
            pg.click("#theme-edit")
            pg.screenshot(path=str(out / "panel-off.png"))
            # import and start
            t1 = time.time()
            pg.click("#import-open")
            pg.set_input_files("#import-file", a.firmware)
            pg.click("#import-go")
            pg.wait_for_function("() => window.ic705 && window.ic705.state().phase !== 'off'", timeout=60000)
            check(True, f"imported and started in {time.time() - t1:.1f} s ({state()['image']})")
            pg.wait_for_function("() => +document.getElementById('lcd').dataset.seq > 0", timeout=60000)
            check(True, "screen frames arrive")
            # every control reaches the radio without an error
            r = []
            for k in json.loads(urllib.request.urlopen(base + "/art/faces/ic705.json").read())["keys"]:
                if k["key"] == "POWER":
                    continue
                r.append(pg.evaluate(f"""async () => {{ const a = await window.ic705.post('/api/key', {{key: {json.dumps(k['key'])}, down: true}});
                                       const b = await window.ic705.post('/api/key', {{key: {json.dumps(k['key'])}, down: false}});
                                       return (a.error || '') + (b.error || ''); }}"""))
            for e in range(3):
                r.append(pg.evaluate(f"async () => (await window.ic705.post('/api/encoder', {{enc: {e}, steps: 1}})).error || ''"))
                r.append(pg.evaluate(f"async () => (await window.ic705.post('/api/encoder', {{enc: {e}, steps: -1}})).error || ''"))
            r.append(pg.evaluate("async () => (await window.ic705.post('/api/dial', {counts: 4})).error || ''"))
            r.append(pg.evaluate("async () => (await window.ic705.post('/api/dial', {counts: -4})).error || ''"))
            check(not any(r), f"keys, knobs and dial accepted ({len(r)} requests) {[x for x in r if x][:3]}")
            box = pg.locator("#lcd").bounding_box()
            pg.mouse.move(box["x"] + box["width"] / 2, box["y"] + box["height"] / 2)
            pg.mouse.down()
            pg.wait_for_timeout(200)
            pg.mouse.up()
            check(True, "touch sent")
            if a.boot:
                lit = pg.wait_for_function("""() => { const c = document.getElementById('lcd'), d = c.getContext('2d')
                    .getImageData(0, 0, c.width, c.height).data; let n = 0;
                    for (let i = 0; i < d.length; i += 4 * 17) if (d[i] + d[i + 1] + d[i + 2] > 120) n++; return n > 500 ? n : 0; }""",
                    timeout=a.boot * 1000, polling=2000)
                tb = time.time() - t1
                check(True, f"lit screen {tb:.0f} s after the import ({lit.json_value()} samples)")
                pg.wait_for_timeout(30000)                     # let the main screen finish drawing
                pg.screenshot(path=str(out / "panel-on.png"))
                pg.evaluate("window._before = (() => { const c = document.getElementById('lcd'); return c.getContext('2d').getImageData(0, 0, c.width, c.height).data.slice(); })()")
                pg.locator('.key[data-key="MENU"]').dispatch_event("pointerdown")
                pg.wait_for_timeout(500)
                pg.locator('.key[data-key="MENU"]').dispatch_event("pointerup")
                try:                                           # the MENU screen: thousands of pixels change
                    n = pg.wait_for_function("""() => { const c = document.getElementById('lcd'), d = c.getContext('2d')
                        .getImageData(0, 0, c.width, c.height).data, a = window._before; let n = 0;
                        for (let i = 0; i < d.length; i += 4) if (Math.abs(d[i] - a[i]) + Math.abs(d[i + 1] - a[i + 1]) > 60) n++;
                        return n > 5000 ? n : 0; }""", timeout=180000, polling=2000).json_value()
                    check(True, f"MENU changes the screen ({n} pixels)")
                except Exception:
                    check(False, "MENU changes the screen")
                pg.wait_for_timeout(5000)
                pg.screenshot(path=str(out / "panel-menu.png"))
            check(not errors, f"no page errors {errors[:3]}")
            pg.evaluate("window.ic705.post('/api/stop')")
            b.close()
    finally:
        srv.terminate()
        srv.wait(10)
    print(f"{'ALL PASS' if not fails else str(len(fails)) + ' FAILED'} in {time.time() - t0:.0f} s")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
