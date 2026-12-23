<!-- SPDX-License-Identifier: MIT -->
# IC-705 emulator — DSP links and the S-meter

Two separate SPI links connect the main CPU to its signal processors. Earlier notes treated
RSPI0 as the "main DSP"; tracing the receive path on 2026-11-23 showed that is wrong.

| Link | Peripheral | Model | What it carries |
|---|---|---|---|
| FPGA/DSP control | RSPI3 `0xE800E000`, SPRI3 GIC 280, ready P7_7, data-ready P7_6 | `src_patched/dsp_ctl.c` (#16, #25) | reset/run, register writes (`1x`..`7x`, `80 00 00 00` frames), version queries `E0`, **reply words incl. the S-meter** |
| DV (D-STAR) DSP | RSPI0 `0xE800C800`, SPRI0 GIC 271, DMAC ch5/ch13 | `src_patched/dsp_link.c` (#19) | DV DSP version "1.41" (type 0), D-STAR RX header (type 4, 42 bytes: UR/R1/R2/MY call fields), slow data, etc. |

## RSPI3 reply words (FUN_2011913c → FUN_20118fa4)

The firmware clocks `FF FF FF FF` after the device raises P7_6, assembles the four received bytes
MSB-first and stores the word in the reply table `0x20498770 + 4*(word>>28)` (type 9 is folded
into type 1). Types seen in the code:

| Top nibble | Meaning (from the consumer code) |
|---|---|
| `F` | version reply (`F0 'C' 'B' 'A'`), sets +0x41 |
| `1` / `9` | **receiver meter word**: bits 25..16 = raw S-meter 0..0x3FF; bit 31 (type 9) = flag → `+0x378`; bits 27..26 = sub (2 = push bits 7..0 into a 10-entry smoothing ring, sequence in bits 15..8 → `+0x2fe`) |
| `2` | accepted, no further handling found |
| `8` | 10-bit value → reply table +6 low bits and bytes at `0x20380b2b` (only when `0x203e1b30+0x4c == 1`) |

## S-meter chain (verified live)

```
DSP reply word 0x1LLL0000 (LLL = raw level, bits 25..16)
  → reply table 0x20498774                    (FUN_20118fa4)
  → raw meter  0x203e1b30+0x376 = 0x203e1ea6   (FUN_2011e024, main loop)
  → calibrated 0x203804f8 = interp(raw, X[cal], Y)   (FUN_200b46d4 → FUN_200b45cc → FUN_20126fbc)
       Y = {0x0000, 0x1FFF, 0x3FFF} (S0, S9, S9+60, flash 0x20302d3a)
       X = 3 LE u16 raw levels per cal set at 0x203ebd97 + 6*set; set = band table
           0x20307a9c[band].+0x14 (0 below 25 MHz, 1 from 25 MHz, more for VHF/UHF)
  → CI-V 15 02 = BCD(val * 255 / 0x438D)       (FUN_20025424 → FUN_200b5c08 case 0)
  → front-panel bar meter
```

The X points are **factory alignment values**. The emulated EEPROM has none (all zero), so the
interpolation divides by zero and returns a constant 0x1FFE: CI-V `15 02` read `0120` (S9) no
matter what. A real radio has these from factory alignment.

Emulator workaround (volatile, RAM only): `usbhost.py` command `smcal` writes
X = {0x040, 0x200, 0x3C0} for cal sets 0 and 1. Then `smeter N` sets the raw level the emulated
DSP reports (QOM `/machine/dspctl` `smeter`).

Verified sweep (journal `smeter_cal_sweep`):

| `smeter` | 0x203804f8 | CI-V `15 02` |
|---|---|---|
| 0x040 | 0x0000 | `0000` (S0) |
| 0x120 | 0x0FFF | `0060` |
| 0x200 | 0x1FFF | `0120` (S9) |
| 0x300 | 0x3248 | `0189` |
| 0x3C0 | 0x3FFF | `0241` (S9+60) |

Screens: `screens/06_smeter_level0.png`, `screens/07_smeter_level700_s9plus.png`.

## RSPI0 (DV DSP) traffic seen

CPU → DSP bursts captured with the `dsptx` trace (journal `dsp_tx_capture2`), `type, data…, FF`:

```
08 01 10 00 00 0c 00 01 ff
12 30 60 00 00 00 2a f8 00 0a 00 50 00 50 00 00 00 01 ff
0c 31 02 78 00 01 00 03 00 05 00 02 ff
```

DSP → CPU message types and lengths (FUN_201ffe0c) with their consumers (FUN_201ffc0c → FUN_20202128):
0 (0x16, version/info), 2 (4, status bits at +0x14), 4 (0x2C, D-STAR RX header), 6 (4), 8 (9,
12-entry queue), 9 (5), 0x0C (4), 0x41 (8), 0x60 (0x10), 0x71/0x73/0x78 (3), 0x75 (0x2C).
Only type 0 is generated today. D-STAR RX would need types 4 and the voice/slow-data types.

## Not done

- Persist S-meter calibration: needs the EEPROM location of the alignment block (the 0x202fe2xx
  adjustment-item table carries only type + RAM pointer). Best source: the CH341A dump of a real
  radio's EEPROM (runbook docs/05 §0).
- Other meters (Po, SWR, ALC, COMP, Vd, Id): FUN_200b5c08 cases 1..6 read their own sources; same
  method applies.
- Audio path (SSIF/SCUX) is not modelled.
