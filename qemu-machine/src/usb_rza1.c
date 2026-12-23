/* SPDX-License-Identifier: MIT */
/*
 * RZ/A1H USB 2.0 module, channel 0 (0xE8010000), FUNCTION (device) mode model
 * for the IC-705.  [IC-705 machine adaptation #04 stub -> #05 P1 register model]
 *
 * The IC-705 runs USB0 as a USB *device*: SYSCFG0 = 0x0013 (USBE|UPLLE|DPRPU),
 * composite CDC-ACM descriptors in ROM at 0x20369b68 (VID 0x0F68 PID 0x1001).
 * The micro-USB jack -> TUSB2046 hub -> {PCM2901E codec, RZ/A1H USB0}; the hub
 * and codec are upstream of the SoC and invisible to its firmware. See
 * usb-debug-monitor/emulator/usb-model/USB_DEVICE_RE.md and PLAN.md.
 *
 * IP: Renesas r8a66597-family (RZ/A variant: has SUSPMODE at 0x102).
 *
 * P1 scope (this file): the register file with reset values and access
 * semantics, the CFIFO/D0FIFO/D1FIFO ports with per-pipe buffers, and the
 * interrupt output (GIC ID 73 = USBI0, wired in rz_a1h.c). No host traffic is
 * generated yet. P2+ add a virtual host (attach/reset/setup/bulk) on top of the
 * hooks marked "host side".
 *
 * Semantics modeled:
 *  - INTSTS0 VBINT/RESM/SOFR/DVST/CTRT/VALID, INTSTS1, BRDYSTS/NRDYSTS/BEMPSTS
 *    are write-0-to-clear (writing 1 preserves); the firmware's clear idiom is
 *    INTSTS0 = ~x & 0xf808, INTSTS1 = ~x & 0xd870, xSTS = ~x.
 *  - INTSTS0.BRDY/NRDY/BEMP are read-only summaries of (xSTS & xENB).
 *  - INTSTS0.VBSTS follows the "vbus" property (default on: VBUS present,
 *    matching the #04 stub, so boot behaviour is unchanged). Toggling the
 *    property via qom-set raises VBINT (P2 attach).
 *  - DVSQ / CTSQ (device state / control stage) are model state, read-only.
 *  - PIPECFG/PIPEBUF/PIPEMAXP/PIPEPERI are banked on PIPESEL.CURPIPE.
 *  - FIFO ports: CURPIPE in xFIFOSEL picks the pipe; direction = DCP ? ISEL :
 *    PIPECFG.DIR. CPU writes append to the pipe's TX buffer, BVAL (or reaching
 *    MaxPacketSize) commits it for the host; CPU reads drain the RX buffer the
 *    host filled. xFIFOCTR reads FRDY | DTLN. BCLR empties the buffer.
 *  - Any access width (8/16/32) at a FIFO port moves that many bytes.
 *
 * Debug: set env RZA1H_USB_TRACE=<n> to log the first n register writes (and
 * every FIFO commit) to stderr. Used by the P1 verification run.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qom/object.h"

#include "hw/core/cpu.h"
#include "target/arm/cpu.h"

#include "rz_a1h.h"

OBJECT_DECLARE_SIMPLE_TYPE(RZA1HUsbState, RZA1H_USB)

/* ---- register offsets (r8a66597 / RZ/A1H USB0) ---- */
#define R_SYSCFG0   0x00
#define R_SYSCFG1   0x02
#define R_SYSSTS0   0x04
#define R_DVSTCTR0  0x08
#define R_CFIFO     0x14
#define R_D0FIFO    0x18
#define R_D1FIFO    0x1c
#define R_CFIFOSEL  0x20
#define R_CFIFOCTR  0x22
#define R_D0FIFOSEL 0x28
#define R_D0FIFOCTR 0x2a
#define R_D1FIFOSEL 0x2c
#define R_D1FIFOCTR 0x2e
#define R_INTENB0   0x30
#define R_INTENB1   0x32
#define R_BRDYENB   0x36
#define R_NRDYENB   0x38
#define R_BEMPENB   0x3a
#define R_INTSTS0   0x40
#define R_INTSTS1   0x42
#define R_BRDYSTS   0x46
#define R_NRDYSTS   0x48
#define R_BEMPSTS   0x4a
#define R_FRMNUM    0x4c
#define R_USBADDR   0x50
#define R_USBREQ    0x54
#define R_USBVAL    0x56
#define R_USBINDX   0x58
#define R_USBLENG   0x5a
#define R_DCPCFG    0x5c
#define R_DCPMAXP   0x5e
#define R_DCPCTR    0x60
#define R_PIPESEL   0x64
#define R_PIPECFG   0x68
#define R_PIPEBUF   0x6a
#define R_PIPEMAXP  0x6c
#define R_PIPEPERI  0x6e
#define R_PIPE1CTR  0x70   /* PIPE1CTR..PIPEFCTR = 0x70..0x8e */
#define R_SUSPMODE  0x102

