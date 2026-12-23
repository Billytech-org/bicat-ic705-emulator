/* SPDX-License-Identifier: MIT */
/*
 * IC-705 main-DSP SPI link on RSPI0 (0xE800C800) -- the DSP side.
 * [IC-705 machine adaptation #19]
 *
 * Protocol (firmware E140, see emulator/poweron/README.md "DSP link"):
 *  - Poll: FUN_201ffa28 writes SPCR = 0xE8 and one byte (0xFF) to SPDR0. The byte the DSP
 *    clocks back is its status: 0xFF = nothing to send, 1..0x2D = length of the message it
 *    wants to send. The SPRI0 ISR (FUN_201ffa44, GIC 271) reads it.
 *  - Burst: on a length, the ISR programs DMAC ch5 (SPDR0 -> RAM 0x205da160, RX) and ch13
 *    (RAM -> SPDR0, the CPU's pending command bytes, TX) for `len` bytes and sets SPCR=0xE8.
 *    DMAINT5 (FUN_201fff08) then parses: msg[0] = type, msg[len-1] must be 0xFF; the type
 *    must match its fixed length (FUN_201ffe0c: type 0 -> 0x16, 4 -> 0x2C, ...); dispatch in
 *    FUN_201ffc0c, consumers in FUN_20202128.
 *  - Type 0 (len 0x16): 20 data bytes; FUN_20202128 copies data 8..11 to the version table
 *    0x203e1b30+0x37, which FUN_200799d8 requires to be "1.41" (the DV DSP version) --
 *    otherwise the "DV DSP firmware is wrong" popup.
 *
 * Model (v2): the DSP's output is a byte STREAM -- [len, msg bytes...] per queued message,
 * 0xFF when idle -- because the firmware's parser accepts lengths/messages anywhere in the RX
 * data and splits messages across transfers (FUN_201fff08). Every SPDR read pops the next
 * stream byte (independent of which DMA, ch5 RX or ch13 TX, the emulator runs first).
 * A poll = exactly one CPU write to SPDR after an SPCR write; DMA TX bursts write several bytes
 * at once. Each write arms a 2 us check: if exactly one byte was written and SPCR.SPRIE is set,
 * SPRI0 is raised so the poll ISR (FUN_201ffa44) reads the status byte.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"

#include "rz_a1h.h"
#include "rza1h_debug.h"

#define TYPE_RZA1H_DSPLINK "rza1h-dsp-link"
OBJECT_DECLARE_SIMPLE_TYPE(RZA1HDspLinkState, RZA1H_DSPLINK)

#define DSPLINK_SIZE  0x24
#define R_SPCR        0x00
#define R_SPSR        0x03
#define R_SPDR        0x04
#define SPCR_SPRIE    0x80
#define SPSR_SPRF     0x80
#define SPSR_TEND     0x40
#define SPSR_SPTEF    0x20

struct RZA1HDspLinkState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;                 /* SPRI0, GIC 271 */
    QEMUTimer *poll_timer;
    uint8_t regs[DSPLINK_SIZE];
    uint8_t stream[512];          /* DSP -> CPU byte stream */
    int shead, scount;
    int writes;                   /* SPDR writes since the last SPCR write / poll check */
    uint8_t txbuf[64];            /* CPU -> DSP bytes of the current burst (debug log) */
    int txlen;
    bool spri;                    /* poll answer pending (SPRI0 asserted) */
    uint32_t delivered;           /* stream bytes popped (debug) */
};

static void dsplink_update_irq(RZA1HDspLinkState *s)
{
    qemu_set_irq(s->irq, s->spri && (s->regs[R_SPCR] & SPCR_SPRIE));
}

static void dsplink_push(RZA1HDspLinkState *s, const uint8_t *b, int len)
{
    for (int i = 0; i < len && s->scount < (int)sizeof(s->stream); i++) {
        s->stream[(s->shead + s->scount++) % sizeof(s->stream)] = b[i];
    }
}

static void dsplink_queue_msg(RZA1HDspLinkState *s, const uint8_t *msg, int len)
{
    uint8_t l = len;
    dsplink_push(s, &l, 1);
    dsplink_push(s, msg, len);
}

