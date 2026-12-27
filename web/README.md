<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# IC-705 web engine (work in progress)

Goal: the `rz-a1h` machine of `qemu-machine/src` running without QEMU, single-threaded, compiled to WebAssembly, so that
it runs in a browser tab (a Web Worker, no SharedArrayBuffer, no network) with the visitor's own firmware file. The design
is the one of the TH-D7x web engine of the same owner: our own CPU interpreter, a small single-threaded implementation of
the QEMU device API the machine sources use (the "shim"), one JS worker + base64 wasm, a plain JS importer.

| Path | What |
|---|---|
| `core/armv7.c`, `core/armv7.h` | our own Cortex-A9 (ARMv7-A) interpreter, grown from the TH-D7x ARM926EJ-S interpreter |
| `shim/` | the single-threaded QEMU device API of the TH-D7x web engine (same owner, GPL-2.0-or-later, copied at thd7x-emu-web c1f3945), extended for this machine: ptimer, abs/button input, BCD, exit notifiers, `uintNN_ptr` properties, Linux key codes |
| `shim/shim_ptimer.c`, `shim/include/hw/core/ptimer.h` | QEMU v11.1.1's ptimer (LGPL, CodeSourcery), copied with the vmstate and Clock parts removed, run as under `-icount` |
| `tests/cpu/` | a CPU test program (ARM, Thumb-2, IT blocks, v6/v7 media, exclusives, VFP), run on QEMU's Cortex-A9 and on our interpreter (`run_core.c`); outputs must be identical |
| `tests/replay/` | lock-step against QEMU on the real firmware without device models: `rec_plugin.c` (QEMU plugin: PC of every instruction, value of every I/O load) and `replay.c` (runs our interpreter, answers I/O loads from the recording, raises the IRQ where QEMU took one, stops at the first different PC) |

GPL-2.0-or-later (`LICENSES/GPL-2.0-or-later.txt`), like the TH-D7x interpreter it grew from and the QEMU API it will be
built against. Nothing from Icom is in here.

## What the firmware runs (measured, iteration 11)

QEMU 11.1.1 with a counting plugin (classifies every executed guest instruction by its encoding), stock E140 image,
`-icount shift=2`, boot to the main screen + 30 s: 2.34 G guest instructions.

| Class | Share of executed | Static (translated) |
|---|---|---|
| ARM state, all | 94 % | 553 k translations |
| of which hints (NOP/WFE...) at `0xE320F00x` | 20 % | (re-translated, see below) |
| of which VFP (cp10/cp11: data 3.4 %, VLDR/VSTR/VLDM 1.7 %, VMOV/VMRS 1.7 %) | 6.8 % | 686 |
| of which v6/v7 integer extras (UBFX/SBFX, BFI/BFC, MOVW/MOVT, SXT/UXT, barriers, CPS, SRS/RFE, LDREX/STREX) | ~1.5 % | ~9 k |
| Thumb state (16-bit 5.2 %, Thumb-2 32-bit 1.5 %) | 6.7 % | 28 k |
| NEON data processing / NEON element load-store | 0 | 0 |

So the interpreter needs: ARMv7 ARM state (done in this iteration, untested), Thumb-2 (next), scalar VFPv3 (next),
no NEON. SRS/RFE run once per interrupt (0.85 M in boot).

## Status

* `core/armv7.c` compiles (`gcc -O2 -Wall -Wextra -c web/core/armv7.c`). Done: v7 short-descriptor MMU (TTBR0/TTBR1/TTBCR,
  AP[2:0], XN, supersections, v7 FSR/FAR/IFAR), VBAR and SCTLR.TE/EE exception entry, the v7 cp15 set of a Cortex-A9
  as QEMU models it (IDs, CCSIDR/CLIDR, ATS1C/PAR, PRRR/NMRR, TPIDRs, CBAR, cache/TLB/barrier ops), ARM-state MOVW/MOVT,
  hints (WFE/WFI/SEV halt the CPU until an interrupt), LDREX/STREX (B/H/D), CLREX, DMB/DSB/ISB, CPS, SETEND, SRS/RFE,
  MLS, UMAAL, UBFX/SBFX, BFI/BFC, SXT*/UXT*(A), REV/REV16/REVSH/RBIT, SSAT/USAT, SEL, PKH, USAD8, SMUAD/SMLAD family,
  SMMUL family; ARMv7 ALU writes to PC interwork.