/* INTSTS0 */
#define VBINT  (1u << 15)
#define RESM   (1u << 14)
#define SOFR   (1u << 13)
#define DVST   (1u << 12)
#define CTRT   (1u << 11)
#define BEMP   (1u << 10)
#define NRDY   (1u << 9)
#define BRDY   (1u << 8)
#define VBSTS  (1u << 7)
#define VALID  (1u << 3)
#define INTSTS0_W0C (VBINT | RESM | SOFR | DVST | CTRT | VALID)   /* 0xf808 */
#define INTSTS1_W0C 0xd870

/* xFIFOSEL / xFIFOCTR */
#define SEL_CURPIPE 0x000f
#define SEL_ISEL    (1u << 5)
#define SEL_BIGEND  (1u << 8)
#define CTR_BVAL    (1u << 15)
#define CTR_BCLR    (1u << 14)
#define CTR_FRDY    (1u << 13)
#define CTR_DTLN    0x0fff

/* DCPCTR / PIPEnCTR */
#define PCTR_BSTS   (1u << 15)
#define PCTR_ACLRM  (1u << 9)
#define PCTR_SQCLR  (1u << 8)
#define PCTR_SQSET  (1u << 7)
#define PCTR_SQMON  (1u << 6)
#define PCTR_CCPL   (1u << 2)
#define PCTR_PID    0x0003

#define PIPECFG_DIR (1u << 4)

#define USB_NPIPES     16      /* 0 = DCP, 1..15 */
#define USB_PIPE_BYTES 2048

typedef struct RZA1HUsbPipe {
    uint16_t cfg, buf, maxp, peri;
    uint16_t ctr;              /* stored PID / ACLRM bits */
    bool sqmon;                /* data toggle monitor */
    bool txready;              /* TX buffer committed, waiting for the host */
    uint32_t len, pos;         /* bytes in buffer / bytes already read by CPU */
    uint8_t data[USB_PIPE_BYTES];
} RZA1HUsbPipe;

struct RZA1HUsbState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;

    uint16_t r[RZA1H_USB_SIZE / 2];   /* plain storage for simple registers */
    RZA1HUsbPipe pipe[USB_NPIPES];
    uint8_t dvsq;                     /* INTSTS0[6:4] device state */
    uint8_t ctsq;                     /* INTSTS0[2:0] control stage */
    bool vbus;
    bool ccpl_pending;                /* host side: status stage released (P3) */
    uint8_t rhst;                     /* DVSTCTR0[2:0] reset handshake / speed */
    char host_result[1200];           /* last virtual-host command result */

    int trace_left;
};

#define REG(s, off) ((s)->r[(off) >> 1])

static const hwaddr port_sel[3]  = { R_CFIFOSEL, R_D0FIFOSEL, R_D1FIFOSEL };
static const hwaddr port_data[3] = { R_CFIFO, R_D0FIFO, R_D1FIFO };

