<!-- SPDX-License-Identifier: MIT -->
# B-ICAT IC-705 emulator: licensing notes

Everything in this repository is under the MIT licence in `LICENSE`, except as listed below. Every file whose format
has comments carries an `SPDX-License-Identifier` line that says which licence applies to it.

1. `qemu-machine/patches/*.patch` change QEMU's own source files and are therefore licensed under the GNU General
   Public License, version 2 or (at your option) any later version, like those files
   (`LICENSES/GPL-2.0-or-later.txt`).
2. The device models in `qemu-machine/src/` are built into QEMU. QEMU as a whole is released under the GNU General
   Public License, version 2, so a `qemu-system-arm` that includes them is distributed under QEMU's terms: if you
   distribute such a binary, you must offer its complete corresponding source (QEMU v11.1.1, these patches and
   these files). This repository contains no QEMU source and no binary: `qemu-machine/setup.sh` fetches QEMU
   v11.1.1 from the QEMU project.
3. The machine started from jeskko/ic7300-homebrew @84fb65b (MIT, copyright line in `LICENSE`): the device models, the QEMU patch and the
   tools in `qemu-machine/tools/` are his IC-7300 work, adapted to the IC-705 where they differ. Files that are still
   his, or changed from his, keep his copyright next to ours.
4. `web/` (the browser engine) is licensed under the GNU General Public License, version 2 or (at your
   option) any later version (`LICENSES/GPL-2.0-or-later.txt`): its CPU interpreter grew from the GPL-2.0-or-later ARM
   interpreter of the same owner's TH-D7x web engine, and it is built against the QEMU device API. Exception:
   `web/importer/ic705_import.js` is MIT, like `host/tools/ic705_flash.py` that it ports; `web/page/` (the web page's
   adapter from the desktop panel to the engine, and its builder) and `web/tests/page/face_page_test.py` are MIT, like
   the panel in `host/panel/`. The built page (`ic705-emulator.html`) contains the GPL engine, so whoever passes the
   page on passes the engine's source with it, as for any GPL program. The built engine
   (`ic705-worker.js`, wasm inside) also contains zig 0.13's wasi-libc (Apache-2.0 WITH LLVM-exception, MIT and CC0
   parts) and emscripten's emmalloc allocator (MIT / University of Illinois NCSA).

## What is not here

No Icom firmware, flash image, EEPROM image, screenshot of the radio or code decompiled or disassembled from the
firmware is in this repository. You supply your own copy of Icom's public firmware update file;
`host/tools/ic705_flash.py` makes the emulator's flash image and blank settings EEPROM from it on your computer.
Left out of this publication:

- backup: 1 files (a session backup, not a source)
- binary: 1 files (not text: nothing binary ships)
- decompiled: 136 files (Ghidra pseudo-C of the Icom firmware)
- disassembly: 2 files (a listing of the Icom firmware's instructions)
- icom-material: 2 files (made by or taken from the Icom firmware)
- left out after review: 200 files (each with its reason in the manifest)
- screenshot: 69 files (pictures of the radio's screens)

"IC-705", "IC-7300" and "Icom" are trademarks of Icom Inc. This project is not affiliated with or endorsed by Icom.
