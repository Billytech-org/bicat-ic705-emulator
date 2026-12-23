<!-- SPDX-License-Identifier: MIT -->
# CI-V power-on (`18 01`) bring-up chain — IC-705 emulator

The radio boots into **power state 4 ("off, USB/CI-V standby")**, `*0x2038040a == 4`. In that state the
CI-V dispatcher (`FUN_2001b648`) only accepts commands whose permission flags have bit 4, which are
`18 00` and `18 01`. Everything else gets `FA` (NG). Sending **`FE FE A4 E0 18 01 FD`** returns `FB` and
starts the power-on sequence (state → 2). Each step below was a hard wait in the emulator, found by
PC sampling plus one-shot RSP breakpoints (`usbhost.py bparm/bpwait`):

| # | Wait (PC / function) | What it needs | Fix |
|---|---|---|---|
| 1 | `18 01` handler `FUN_2001fbbc` → `FUN_2000c9b4(v,1)` | supply ≥ **0x2C2** (power-on hysteresis; run level 0x2AB) | patch 08: AN7 = 0x340 |
| 2 | `0x2011f280` `FUN_2011f254` | RF/PA shift-register frames: **DMAC ch10** → PSR6 (P6_0/1/2/5), paced by MTU2 ch2 | patch 12: DMAC bank 1 (`dmac_hi.c`) |
| 3 | `0x2011d224` `FUN_2011d1d4` | peer handshake **P2_2 req → P2_3 ack** | patch 13 |
| 4 | `0x2011d010` `FUN_2011cf84` | **RSPI4** TEND after SPI-flash `03 18 00 08` (DSP boot image) | patch 14: RSPI4 instance |
| 5 | `0x20200258` `FUN_20200244` | **RSPI0** TEND (DSP SPI link, DMA ch5 RX / ch13 TX) | patch 15: RSPI0 instance |
| 6 | `0x2011d5a4` `FUN_2011d3e0` | **P7_7 DSP-ready**: low in reset, high after boot; reset/run is a **RSPI3** control frame `02 00 00 XX` (XX = run<<7 \| mode<<4) | patch 16: `dsp_ctl.c` |
| 7 | `0x2011b060` `FUN_2011afe4` | RSPI3 queue paced by **TGI4D** (162) + **SPRI3 (GIC 280)** receive IRQ (`FUN_2011913c`) | patch 16b: SPRI3 line |
| 8 | RIIC0 ISR `FUN_2005b7e8` | **2 Mbit settings EEPROM on RIIC0** (24M02-style, 0x50–0x53); firmware writes factory defaults into a blank part | patch 17 |
| 9 | `0x20367e7c` ← `FUN_2006c2bc` (`LR 0x2006b56c`) | It was the **sub-CPU firmware update** (bootloader protocol `FUN_2006b78c`). `FUN_2006c1f4` triggers it when the sub-CPU's reported version (status-mirror offsets 3..14 → `0x203e1b30`) isn't **`1.20-E00`** | patch 18: sub-CPU reports `1.20-E00` |

Other facts pinned on the way:
- CI-V executor `FUN_2001b894` (5 sources; source 0 = USB COM A `0x20388673`) → dispatcher `FUN_2001b648`;
  command table `0x202daa00` (cmd < 0x29, 8-byte entries), per-entry flags/handlers `0x202dab48` (16 B:
  flags, set-handler, read-handler, x); NG sender `FUN_2001afec`; set wrapper `FUN_2001b23c`, read `FUN_2001b430`.
- 705 power key = P3_9; the `18 01` set handler = `FUN_2001fbbc`.
- Interrupt IDs: 159 TGI4A (OS tick), 161 TGI4C (sub-CPU link), 162 TGI4D (RSPI3 queue), 280 SPRI3,
  282–284 RSPI4, 73 USBI0, 56 DMAINT15 (sub-CPU TX), 51 DMAINT10.
- **GIC limit:** the firmware also enables IDs > 320 (e.g. `0x209` = 521, a TINT pin interrupt), but the
  machine's GIC is built with 320 lines. Raising `RZA1H_GIC_NUM_IRQ` to 587 is needed before TINTs work.

Decompiles for each step are in this folder (`p6_*.c`).

## Result (2026-11-23): CI-V fully working over USB

After `18 01` and power-on (about 2.5 min wall, including the first-boot EEPROM default write):

| Sent | Reply | Meaning |
|---|---|---|
| `03` | `03 00 00 10 14 00` | 14.100 000 MHz (factory VFO) |
| `04` | `04 01 02` | USB, FIL2 |
| `19 00` | `19 00 A4` | ID A4 = IC-705 |
| `15 02` | `15 02 01 20` | S-meter (static; ADC mid-scale) |
| `05 00 00 50 14 00` | `FB` | set 14.050 MHz |
| `03` | `03 00 00 50 14 00` | 14.050 000 MHz, so the set took effect |

Run script: `usb-model/runscripts/p7b.sh`, log `journal/raw/*civ_command_suite*`.