static void usb_trace(RZA1HUsbState *s, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);
static void usb_trace(RZA1HUsbState *s, const char *fmt, ...)
{
    va_list ap;

    if (s->trace_left <= 0) {
        return;
    }
    s->trace_left--;
    va_start(ap, fmt);
    fprintf(stderr, "rza1h-usb: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------------- interrupt output ---------------- */

static uint16_t intsts0_value(RZA1HUsbState *s)
{
    uint16_t v = REG(s, R_INTSTS0) & INTSTS0_W0C;

    if (s->vbus) {
        v |= VBSTS;
    }
    if (REG(s, R_BRDYSTS) & REG(s, R_BRDYENB)) {
        v |= BRDY;
    }
    if (REG(s, R_NRDYSTS) & REG(s, R_NRDYENB)) {
        v |= NRDY;
    }
    if (REG(s, R_BEMPSTS) & REG(s, R_BEMPENB)) {
        v |= BEMP;
    }
    v |= (s->dvsq & 7) << 4;
    v |= s->ctsq & 7;
    return v;
}

static void usb_update_irq(RZA1HUsbState *s)
{
    bool level = (intsts0_value(s) & REG(s, R_INTENB0) & 0xff00) ||
                 (REG(s, R_INTSTS1) & REG(s, R_INTENB1));

    qemu_set_irq(s->irq, level);
}

/* ---------------- pipes / FIFO ---------------- */

static uint16_t pipe_maxp(RZA1HUsbState *s, int p)
{
    uint16_t m = p == 0 ? (s->pipe[0].maxp & 0x7f) : (s->pipe[p].maxp & 0x7ff);
    return m ? m : 64;
}

static bool port_is_tx(RZA1HUsbState *s, int port, int p)
{
    return p == 0 ? (REG(s, port_sel[port]) & SEL_ISEL)
                  : (s->pipe[p].cfg & PIPECFG_DIR);
}

static void pipe_clear(RZA1HUsbPipe *pp)
{
    pp->len = pp->pos = 0;
    pp->txready = false;
}

static void pipe_commit(RZA1HUsbState *s, int p)
{
    RZA1HUsbPipe *pp = &s->pipe[p];

    pp->txready = true;
    usb_trace(s, "commit pipe %d len %u", p, pp->len);
    /* host side (P3/P4): the host engine consumes data[0..len), then calls
     * pipe_clear() and sets BEMPSTS bit p. */
}

static void fifo_write(RZA1HUsbState *s, int port, uint64_t val, unsigned size)
{
    int p = REG(s, port_sel[port]) & SEL_CURPIPE;
    RZA1HUsbPipe *pp = &s->pipe[p];
    bool big = REG(s, port_sel[port]) & SEL_BIGEND;
    unsigned i;

    if (!port_is_tx(s, port, p) || pp->txready) {
        usb_trace(s, "fifo%d write to pipe %d dropped (rx dir or busy)", port, p);
        return;
    }
    for (i = 0; i < size && pp->len < USB_PIPE_BYTES; i++) {
        unsigned sh = big ? (size - 1 - i) * 8 : i * 8;
        pp->data[pp->len++] = val >> sh;
    }
    if (pp->len >= pipe_maxp(s, p)) {
        pipe_commit(s, p);
    }
}

static uint64_t fifo_read(RZA1HUsbState *s, int port, unsigned size)
{
    int p = REG(s, port_sel[port]) & SEL_CURPIPE;
    RZA1HUsbPipe *pp = &s->pipe[p];
    bool big = REG(s, port_sel[port]) & SEL_BIGEND;
    uint64_t v = 0;
    unsigned i;

    if (port_is_tx(s, port, p)) {
        return 0;
    }
    for (i = 0; i < size && pp->pos < pp->len; i++) {
        unsigned sh = big ? (size - 1 - i) * 8 : i * 8;
        v |= (uint64_t)pp->data[pp->pos++] << sh;
    }
    if (pp->pos >= pp->len) {       /* buffer fully read: released to the SIE */
        pp->len = pp->pos = 0;
    }
    return v;
}

static uint16_t fifoctr_read(RZA1HUsbState *s, int port)
{
    int p = REG(s, port_sel[port]) & SEL_CURPIPE;
    RZA1HUsbPipe *pp = &s->pipe[p];
    bool tx = port_is_tx(s, port, p);
    uint32_t dtln = tx ? pp->len : pp->len - pp->pos;
    /* FRDY reflects buffer state (r8a66597): a receive pipe is ready only while unread
     * data remains (it drops once the CPU has drained the buffer and it is released to
     * the SIE); a transmit pipe is ready while its buffer is writable (not yet committed
     * to the host). The ISR (FUN_20246d94) only posts "bulk OUT transfer complete"
     * (event 0x14) once FRDY reads 0 after a short packet, so a constant FRDY=1 left
     * every CDC read pending forever. */
    bool frdy = tx ? !pp->txready : (pp->len > pp->pos);

    return (frdy ? CTR_FRDY : 0) | (dtln & CTR_DTLN);
}

static void fifoctr_write(RZA1HUsbState *s, int port, uint16_t v)
{
    int p = REG(s, port_sel[port]) & SEL_CURPIPE;

    if (v & CTR_BCLR) {
        pipe_clear(&s->pipe[p]);
    }
    if ((v & CTR_BVAL) && port_is_tx(s, port, p)) {
        pipe_commit(s, p);   /* short packet (incl. zero-length) */
    }
}

static uint16_t pipectr_read(RZA1HUsbState *s, int p)
{
    RZA1HUsbPipe *pp = &s->pipe[p];
    bool tx = p == 0 ? !(pp->len > pp->pos) : (pp->cfg & PIPECFG_DIR);
    bool bsts = tx ? !pp->txready : (pp->len > pp->pos);

    return (pp->ctr & (PCTR_PID | PCTR_ACLRM)) |
           (bsts ? PCTR_BSTS : 0) | (pp->sqmon ? PCTR_SQMON : 0);
}

static void pipectr_write(RZA1HUsbState *s, int p, uint16_t v)
{
    RZA1HUsbPipe *pp = &s->pipe[p];

    pp->ctr = v & (PCTR_PID | PCTR_ACLRM);
    if (v & PCTR_ACLRM) {
        pipe_clear(pp);
    }
    if (v & PCTR_SQCLR) {
        pp->sqmon = false;
    }
    if (v & PCTR_SQSET) {
        pp->sqmon = true;
    }
    if (p == 0 && (v & PCTR_CCPL)) {
        s->ccpl_pending = true;
        usb_trace(s, "DCPCTR CCPL (status stage) pid=%u ctsq=%u", v & PCTR_PID, s->ctsq);
        if (s->ctsq == 2 || s->ctsq == 4 || s->ctsq == 5) {
            s->ctsq = 0;                     /* host ACKs status: back to idle */
            REG(s, R_INTSTS0) |= CTRT;
        }
    }
}

/* ---------------- 16-bit register access ---------------- */

static uint16_t reg_read16(RZA1HUsbState *s, hwaddr off)
{
    int sel = REG(s, R_PIPESEL) & 0xf;

    switch (off) {
    case R_SYSSTS0:
        return REG(s, R_SYSSTS0);       /* LNST: set by the host side (P2) */
    case R_CFIFOCTR:  return fifoctr_read(s, 0);
    case R_D0FIFOCTR: return fifoctr_read(s, 1);
    case R_D1FIFOCTR: return fifoctr_read(s, 2);
    case R_INTSTS0:   return intsts0_value(s);
    case R_DVSTCTR0:  return (REG(s, R_DVSTCTR0) & ~7) | s->rhst;
    case R_DCPCFG:    return s->pipe[0].cfg;
    case R_DCPMAXP:   return s->pipe[0].maxp;
    case R_DCPCTR:    return pipectr_read(s, 0);
    case R_PIPECFG:   return sel ? s->pipe[sel].cfg : 0;
    case R_PIPEBUF:   return sel ? s->pipe[sel].buf : 0;
    case R_PIPEMAXP:  return sel ? s->pipe[sel].maxp : 0;
    case R_PIPEPERI:  return sel ? s->pipe[sel].peri : 0;
    default:
        if (off >= R_PIPE1CTR && off <= R_PIPE1CTR + 2 * 14) {
            return pipectr_read(s, 1 + (off - R_PIPE1CTR) / 2);
        }
        return REG(s, off);
    }
}

static void reg_write16(RZA1HUsbState *s, hwaddr off, uint16_t v)
{
    int sel = REG(s, R_PIPESEL) & 0xf;

    usb_trace(s, "w16 +0x%03x = 0x%04x  lr=0x%08x", (unsigned)off, v,
              current_cpu ? ARM_CPU(current_cpu)->env.regs[14] : 0);

    switch (off) {
    case R_SYSSTS0: case R_FRMNUM: case R_USBADDR:
    case R_USBREQ: case R_USBVAL: case R_USBINDX: case R_USBLENG:
        return;                          /* read-only in function mode */
    case R_CFIFOCTR:  fifoctr_write(s, 0, v); return;
    case R_D0FIFOCTR: fifoctr_write(s, 1, v); return;
    case R_D1FIFOCTR: fifoctr_write(s, 2, v); return;
    case R_INTSTS0:
        REG(s, R_INTSTS0) &= v | ~INTSTS0_W0C;
        break;
    case R_INTSTS1:
        REG(s, R_INTSTS1) &= v | ~INTSTS1_W0C;
        break;
    case R_BRDYSTS: case R_NRDYSTS: case R_BEMPSTS:
        REG(s, off) &= v;
        break;
    case R_DCPCFG:    s->pipe[0].cfg = v;  return;
    case R_DCPMAXP:   s->pipe[0].maxp = v; return;
    case R_DCPCTR:    pipectr_write(s, 0, v); break;
    case R_PIPECFG:   if (sel) { s->pipe[sel].cfg = v; }  return;
    case R_PIPEBUF:   if (sel) { s->pipe[sel].buf = v; }  return;
    case R_PIPEMAXP:  if (sel) { s->pipe[sel].maxp = v; } return;
    case R_PIPEPERI:  if (sel) { s->pipe[sel].peri = v; } return;
    default:
        if (off >= R_PIPE1CTR && off <= R_PIPE1CTR + 2 * 14) {
            pipectr_write(s, 1 + (off - R_PIPE1CTR) / 2, v);
            break;
        }
        REG(s, off) = v;
        break;
    }
    usb_update_irq(s);
}

static int fifo_port_of(hwaddr off)
{
    int i;

    for (i = 0; i < 3; i++) {
        if (off >= port_data[i] && off < port_data[i] + 4) {
            return i;
        }
    }
    return -1;
}

static uint64_t rza1h_usb_read(void *opaque, hwaddr offset, unsigned size)
{
    RZA1HUsbState *s = RZA1H_USB(opaque);
    int port = fifo_port_of(offset);
    uint64_t val = 0;
    unsigned i;

    if (port >= 0) {
        return fifo_read(s, port, size);
    }
    /* Split into aligned halfwords; return the requested bytes. */
    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
        uint16_t h = reg_read16(s, a & ~1);
        val |= (uint64_t)((h >> ((a & 1) * 8)) & 0xff) << (i * 8);
    }
    return val;
}

static void rza1h_usb_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    RZA1HUsbState *s = RZA1H_USB(opaque);
    int port = fifo_port_of(offset);

    if (port >= 0) {
        fifo_write(s, port, value, size);
        return;
    }
    if (size == 1) {
        /* Byte write: merge with the current value. For W0C status registers
         * the current value's 1-bits mean "preserve", so this is safe. */
        hwaddr a = offset & ~1;
        uint16_t h = reg_read16(s, a);
        unsigned sh = (offset & 1) * 8;
        h = (h & ~(0xff << sh)) | ((value & 0xff) << sh);
        reg_write16(s, a, h);
    } else if (size == 2) {
        reg_write16(s, offset, value);
    } else {
        reg_write16(s, offset, value & 0xffff);
        reg_write16(s, offset + 2, value >> 16);
    }
}

