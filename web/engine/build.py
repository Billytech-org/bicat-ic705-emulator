#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the IC-705 web engine: web/engine/dist/ic705-worker.js (one file: worker + inlined wasm) and
dist/ic705-test.html (a plain offline test page with the worker and the importer inline).
Needs zig 0.13.0 (pip install ziglang==0.13.0): newer zig may not run on old kernels."""
import base64, hashlib, os, pathlib, subprocess, sys
HERE = pathlib.Path(__file__).resolve().parent
WEB = HERE.parent
M = WEB.parent / 'qemu-machine' / 'src'
OUT = HERE / 'dist'
OBJ = OUT / 'obj'
CC = [sys.executable, '-m', 'ziglang', 'cc', '-target', 'wasm32-wasi']
OPT = os.environ.get('IC705_WASM_OPT', '-O2')
# no debug info and no build paths in the published wasm (-g0, prefix maps, stripped at link)
CFLAGS = [OPT, '-g0', f'-ffile-prefix-map={WEB.parent}=.', '-std=gnu11', '-DTHD7X_LITE', '-D_WASI_EMULATED_SIGNAL', '-Wno-format', f'-I{WEB}/shim/include', f'-I{M}']
srcs = [WEB / 'lite' / 'engine.c', WEB / 'core' / 'armv7.c', *sorted((WEB / 'shim').glob('*.c')), *sorted(M.glob('*.c'))]
OBJ.mkdir(parents=True, exist_ok=True)
deps = max(h.stat().st_mtime for d, pat in ((WEB / 'shim', '**/*.h'), (WEB / 'core', '*.h'), (WEB / 'lite', '*.h'),
                                            (M, '*.h')) for h in d.glob(pat))
objs = []
for s in srcs:
    o = OBJ / (s.stem + '.o')
    if not o.exists() or o.stat().st_mtime < max(s.stat().st_mtime, deps):
        subprocess.run(CC + CFLAGS + ['-c', str(s), '-o', str(o)], check=True)
    objs.append(str(o))
wasm = OUT / 'ic705-engine.wasm'
subprocess.run(CC + ['-O2', '-g0', '-s', '-mexec-model=reactor', *objs, '-o', str(wasm), '-lm'], check=True)
b64 = base64.b64encode(wasm.read_bytes()).decode()
worker = '(function ic705Worker() {\n' + (HERE / 'worker.js').read_text().replace('/*WASM*/', b64) + '\n})();\n'
(OUT / 'ic705-worker.js').write_text(worker)
imp = (WEB / 'importer' / 'ic705_import.js').read_text()
assert '</script' not in worker.lower() and '</script' not in imp.lower()
page = (HERE / 'test.html').read_text().replace('/*WORKER*/', worker).replace('/*IMPORTER*/', imp)
(OUT / 'ic705-test.html').write_text(page)
print(f'ic705-engine.wasm {wasm.stat().st_size // 1024} KB, ic705-worker.js {len(worker) // 1024} KB, '
      f'sha256 {hashlib.sha256(worker.encode()).hexdigest()[:16]}')
