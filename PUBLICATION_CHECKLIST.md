<!-- SPDX-License-Identifier: MIT -->
# Publication checklist

Checked before this repository was made public (2026-12-23).

- [x] E1. Every file has a recorded origin and licence (provenance inventory; the manifest lists each file with its
  SHA-256, class, licence and reason).
- [x] E2. Nothing of Icom's: no firmware, no flash, ROM or EEPROM image, no picture of the radio's screens, no
  decompiled code or disassembly listing. The flash and EEPROM builder (`host/tools/ic705_flash.py`) is our own and
  contains no Icom bytes or strings; its tests use synthetic files. Left out:

- backup: 1 files (a session backup, not a source)
- binary: 1 files (not text: nothing binary ships)
- decompiled: 136 files (Ghidra pseudo-C of the Icom firmware)
- disassembly: 2 files (a listing of the Icom firmware's instructions)
- icom-material: 2 files (made by or taken from the Icom firmware)
- left out after review: 200 files (each with its reason in the manifest)
- screenshot: 69 files (pictures of the radio's screens)

- [x] E3. Compared with the other public IC-705 emulators (va3bpf/ic-705-emu, nemanjan00/ic-705,
  JJ1BBY/ic705-emulator): no shared files; no file shares 30 % or more of its significant lines with them.
- [x] E4. Licences: MIT (ours and jeskko's), GPL-2.0-or-later for the QEMU patches; SPDX lines in every file whose
  format has comments; no QEMU source, no binary.
- [x] E5. No local paths, host names, accounts or private addresses; one commit, neutral author.
- [x] E6. Scan:

    publish_scan: clean (blobs 143, bytes 1231171, commits 1, files 143, text 143; 0 to review)

- [x] E7. A fresh clone builds QEMU v11.1.1 with the machine and boots:

    `git clone` of this repository, then `qemu-machine/setup.sh` on Debian 12 (GCC 12) with the usual QEMU build tools: QEMU v11.1.1 cloned and built (2m35.432s on 16 cores); `qemu-system-arm -M help` lists `rz-a1h`. That binary, with a flash image and blank settings EEPROM made by `host/tools/ic705_flash.py` from Icom's 705E141.dat and B-ICAT in slot B, booted with random RAM to the main screen (481 s), ran two apps, zero faults.

- [x] E8. Secret scanning and push protection are on for the repository.