static const MemoryRegionOps rza1h_usb_ops = {
    .read = rza1h_usb_read,
    .write = rza1h_usb_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* ---------------- "vbus" property (P2 attach/detach) ---------------- */

static bool usb_get_vbus(Object *obj, Error **errp)
{
    return RZA1H_USB(obj)->vbus;
}

static void usb_set_vbus(Object *obj, bool value, Error **errp)
{
    RZA1HUsbState *s = RZA1H_USB(obj);

    if (s->vbus != value) {
        s->vbus = value;
        REG(s, R_INTSTS0) |= VBINT;
        usb_update_irq(s);
    }
}

/* ---------------- virtual USB host (P2+), driven over QMP ----------------
 *
 *   qom-set /machine/usb0 host "<cmd>"     then  qom-get /machine/usb0 host
 *
 *   attach                VBUS on, line J (FS idle), VBINT
 *   detach                VBUS off, SE0, DVSQ=Powered, VBINT
 *   reset                 bus reset: DVSQ=Default, RHST=FS, USBADDR=0, DVST
 *   setup RT RQ VAL IDX LEN   (hex) SETUP packet on EP0. SET_ADDRESS is handled
 *                         by the SIE (USBADDR, DVSQ=Address, DVST; no VALID).
 *                         Others: USBREQ..USBLENG, CTSQ by direction, VALID|CTRT.
 *   in N                  host IN on pipe N: returns the committed TX buffer as
 *                         hex (sets BEMPSTS bit N), or NAK if nothing committed.
 *   out N HEX             host OUT on pipe N: fills the RX buffer, sets BRDYSTS bit N.
 *   status                control transfer: host enters status stage
 *                         (CTSQ 1->2 or 3->4, CTRT). Firmware CCPL then finishes it.
 *
 * The getter returns "<result> | dvsq=.. ctsq=.. addr=.. ccpl=.. intsts0=....".
 */

/* SYSSTS0.LNST / DVSTCTR0.RHST model state */
#define LNST_SE0 0
#define LNST_J   1
#define RHST_FS  2

static void usb_set_result(RZA1HUsbState *s, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);
static void usb_set_result(RZA1HUsbState *s, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s->host_result, sizeof(s->host_result), fmt, ap);
    va_end(ap);
    usb_trace(s, "host: %s", s->host_result);
}

