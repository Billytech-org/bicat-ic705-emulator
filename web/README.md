<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# IC-705 web engine (work in progress)

Goal: the `rz-a1h` machine of `qemu-machine/src` running without QEMU, single-threaded, compiled to WebAssembly, so that
it runs in a browser tab (a Web Worker, no SharedArrayBuffer, no network) with the visitor's own firmware file. The design
is the one of the TH-D7x web engine of the same owner: our own CPU interpreter, a small single-threaded implementation of
the QEMU device API the machine sources use (the "shim"), one JS worker + base64 wasm, a plain JS importer.

| Path | What |
|---|---|
| `core/armv7.c`, `core/armv7.h` | our own Cortex-A9 (ARMv7-A) interpreter, grown from the TH-D7x ARM926EJ-S interpreter |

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
* Not yet: Thumb-2 32-bit instructions and IT blocks, VFP (UNDEFINED for now), CPSR.E big-endian data, parallel add/sub.
* Not yet: the shim, the GIC, the engine, the worker. No lock-step test yet.
