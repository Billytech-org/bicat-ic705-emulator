<!-- SPDX-License-Identifier: MIT -->
# P0 — IC-705 USB device stack: reverse-engineering findings

Firmware E140. The RZ/A1H USB0 module at `0xE8010000` runs as a **USB device (function)**; the
model must emulate the PC *host* enumerating it. Raw decompiles: `p0_tables.c`, `p0_isr.c`,
`p0_requests.c` (this folder). Everything below is from those decompiles unless marked TODO.

## Controller identity & mode
- IP: Renesas **r8a66597**-family USB 2.0 host/function (confirmed: firmware uses the RZ/A-only
  register at offset **`0x102`**, present only on this IP's RZ/A variant).
- **Function mode**: `SYSCFG0` (`0x00`) is written `0x0013` = USBE | UPLLE | DPRPU (D+ pull-up ⇒
  the device announces connect); DCFM (host) stays clear.
- Interrupt-driven: `INTENB0` (`0x30`) = **`0xdf00`**; also BRDYENB/NRDYENB/BEMPENB used.
- **Interrupt line: GIC ID 73 (USBI0).** `DAT_20246b34 = 0xE8201000` is the **GIC distributor**
  (`RZA1H_GIC_DIST_BASE`), not a DMAC. Corrected 2026-11-23 (P0 first draft said DMAC). The init writes
  `GICD+0x188 = 0x200` (ICENABLER2 bit 9: disable ID 73) and `GICD+0x108 = 0x200` (ISENABLER2 bit 9:
  enable ID 73), and `DAT_20246b30 = 0xE8201448` = GICD_IPRIORITYR byte for ID 73 (0x400+73 = 0x449, word
  0x448) gets priority `0x10`. ID 73 = USBI0 in the RZ/A1H interrupt table (74 = USBI1, 75 = VDC5 base,
  which matches `RZA1H_VDC50_IRQ_BASE 75`).
- **DMA use: unproven.** No DMAC programming is tied to the USB init. D0FIFO/D1FIFO may still be read
  by CPU loops. Settle it in P4 from the bulk data-copy paths.
- Module clock/standby gate: `DAT_20246b2c = 0xFCFE0430` (STBCR bit toggled around reset).

## Key globals
| Global | Value | Meaning |
|---|---|---|
| `DAT_20246b24` | `0x206b8b48` (runtime) | USB controller object; `obj[1]` = register base |
| `DAT_20246b28` | `0xE8010000` | USB0 base literal (driver compares `obj[1]` to it to pick ch0 vs ch1; only ch0 used) |
| `DAT_20246b2c` | `0xFCFE0430` | STBCR module-standby/clock |
| `DAT_20246b30` | `0xE8201448` | GICD_IPRIORITYR word holding ID 73 (USBI0) priority |
| `DAT_20246b34` | `0xE8201000` | GIC distributor base (enable/disable ID 73) |

## Register offsets the firmware actually touches (⇒ what the model must implement)
Core `SYSCFG0 0x00`, `SYSSTS0 0x04`, `DVSTCTR0 0x08`; FIFO-port block `0x0c,0x10,0x14(CFIFO),
0x16,0x18(D0FIFO),0x1c(D1FIFO),0x20` (the CFIFO/D0FIFO/D1FIFO data + their SEL/CTR regs — exact
sub-map to pin in P1 against the firmware's read/write order); interrupt-enables `INTENB0 0x30,
INTENB1 0x32, BRDYENB 0x36, NRDYENB 0x38, BEMPENB 0x3a, SOFCFG 0x3c`; interrupt-status (write-0-
to-clear) `INTSTS0 0x40, INTSTS1 0x42, BRDYSTS 0x46, NRDYSTS 0x48, BEMPSTS 0x4a`; control-transfer
`USBREQ/USBVAL/USBINDX/USBLENG 0x54–0x5a`, `DCP* 0x5c–0x60`; pipes `PIPESEL/CFG/MAXP 0x64–0x6c`,
`PIPExCTR 0x70–0x9e`; and the RZ/A register `0x102`.

**Status-register clear idiom** (from `FUN_20245bd4`/`FUN_20245ed4`): `INTSTS0 = ~INTSTS0 & 0xf808`,
`INTSTS1 = ~INTSTS1 & 0xd870`, `BRDY/NRDY/BEMPSTS = ~x` — i.e. the model's status regs are
**write-0-to-clear** (writing 0 to a bit clears it, 1 preserves), standard for this IP.

## Init / connect sequence (`FUN_20245bd4`, the reset+attach routine)
1. gate module clock (STBCR), check SYSCFG not already busy (`&0x40`);
2. set `SYSCFG0[1]=3` region bits, clear FIFO sel (`0x10/0x12`), clear USBE momentarily;
3. if `0x102 & 0x4000`: clear INTENB0/1, W0C all status regs (poll INTSTS0 settle, up to 1000x);
4. GIC: disable ID 73 (`ICENABLER2`), set its priority (`0xE8201448`), re-enable (`ISENABLER2`);
5. write `0x102 = 0x4000`, set `SYSCFG0 |= 1` (USBE), clear INTENB/status;
6. set DPRPU (connect) — `SYSCFG0 |= 1` / `|= 0x11` depending on `PIPExCTR[0x20]&0x80`;
7. first time only, call `FUN_2024d7f4` → (`obj+0x14 == 0x1000f`) → `FUN_20240c14` — registers the
   device/CDC layer.

## Device descriptors (ground truth for enumeration verification)
ROM, main image:
- Device desc **template** @ **`0x20369b68`**: `12 01 0200 EF 02 01 40  0F68 1001 0100 01 04 03 01` — composite
  (IAD), EP0 max-packet 64, VID `0x0F68` (Icom) PID `0x1001`, 1 config, iMfr=1 iProd=2 iSer=3.
  Second variant @ `0x20369b8c`: class `02`, PID `0x1103` (single-CDC mode).
- Config @ **`0x20369b9e`**: wTotalLength **141**, **4 interfaces** = two CDC-ACM functions
  (comm+data each) via IAD. Alt config @ `0x20369ba8`: 97 B / 2 interfaces (one CDC-ACM).
- String "Icom" @ `0x2030bbde`, "IC-705" @ `0x2030bbf2` (UTF-16LE).
- Standard-request dispatch table @ **`0x20369ca0`**: `{handler, bRequest}` pairs, bRequest 0..8 →
  handlers `0x2025fcf0, 0x2025fd1c, 0x2025fe6c, 0x2025ff38, 0x2025fec8, 0x2025ffa8, 0x2025ffdc,
  0x20260010, 0x202600b8`. These are the firmware's own GET_STATUS/CLEAR_FEATURE/SET_ADDRESS/
  GET_DESCRIPTOR/GET|SET_CONFIG/etc. handlers — treated as a **black box** by the model: the host
  engine issues the request via the registers; the firmware produces the response.

## Open items for P1 (verify while building)
- ~~USB0 GIC interrupt ID~~ **CONFIRMED live (P1): ID 73.** After a 90 s boot GICD_ISENABLER2 =
  `0x00000200` (bit 9) and the ID 73 priority byte = `0x10`.
- **FIFO sub-register exact map** (`0x0c/0x10/0x16/0x20`) — pin by matching the firmware's
  CFIFOSEL/CFIFOCTR/D0/D1 access order in `FUN_20240c14` and the data-copy loops.
- **Which CDC port is CI-V** — trace from the CI-V RX buffer `0x203892db` back to the bulk-OUT pipe.
- **Control-transfer engine** — the exact DCPCTR/CCPL/BVAL handshake for EP0 (read setup regs
  `0x54–0x5a`, fill CFIFO, set CCPL). Needed for P3.

## What the model is (confirmed) vs. must become
Today `usb_rza1.c` is a register-backed stub with VBSTS forced on. P1 turns it into a real
function controller (reset values, W0C status, FIFO, pipes, GIC IRQ). P2–P4 add the virtual host
(attach → reset → enumerate → CDC), bridged to chardevs. The firmware's handlers do the device-
side work; the model supplies correct register/FIFO/interrupt behaviour and a host to talk to it.

## P1 live findings (2026-11-23, run `journal/raw/*p1_verify_90s_r3*`)

The firmware's **entire** USB register write sequence across a 90 s boot (trace from the model):

```
+0x002 = 0x0003   BUSWAIT (RZ/A1: bus wait cycles; not SYSCFG1)
+0x010 = 0x0000   D0FBCFG  } RZ/A1 D0/D1 FIFO bus config (not FIFO data ports)
+0x012 = 0x0000   D1FBCFG  }
+0x102 = 0x0000   SUSPMODE (clock off)
+0x000 = 0x0002   SYSCFG0 UPLLE (x2)
+0x102 = 0x4000   SUSPMODE.SUSPM (clock on)
+0x000 = 0x0003   SYSCFG0 UPLLE|USBE
+0x008 = 0x0000   DVSTCTR0
+0x030..0x03c = 0 INTENB0/1, BRDYENB, NRDYENB, BEMPENB, SOFCFG
+0x000 = 0x0013   SYSCFG0 + DPRPU  (D+ pull-up: device announces itself)
+0x030 = 0xdf00   INTENB0 = VBSE|RSME|DVSE|CTRE|BEMPE|NRDYE|BRDYE (SOFE off)
```

Then nothing else. **No DCP or PIPECFG writes and no status clears**, so the stack configures
EP0 and the pipes only after the host acts: a VBUS interrupt, then a bus reset (DVST). That is the P2
entry point. The status-clear branch (`0x102 & 0x4000`) was skipped because SUSPMODE starts at 0.
The hot poll `0x202461a4` is still dominant, which fits a device waiting to be enumerated.
