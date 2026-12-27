#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Chromium test of the IC-705 web engine test page (web/engine/dist/ic705-test.html, file://):
import the user's own update file in the page, boot, wait for the main screen, press MENU and EXIT, touch, dial.
    page_test.py UPDATE.dat OUTDIR [--boot SECONDS] [--chromium PATH]
Writes OUTDIR/result.json and screenshots (they show the radio's screen: keep them local, never in a repo)."""
import argparse, json, pathlib, sys, time
from playwright.sync_api import sync_playwright

HERE = pathlib.Path(__file__).resolve().parent
PAGE = HERE.parent.parent / 'engine' / 'dist' / 'ic705-test.html'


def lit(page):
    return page.evaluate("""() => { const c = document.getElementById('lcd').getContext('2d').getImageData(0, 0, 480, 272).data;
        let n = 0; for (let i = 0; i < c.length; i += 4) if (c[i] + c[i+1] + c[i+2] > 120) n++; return n; }""")


def pixels(page):
    return page.evaluate("() => Array.from(document.getElementById('lcd').getContext('2d').getImageData(0, 0, 480, 272).data.filter((_, i) => i % 4 === 1))")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('update'); ap.add_argument('out')
    ap.add_argument('--boot', type=float, default=300)
    ap.add_argument('--chromium', default='/usr/bin/chromium')
    ap.add_argument('--reload', action='store_true', help='then boot again with the saved settings')
    a = ap.parse_args()
    out = pathlib.Path(a.out); out.mkdir(parents=True, exist_ok=True)
    res = {'checks': {}}
    ok = lambda k, v, info=None: (res['checks'].__setitem__(k, {'ok': bool(v), 'info': info}), print(('PASS ' if v else 'FAIL ') + k, info or '', flush=True))
    with sync_playwright() as p:
        b = p.chromium.launch(executable_path=a.chromium, args=['--no-sandbox'])
        page = b.new_page()
        reqs = []
        page.on('request', lambda r: reqs.append(r.url) if not r.url.startswith(('file:', 'blob:', 'data:')) else None)
        page.goto(PAGE.as_uri())
        t0 = time.time()
        page.set_input_files('#file', a.update)
        while time.time() - t0 < 120 and not page.evaluate('window.engineLog.some(e => e.t === "ready" || e.t === "error")'):
            time.sleep(0.5)
        ok('import+ready', page.evaluate('window.engineLog.some(e => e.t === "ready")'), page.evaluate('window.importResult'))
        res['ready_s'] = round(time.time() - t0, 1)
        lit_at, power_at, best = None, None, 0
        while time.time() - t0 < a.boot:
            time.sleep(2)
            st = page.evaluate('window.engineStat') or {}
            if power_at is None and st.get('power') == 1:
                power_at = time.time() - t0
            n = lit(page)
            best = max(best, n)
            if n > 8000 and lit_at is None:
                lit_at = time.time() - t0
                time.sleep(4)
                break
        st = page.evaluate('window.engineStat') or {}
        res['stat'] = st
        ok('power-on (CI-V 18 01 answered)', power_at is not None, f'{power_at and round(power_at)} s wall')
        ok('main screen (>8000 lit px)', lit_at is not None, f'{lit_at and round(lit_at)} s wall, max lit {best}, vtime {st.get("vtime")}')
        page.screenshot(path=str(out / 'main.png'))
        if lit_at:
            before = pixels(page)
            page.evaluate('engine.postMessage({t:"key", k:"MENU", down:true})'); time.sleep(0.3)
            page.evaluate('engine.postMessage({t:"key", k:"MENU", down:false})'); time.sleep(5)
            after = pixels(page)
            ch = sum(1 for x, y in zip(before, after) if abs(x - y) > 40)
            ok('MENU changes the screen', ch > 2000, f'{ch} px')
            page.screenshot(path=str(out / 'menu.png'))
            page.evaluate('engine.postMessage({t:"key", k:"EXIT", down:true})'); time.sleep(0.3)
            page.evaluate('engine.postMessage({t:"key", k:"EXIT", down:false})'); time.sleep(5)
            back = pixels(page)
            ch2 = sum(1 for x, y in zip(before, back) if abs(x - y) > 40)
            ok('EXIT returns', ch2 < ch, f'{ch2} px differ from the main screen')
            before = back
            page.evaluate('engine.postMessage({t:"encoder", steps: 5})'); time.sleep(4)
            after = pixels(page)
            ch3 = sum(1 for x, y in zip(before, after) if abs(x - y) > 40)
            ok('main dial changes the frequency', ch3 > 50, f'{ch3} px')
            page.screenshot(path=str(out / 'dial.png'))
            page.evaluate('engine.postMessage({t:"save"})'); time.sleep(1)
            n = page.evaluate('(() => { const s = window.engineLog.filter(e => e.t === "saved").pop(); if (!s) return -1; let n = 0; for (const b of new Uint8Array(s.settings)) if (b !== 255) n++; return n; })()')
            ok('save hands over the settings EEPROM (written bytes)', n > 0, f'{n} of 262144 bytes not blank')
        res['stat_end'] = page.evaluate('window.engineStat')
        if lit_at and a.reload:
            # boot again with the saved settings EEPROM (as the page does from IndexedDB)
            page.evaluate('window.engineLog.length = 0; window.engineStat = null; window.restart()')
            # the main screen = more than 8000 lit pixels in three samples in a row (a boot with settings shows a
            # bright opening screen first, then the opening message)
            t1 = time.time(); lit2 = None; run = 0
            while time.time() - t1 < a.boot:
                time.sleep(2)
                run = run + 1 if lit(page) > 8000 else 0
                if run == 3:
                    lit2 = time.time() - t1 - 4; break
            st2 = page.evaluate('window.engineStat') or {}
            ok('boots again with the saved settings', lit2 is not None, f'main screen {lit2 and round(lit2)} s wall, vtime {st2.get("vtime")}')
            page.screenshot(path=str(out / 'reload.png'))
            res['stat_reload'] = st2
        res['log'] = [e for e in page.evaluate('window.engineLog') if e.get('t') != 'frame'][:50]
        ok('no network requests', not reqs, reqs[:5])
        b.close()
    res['all_pass'] = all(c['ok'] for c in res['checks'].values())
    (out / 'result.json').write_text(json.dumps(res, indent=1))
    print('ALL PASS' if res['all_pass'] else 'SOME FAILED', flush=True)
    return 0 if res['all_pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