static int dsplink_pop(RZA1HDspLinkState *s)
{
    if (!s->scount) {
        return 0xff;
    }
    uint8_t b = s->stream[s->shead];
    s->shead = (s->shead + 1) % sizeof(s->stream);
    s->scount--;
    if (++s->delivered <= 64) {
        rza1h_debug("dsplink", "rx byte %02x (%d left)", b, s->scount);
    }
    return b;
}

static void dsplink_seed(RZA1HDspLinkState *s)
{
    /* Type 0 (len 0x16): 20 data bytes, then 0xFF. Data 8..11 -> version table +0x37 =
     * DV DSP version, which FUN_200799d8 requires to be "1.41". */
    uint8_t m[0x16] = { 0x00 };
    memcpy(&m[1 + 8], "1.41", 4);
    memcpy(&m[1 + 12], "    ", 4);
    m[0x15] = 0xff;
    dsplink_queue_msg(s, m, sizeof(m));
}

static void dsplink_poll_check(void *opaque)
{
    RZA1HDspLinkState *s = opaque;

    if (s->writes == 1) {
        s->spri = true;               /* single-byte poll: answer via SPRI0 */
        dsplink_update_irq(s);
    } else if (s->txlen > 1) {
        char hex[3 * 64 + 1];
        int n = 0;
        for (int i = 0; i < s->txlen; i++) {
            n += snprintf(hex + n, sizeof(hex) - n, "%02x ", s->txbuf[i]);
        }
        rza1h_debug("dsptx", "CPU->DSP %d bytes: %s", s->txlen, hex);
    }
    s->writes = 0;
    s->txlen = 0;
}

static uint64_t dsplink_read(void *opaque, hwaddr off, unsigned size)
{
    RZA1HDspLinkState *s = opaque;
    uint64_t v = 0;

    if (off == R_SPSR) {
        return SPSR_TEND | SPSR_SPTEF | (s->spri ? SPSR_SPRF : 0);
    }
    if (off == R_SPDR) {
        if (s->spri) {
            s->spri = false;
            dsplink_update_irq(s);
        }
        for (unsigned i = 0; i < size; i++) {
            v |= (uint64_t)dsplink_pop(s) << (8 * i);
        }
        return v;
    }
    if (off + size <= DSPLINK_SIZE) {
        memcpy(&v, &s->regs[off], size);
    }
    return v;
}

static void dsplink_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    RZA1HDspLinkState *s = opaque;

    if (off == R_SPDR) {
        s->writes++;
        if (s->txlen < (int)sizeof(s->txbuf)) {
            s->txbuf[s->txlen++] = val & 0xff;
        }
        timer_mod(s->poll_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2000);
        return;
    }
    if (off + size <= DSPLINK_SIZE) {
        memcpy(&s->regs[off], &val, size);
    }
    if (off == R_SPCR) {
        s->writes = 0;
        dsplink_update_irq(s);
    }
}

static const MemoryRegionOps dsplink_ops = {
    .read = dsplink_read,
    .write = dsplink_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void dsplink_reset(DeviceState *dev)
{
    RZA1HDspLinkState *s = RZA1H_DSPLINK(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->shead = s->scount = 0;
    s->writes = 0;
    s->spri = false;
    s->delivered = 0;
    timer_del(s->poll_timer);
    dsplink_seed(s);
    qemu_set_irq(s->irq, 0);
}

static void dsplink_init(Object *obj)
{
    RZA1HDspLinkState *s = RZA1H_DSPLINK(obj);

    memory_region_init_io(&s->iomem, obj, &dsplink_ops, s, TYPE_RZA1H_DSPLINK, DSPLINK_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsplink_poll_check, s);
}

static void dsplink_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), dsplink_reset);
}

static const TypeInfo dsplink_info = {
    .name          = TYPE_RZA1H_DSPLINK,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HDspLinkState),
    .instance_init = dsplink_init,
    .class_init    = dsplink_class_init,
};

static void dsplink_register_types(void)
{
    type_register_static(&dsplink_info);
}

type_init(dsplink_register_types)
