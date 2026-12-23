<!-- SPDX-License-Identifier: MIT -->
# Display bring-up (IC-705 emulator)

**Status (2026-11-23): the UI renders.** VDC5 ch0, graphics plane 2 (`0xFCFF7700` block),
480×272 RGB565, framebuffer `0x208EDC00`, line pitch 0x3C0. QMP `screendump` works (`usbhost.py shot`).

| Screen | |
|---|---|
| `screens/00_power_on_stages.png` | standby → about 110–170 s after `18 01` the main screen appears (first boot includes the EEPROM default write) |
| `screens/01_first_screen_no_fonts.png` | before the fix: bitmaps and icons draw, **no text** |
| `screens/02_fonts_dsp_version_error.png` | after the fix: full main screen (USB / FIL2 / P.AMP1 / AGC-M / VFO A / clock) and a modal error |

## Fix 1: fonts (flash resource segment)

Text goes FreeType → OpenVG (`TxtRender_FT2_*`, `TxtRender_VG_*`). Every `FT_New_Memory_Face`
failed with error 6, captured through the firmware's debug print `FUN_202d182c` (`usbhost.py bpcollect … r0str`).
`TxtRender_FT2_Create` (`FUN_20196f08`) was called with base `0x18C00004` / `0x18FA258C`, size
`*(base-4)`, and that flash was erased. `main_body.clear.bin` is **two segments**: `[0,0x600000)` →
flash `0x18000000` and `[0x600000,end)` → flash **`0x18C00000`** (a length-prefixed 3.8 MB TrueType font
plus a small second font). The repack placed only the first. Tool: `tools/place_resources.py`.

## Firmware-version chain (resolved 2026-11-23)

`FUN_200799d8` checks the version table `0x203e1b30` and sets error flags in `0x20392f14..44`
(a 49-entry table at `0x202dcc20` maps each flag to a popup; popup `0x202dced8`[n].+6 = message,
message table `0x2030d2d4`, 0x4C bytes per entry, EN/JP text). The DSP/FPGA error was message 0xC0 / popup 0xB6 / flag `0x20392f16`.

| Field | Expected | Source | Emulator fix |
|---|---|---|---|
| `+0x00` sub-CPU | `1.20-E00` | SCIF3 status mirror off 3..14 | patch 18 |
| `+0x10` | `3.06` | RSPI3 query `E0 00 00 00/01`, reply `0xF0 '3' '0' '6'` | dsp_ctl.c (patch 16c) |
| `+0x1D` | `3.00` | RSPI3 query dev 1 | dsp_ctl.c |
| `+0x2A` | `3.00` | RSPI3 query dev 2 | dsp_ctl.c |
| `+0x37` DV DSP | `1.41` | main-DSP type-0 message over RSPI0 (data bytes 8..11) | dsp_link.c (patch 19) |

RSPI3 version handshake: request frame → device raises **P7_6** (data ready) → firmware clocks `FF FF FF FF` (state 6) → reply word MSB-first.
RSPI0 DSP link: the DSP output is a byte stream `[len, type, data…, FF]`. A poll is a single CPU byte, answered by SPRI0 (GIC 271). Bulk data goes over DMA ch5 RX / ch13 TX, and messages may be split across transfers.

**Result:** `screens/04_main_screen_no_errors.png`, the main screen with no dialogs.

## (historical) Current dialog

> DSP/FPGAのファームウェアバージョンが異なります。ファームアップをやり直してください。
> ("DSP/FPGA firmware version mismatch, redo the firmware update"; 閉じる = Close)

- Language is Japanese because the settings EEPROM starts blank (factory defaults).
- The version table is `0x203e1b30` (sub-CPU "1.20-E00" at +0, DSP(D) at +0x2A/+0x2E, FPGA, DV DSP).
  `FUN_20119634` blanks the DSP fields to spaces at init. A write watchpoint shows **nothing fills them
  afterwards**: the version should come from the DSP's reply on the RSPI0 + DMA link (TX DMA ch13,
  RX DMA ch5 → `0x205da160`, driver `FUN_20200244` / `FUN_20201f4c`), which the emulator doesn't answer.

## Open points

- ~~Frequency readout drifting (466.441.90)~~ **fixed** (patches 23/24): phantom key presses from the mid-scale ADC key ladders, and a free-running TCNT_1 acting as a spinning main dial. With no input the frequency now stays at 14.100 MHz; `dial N` tunes it.
- The DSP replies only with the version report; the CPU's DSP commands (TX bursts) are logged but not answered.

## Next (older list)

1. DSP link protocol on RSPI0: emulate the DSP's reply frames, starting with the version query.
   This needs DMAC ch5 (bank 0, `dmac.c`) and ch13 (bank 1, `dmac_hi.c`) to really move data to and
   from the RSPI0 model.
2. Persist the EEPROM (skip the 2-minute first-boot default write; allows setting English).
3. Raise the GIC to 587 lines for the TINT pin interrupts.

## Language (open)
The UI language index comes from `FUN_2017a070(bit1, bit0 of 0x204bab65)` (0 = English). Bit 0 comes from
`FUN_2009f640`, which takes a destination/model-code branch (`*(0x203e84bf+10) == 0x11E`) before the
menu-setting byte `0x203eaa49+0x3fc`. Clearing that byte at runtime didn't change the flag, and
`18 00` didn't save within 30 s. English most likely needs the **destination code** in the
factory area of the (now persistent) EEPROM. Not done yet.