static void host_cmd(RZA1HUsbState *s, const char *cmd)
{
    unsigned rt, rq, val, idx, len, n;
    char hex[1100];
    int p;

    if (!strcmp(cmd, "attach")) {
        s->vbus = true;
        REG(s, R_SYSSTS0) = LNST_J;
        REG(s, R_INTSTS0) |= VBINT;
        usb_set_result(s, "attached");
    } else if (!strcmp(cmd, "detach")) {
        s->vbus = false;
        REG(s, R_SYSSTS0) = LNST_SE0;
        s->dvsq = 0;
        s->rhst = 0;
        REG(s, R_INTSTS0) |= VBINT | DVST;
        usb_set_result(s, "detached");
    } else if (!strcmp(cmd, "reset")) {
        for (p = 0; p < USB_NPIPES; p++) {
            pipe_clear(&s->pipe[p]);
        }
        REG(s, R_SYSSTS0) = LNST_J;
        REG(s, R_USBADDR) = 0;
        s->rhst = RHST_FS;
        s->dvsq = 1;                         /* Default */
        s->ctsq = 0;
        s->ccpl_pending = false;
        s->pipe[0].ctr &= ~PCTR_PID;         /* DCP back to NAK */
        REG(s, R_INTSTS0) |= DVST;
        usb_set_result(s, "bus reset -> Default, FS");
    } else if (sscanf(cmd, "setup %x %x %x %x %x", &rt, &rq, &val, &idx, &len) == 5) {
        pipe_clear(&s->pipe[0]);
        s->ccpl_pending = false;
        /* r8a66597 SIE: a SETUP token forces DCPCTR.PID to NAK. The firmware's DCP
         * write routine (FUN_2024889c) refuses to start unless PID == NAK. */
        s->pipe[0].ctr &= ~PCTR_PID;
        s->pipe[0].sqmon = true;             /* data stage starts with DATA1 */
        if (rt == 0x00 && rq == 0x05) {      /* SET_ADDRESS: SIE handles it */
            REG(s, R_USBADDR) = val & 0x7f;
            s->dvsq = 2;                     /* Address */
            s->ctsq = 0;
            REG(s, R_INTSTS0) |= DVST;
            usb_set_result(s, "SET_ADDRESS %u (SIE)", val & 0x7f);
        } else {
            REG(s, R_USBREQ) = (rq << 8) | (rt & 0xff);
            REG(s, R_USBVAL) = val;
            REG(s, R_USBINDX) = idx;
            REG(s, R_USBLENG) = len;
            s->ctsq = !len ? 5 : (rt & 0x80) ? 1 : 3;   /* WRND / RDDS / WRDS */
            if (rt == 0x00 && rq == 0x09) {  /* SET_CONFIGURATION: SIE tracks it */
                s->dvsq = val ? 3 : 2;
                REG(s, R_INTSTS0) |= DVST;
            }
            REG(s, R_INTSTS0) |= VALID | CTRT;
            usb_set_result(s, "setup %02x %02x %04x %04x %04x ctsq=%u",
                           rt, rq, val, idx, len, s->ctsq);
        }
    } else if (sscanf(cmd, "in %u", &n) == 1 && n < USB_NPIPES) {
        RZA1HUsbPipe *pp = &s->pipe[n];
        unsigned i;
        if (!pp->txready) {
            usb_set_result(s, "in %u NAK (len %u uncommitted)", n, pp->len);
        } else {
            for (i = 0; i < pp->len && i < 512; i++) {
                snprintf(hex + 2 * i, 3, "%02x", pp->data[i]);
            }
            hex[2 * i] = 0;
            usb_set_result(s, "in %u len %u: %s", n, pp->len, hex);
            pipe_clear(pp);
            REG(s, R_BEMPSTS) |= 1u << n;
        }
    } else if (sscanf(cmd, "out %u %1099s", &n, hex) == 2 && n < USB_NPIPES) {
        RZA1HUsbPipe *pp = &s->pipe[n];
        unsigned i, b;
        pipe_clear(pp);
        for (i = 0; hex[2 * i] && hex[2 * i + 1] && i < USB_PIPE_BYTES; i++) {
            sscanf(hex + 2 * i, "%2x", &b);
            pp->data[i] = b;
        }
        pp->len = i;
        /* Transaction counter (PIPEnTRE.TRENB, PIPEnTRN; pipes 1-5 at 0x90 + 4(n-1)).
         * The CDC read set-up arms TRN = packets expected; the SIE counts received
         * packets down and a short packet ends the transfer. The ISR (FUN_20246d94)
         * only posts "bulk OUT complete" when TRN reads 0 and FRDY is clear. */
        if (n >= 1 && n <= 5 && (REG(s, 0x90 + 4 * (n - 1)) & 0x0200)) {
            hwaddr trn_off = 0x92 + 4 * (n - 1);
            uint16_t mp = pipe_maxp(s, n);
            uint16_t pkts = i ? (i + mp - 1) / mp : 1;
            uint16_t trn = REG(s, trn_off);
            trn = trn > pkts ? trn - pkts : 0;
            if (i % mp) {
                trn = 0;                     /* short packet terminates the transfer */
            }
            REG(s, trn_off) = trn;
        }
        REG(s, R_BRDYSTS) |= 1u << n;
        usb_set_result(s, "out %u len %u", n, i);
    } else if (!strcmp(cmd, "status")) {
        if (s->ctsq == 1 || s->ctsq == 3) {
            s->ctsq++;
            REG(s, R_INTSTS0) |= CTRT;
        }
        /* The firmware arms CCPL during the data stage (DCPCTR=0x8045); the SIE
         * then ACKs the status stage on arrival and returns to idle. */
        if (s->ccpl_pending && (s->ctsq == 2 || s->ctsq == 4)) {
            s->ctsq = 0;
            REG(s, R_INTSTS0) |= CTRT;
        }
        usb_set_result(s, "status stage ctsq=%u", s->ctsq);
    } else {
        usb_set_result(s, "unknown host cmd '%s'", cmd);
    }
    usb_update_irq(s);
}