* Thumb-2 (all 32-bit groups but coprocessor-2 and Advanced SIMD), IT blocks (16-bit ops don't set flags inside),
  CBZ/CBNZ, TBB/TBH, VFPv3 scalar (arithmetic, VMOV/VMRS/VMSR, VLDR/VSTR/VLDM, conversions incl. fixed point and half).
* Not yet: CPSR.E big-endian data, parallel add/sub (SADD16 ...), NEON, VFP exception flags beyond IOC/IXC/IDC.

## Tests and numbers (iteration 11)

* `tests/cpu`: 126 of 126 result words identical to QEMU's Cortex-A9 (`build.sh OUT QEMU`, then `run_core OUT/cputest.bin`).
* `tests/replay`, stock E140 image, `-icount shift=2`: the first 300,000,000 firmware instructions in lock-step with
  QEMU, 10,924 IRQs taken at the same instructions, no divergence (the firmware's lazy VFP enable, an UNDEFINED VMOV
  at the same PC in both, included). Recording 1.26 GB for 300 M instructions.
* Speed of the interpreter on this busy shared host (load 5-10):
  free run (`replay -b`, the first 19.9 M firmware instructions, batches of 1 M): native 52.6 M instructions/s,
  WebAssembly (zig 0.13 `wasm32-wasi -O2`, Node 26 WASI) 34.4 M/s. In lock-step mode (one instruction per call plus
  the comparison) 95.3 M instructions: native 2.6 s, wasm 4.4 s (21.7 M/s).
* What real time needs (QEMU, counting plugin): ~2.1 G instructions from power-on to the first main screen (0.47 G of
  them NOP delay loops), and on the main screen 476 M instructions in 12.0 emulated s = ~40 M/s (no NOP loops there).
  At 34 M/s: first main screen ~60 s after power-on, main screen ~0.85x real time, before a decode cache.

## Native lite runner (`lite/`, iteration 11)

    make -C web/lite && web/lite/ic705-lite FLASH.bin -t 22 -o lcd.ppm
    IC705_CHECK=rec.bin web/lite/ic705-lite FLASH.bin -t 1.3     # compare with a QEMU recording (tests/replay)

All 25 machine sources, unchanged, on `core/` + `shim/` (own GIC and AT24C). It powers the radio on as the panel
does (POWER key, then USB enumeration and CI-V 18 01 through `/machine/usb0 host`, paced on emulated time).
Measured: identical to QEMU, instruction by instruction and I/O load by I/O load, for the first 64.8 M instructions,
up to the first interrupt QEMU delivers at a different instruction (TB-boundary timing, expected); USB driver up at
2.2 s emulated, power-on confirmed at 5.7 s emulated; 22 s emulated in 81 s wall (54 MIPS native, 4.4 s idle).
**Fixed (iteration 12):** the black LCD was our interpreter's UNDEFINED-instruction return address in Thumb state:
LR_und must be the instruction's address + 2 for 32-bit Thumb instructions too (ARMv7 pseudocode, QEMU). The
firmware's lazy-VFP handler resumes at LR-2; the first Thumb-state VFP instruction (13 s emulated) resumed mid-instruction
and the boot hung. Now the lite machine draws the main screen like QEMU (~18 s emulated).

Debug aids: `IC705_PCHIST=SECONDS` (guest PC samples every 997 instructions from then on), `IC705_RAMDUMP=FILE` (the
first 4 MiB of on-chip RAM at the end, for disassembly; it holds Icom code: keep it local), `IC705_VDC=1`.

## Web engine (`engine/`, `importer/`, iteration 12)

    python3 web/engine/build.py          # zig 0.13.0: dist/ic705-worker.js (worker + wasm inline), dist/ic705-test.html
    python3 web/tests/page/page_test.py 705E140.dat OUT     # Chromium, file://: import, boot, keys, dial, save

* `lite/engine.c`: the wasm reactor (exports `e_load(image, size, settings, settings_len, power)`, `e_run(us)`,
  `e_lcd*`, `e_qom_set/get`, `e_settings*`, `e_power_state`, `e_log`). Power-on as the panel (`lite/power_on.h`, shared
  with the native runner). Settings = the four 64 KiB settings EEPROM blocks, 256 KiB in a row.
* `engine/worker.js`: the page/engine contract of the billytech emulators: in `load` (64 MiB image + optional settings),
  `key` (panel names: MENU, EXIT, FUNCTION, QUICK, MULTI, AUTO TUNE, M.SCOPE, V/M, UP, DN, XFC, POWER, ...),
  `encoder` (no `enc`: main dial detents; `enc` 0/1/2: TWIN PBT, AF/RF-SQL, MULTI knobs), `dial` (counts), `touch`
  ({x, y} in 480 x 272 or {up}), `power`, `pause`, `resume`, `save`, `speed`; out `ready`, `frame` (rgb 480 x 272),
  `stat` (speed, vtime, idle, power 1 = CI-V answered, dirty), `saved`, `log`, `error`. No sound yet: `volume`, `ptt`,
  `rx`, `mic` are accepted and ignored.
* `importer/ic705_import.js` (MIT): Icom's update file -> the same 64 MiB image as `host/tools/ic705_flash.py`
  (byte-identical, checked), own MD5; clear refusal texts (too short, wrong header, checksum, not ARM code).
* Measured (Chromium 156 on this busy shared host, file://, stock E140, factory EEPROM): engine ready 1.1 s after the
  file is chosen, power-on confirmed 45-49 s, main screen 80-85 s after the file is chosen (18 s emulated), then
  0.31-0.39x real time on the main screen (the firmware runs ~50 M instructions per emulated second there; the
  interpreter is ~90 % of the time). MENU, EXIT, the main dial work; no network requests.

## Shim status

All 25 machine sources compile and link against the shim (`lite/`), including `rz_a1h.c` itself: the shim answers
`hw/intc/arm_gic.h` with our own GIC model (`shim_gic.c`, behaviour of QEMU's uniprocessor revision-1 `arm_gic`) and
`hw/nvram/eeprom_at24c.h` with our own AT24C model (`shim_at24c.c`; the four 64 KiB settings blocks are exported with
`shim_at24c_mem()` for the page's settings). Bottom halves run as zero-delay virtual-clock timers.

## The web page with the drawn panel (web/page)
`python3 web/page/build_page.py` builds `web/page/dist/ic705-emulator.html`: one offline file with the desktop
panel (host/panel/static, art from host/panel/art/faces, eight themes and Colours), `web/page/shim.js` answering the
panel's `/api` and `/art` calls inside the page (engine worker, IndexedDB for the imported image and the radio's
settings; settings are written every 20 s while changed, on Stop and on leaving the page) and the importer.
Test: `python3 web/tests/page/face_page_test.py 705E140.dat OUT` (Chromium, file://; import, main screen, MENU,
EXIT, main dial, theme, Stop, reload, start from storage, no network requests, no page errors).
