#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the IC-705 web emulator page: web/page/dist/ic705-emulator.html, one offline file.
It is the desktop panel (host/panel/static: index.html, panel.css, panel.js; art from host/panel/art/faces) with
web/page/shim.js answering the panel's /api and /art calls inside the page, the engine worker
(web/engine/dist/ic705-worker.js, GPL-2.0-or-later, built by web/engine/build.py) and the importer inline.
Usage: python3 web/page/build_page.py [--no-engine]   (--no-engine: use the worker already built)"""
import hashlib, json, pathlib, subprocess, sys
HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
PANEL = ROOT / 'host' / 'panel'
if '--no-engine' not in sys.argv:
    subprocess.run([sys.executable, str(ROOT / 'web' / 'engine' / 'build.py')], check=True)
worker = (ROOT / 'web' / 'engine' / 'dist' / 'ic705-worker.js').read_text()
imp = (ROOT / 'web' / 'importer' / 'ic705_import.js').read_text()
shim = (HERE / 'shim.js').read_text()
css = (PANEL / 'static' / 'panel.css').read_text()
js = (PANEL / 'static' / 'panel.js').read_text()
art = {f'faces/{p.name}': p.read_text() for p in sorted((PANEL / 'art' / 'faces').glob('*')) if p.suffix in ('.json', '.svg')}
art_json = json.dumps(art, ensure_ascii=False).replace('</', '<\\/')
for name, s in (('worker', worker), ('importer', imp), ('shim', shim), ('panel.js', js), ('panel.css', css)):
    assert '</script' not in s.lower() and '</style' not in s.lower(), name
html = (PANEL / 'static' / 'index.html').read_text()

def sub(old, new):
    global html
    assert html.count(old) == 1, old
    html = html.replace(old, new)

CSP = ("default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; worker-src blob:; "
       "style-src 'unsafe-inline'; img-src data: blob:; connect-src 'none'; base-uri 'none'; form-action 'none'")
sub('<meta charset="utf-8">', f'<meta charset="utf-8">\n<meta http-equiv="Content-Security-Policy" content="{CSP}">')
sub('<link rel="stylesheet" href="/static/panel.css">', f'<style>\n{css}\n</style>')
sub('decoded into a flash image in your data folder, and\n      the radio starts from it with factory settings.',
    'decoded into a flash image that stays in this browser\n      (its own storage on this computer), and the radio starts from it with factory settings. Nothing is uploaded.')
sub('This\n      program contains nothing from Icom and never downloads anything.',
    'This\n      page contains nothing from Icom and never downloads anything.')
sub('The first start takes several minutes: the emulated radio runs\n      slower than the real one.',
    'The first screen comes after about a minute and a half; in the browser the radio runs at about a third of real\n      speed and makes no sound yet.')
sub('<script src="/static/panel.js"></script>',
    '<script type="application/json" id="art-json">' + art_json + '</script>\n'
    '<script type="text/plain" id="worker-src">' + worker + '</script>\n'
    '<script>\n' + imp + '\n</script>\n<script>\n' + shim + '\n</script>\n<script>\n' + js + '\n</script>')
sub('hold for a long press. Not affiliated with Icom.\n</footer>',
    'hold for a long press. Not affiliated with Icom.<br>\n  Everything runs in this page; your update file, the image made from it and the radio\'s settings stay in this\n'
    '  browser. Engine GPL-2.0-or-later, page MIT; source code and licences:\n'
    '  <a style="color:inherit" href="https://github.com/Billytech-org/bicat-ic705-emulator">github.com/Billytech-org/bicat-ic705-emulator</a>.\n</footer>')
out = HERE / 'dist' / 'ic705-emulator.html'
out.parent.mkdir(exist_ok=True)
out.write_text(html)
print(f'{out.name} {len(html.encode()) // 1024} KB sha256 {hashlib.sha256(html.encode()).hexdigest()}')