static char *usb_get_host(Object *obj, Error **errp)
{
    RZA1HUsbState *s = RZA1H_USB(obj);

    GString *g = g_string_new(NULL);
    int p;

    g_string_printf(g, "%s | dvsq=%u ctsq=%u addr=%u ccpl=%d intsts0=0x%04x "
                    "brdyenb=0x%04x bempenb=0x%04x pipes:", s->host_result, s->dvsq,
                    s->ctsq, REG(s, R_USBADDR), s->ccpl_pending, intsts0_value(s),
                    REG(s, R_BRDYENB), REG(s, R_BEMPENB));
    for (p = 0; p < 8; p++) {
        RZA1HUsbPipe *pp = &s->pipe[p];
        g_string_append_printf(g, " %d:%u/%u%s%s", p, pp->pos, pp->len,
                               pp->txready ? "T" : "", (pp->ctr & 3) == 1 ? "B" : "");
    }
    return g_string_free(g, false);
}

static void usb_set_host(Object *obj, const char *value, Error **errp)
{
    host_cmd(RZA1H_USB(obj), value);
}

/* ---------------- lifecycle ---------------- */

static void rza1h_usb_reset(DeviceState *dev)
{
    RZA1HUsbState *s = RZA1H_USB(dev);
    int p;

    memset(s->r, 0, sizeof(s->r));
    for (p = 0; p < USB_NPIPES; p++) {
        RZA1HUsbPipe *pp = &s->pipe[p];
        pp->cfg = pp->buf = pp->peri = pp->ctr = 0;
        pp->maxp = 0x0040;
        pp->sqmon = false;
        pipe_clear(pp);
    }
    s->dvsq = 0;          /* Powered */
    s->ctsq = 0;          /* idle/setup stage */
    s->ccpl_pending = false;
    s->rhst = 0;
    s->host_result[0] = 0;
    /* vbus keeps its property value (default true) across reset */
    usb_update_irq(s);
}

static void rza1h_usb_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    RZA1HUsbState *s = RZA1H_USB(obj);
    const char *t = getenv("RZA1H_USB_TRACE");

    memory_region_init_io(&s->iomem, obj, &rza1h_usb_ops, s,
                          TYPE_RZA1H_USB, RZA1H_USB_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);

    s->vbus = true;
    s->trace_left = t ? atoi(t) : 0;
    object_property_add_bool(obj, "vbus", usb_get_vbus, usb_set_vbus);
    object_property_add_str(obj, "host", usb_get_host, usb_set_host);
}

static void rza1h_usb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, rza1h_usb_reset);
}

static const TypeInfo rza1h_usb_info = {
    .name          = TYPE_RZA1H_USB,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HUsbState),
    .instance_init = rza1h_usb_init,
    .class_init    = rza1h_usb_class_init,
};

static void rza1h_usb_register_types(void)
{
    type_register_static(&rza1h_usb_info);
}

type_init(rza1h_usb_register_types)
