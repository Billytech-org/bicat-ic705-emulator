#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Chromium test of the IC-705 web page with the drawn panel (web/page/dist/ic705-emulator.html, file://):
import the user's own update file through the page's Import box, wait for the main screen, press MENU and EXIT on
the drawn face, turn the main dial, switch a theme, Stop (settings into IndexedDB), reload, Start again from the
stored image. Counts network requests and page errors.
    face_page_test.py UPDATE.dat OUTDIR [--boot SECONDS]
Screenshots show the radio's screen: keep them local, never in a repo."""
import argparse, json, pathlib, time
from playwright.sync_api import sync_playwright
PAGE = pathlib.Path(__file__).resolve().parent.parent.parent / 'page' / 'dist' / 'ic705-emulator.html'
LIT = """() => { const c = document.getElementById('lcd').getContext('2d').getImageData(0, 0, 480, 272).data;
  let n = 0; for (let i = 0; i < c.length; i += 4) if (c[i] + c[i+1] + c[i+2] > 120) n++; return n; }"""
PIX = "() => Array.from(document.getElementById('lcd').getContext('2d').getImageData(0, 0, 480, 272).data.filter((_, i) => i % 4 === 1))"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('update'); ap.add_argument('out'); ap.add_argument('--boot', type=float, default=300)
    ap.add_argument('--page', default=str(PAGE))
    a = ap.parse_args()
    out = pathlib.Path(a.out); out.mkdir(parents=True, exist_ok=True)
    res, reqs, errs = {}, [], []
    def ok(k, v, info=''):
        res[k] = {'ok': bool(v), 'info': info}; print(('PASS ' if v else 'FAIL ') + k, info, flush=True)
    def diff(p, q): return sum(1 for x, y in zip(p, q) if abs(x - y) > 40)
    with sync_playwright() as p:
        b = p.chromium.launch(executable_path='/usr/bin/chromium', args=['--no-sandbox'])
        ctx = b.new_context(viewport={'width': 1400, 'height': 900})
        page = ctx.new_page()
        page.on('request', lambda r: reqs.append(r.url) if not r.url.startswith(('file:', 'blob:', 'data:')) else None)
        page.on('pageerror', lambda e: errs.append(str(e)))
        page.on('console', lambda m: errs.append('console ' + m.text) if m.type == 'error' else None)
        url = pathlib.Path(a.page).resolve().as_uri()
        page.goto(url)
        page.wait_for_selector('.skin[data-art="loaded"]', timeout=20000)
        ok('face drawn', page.locator('button.key').count() >= 14, f"{page.locator('button.key').count()} keys, {page.locator('.turn').count()} knobs")
        ok('import box open', page.is_visible('#import'))
        t0 = time.time()
        page.set_input_files('#import-file', a.update)
        page.click('#import-go')
        lit_at = None
        while time.time() - t0 < a.boot:
            time.sleep(2)
            if page.evaluate(LIT) > 8000:
                lit_at = time.time() - t0; time.sleep(6); break
        ok('main screen', lit_at, f'{lit_at and round(lit_at)} s after Import; status "{page.inner_text("#status")}"')
        page.screenshot(path=str(out / 'main.png'))
        st = page.evaluate('window.ic705web.state()')
        res['state'] = st
        base = page.evaluate(PIX)
        page.click('button.key[data-key="MENU"]'); time.sleep(8)
        m = page.evaluate(PIX); ok('MENU changes the screen', diff(base, m) > 2000, diff(base, m))
        page.screenshot(path=str(out / 'menu.png'))
        page.click('button.key[data-key="EXIT"]'); time.sleep(8)
        e = page.evaluate(PIX); ok('EXIT changes it back', diff(m, e) > 2000, f'{diff(m, e)} px changed; {diff(base, e)} from the main screen')
        d = page.locator('.turn.dial').first; bb = d.bounding_box()
        page.mouse.move(bb['x'] + bb['width'] / 2, bb['y'] + bb['height'] / 2)
        for _ in range(6): page.mouse.wheel(0, -120); time.sleep(0.3)
        time.sleep(8)
        g = page.evaluate(PIX); ok('main dial changes the screen', diff(e, g) > 50, diff(e, g))
        page.select_option('#theme', 'night'); time.sleep(1)
        ok('theme night', page.evaluate('document.body.dataset.theme') == 'night')
        page.screenshot(path=str(out / 'night.png'))
        page.select_option('#theme', 'radio'); time.sleep(1)
        page.click('#run'); time.sleep(5)                         # Stop: settings into IndexedDB
        ok('stopped', page.inner_text('#status').startswith('off'), page.inner_text('#status'))
        n = page.evaluate("""async () => new Promise(ok => { const r = indexedDB.open('ic705-emulator', 1); r.onsuccess = () => {
            const t = r.result.transaction('settings').objectStore('settings').getAll(); t.onsuccess = () => ok(t.result.map(x => x.byteLength)); }; })""")
        ok('settings stored', n and n[0] == 262144, n)
        page.reload(); page.wait_for_selector('.skin[data-art="loaded"]', timeout=20000); time.sleep(2)
        opts = page.eval_on_selector_all('#image option', 'o => o.map(x => x.value)')
        ok('image kept after reload', any(opts), opts)
        t1 = time.time(); page.click('#run'); lit2 = None
        while time.time() - t1 < a.boot:
            time.sleep(2)
            if page.evaluate(LIT) > 8000: lit2 = time.time() - t1; time.sleep(4); break
        ok('main screen after reload, from storage', lit2, f'{lit2 and round(lit2)} s')
        res['speed'] = page.evaluate('window.ic705web.state()').get('speed')
        page.screenshot(path=str(out / 'reload.png'))
        b.close()
    ok('no network requests', not reqs, reqs[:5])
    ok('no page errors', not errs, errs[:5])
    res['all'] = all(v['ok'] for k, v in res.items() if isinstance(v, dict) and 'ok' in v)
    print('ALL PASS' if res['all'] else 'SOME FAILED', 'speed', res.get('speed'))
    (out / 'result.json').write_text(json.dumps(res, indent=1, default=str))


if __name__ == '__main__':
    main()
