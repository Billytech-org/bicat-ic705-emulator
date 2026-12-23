/* SPDX-License-Identifier: MIT */
/*
 * RZ/A1H DMAC bank 1 (channels 8-15, 0xE8200400-0xE82007FF) for the IC-705.
 * [IC-705 machine adaptation #12]
 *
 * The 7300-derived dmac.c models channels 0-7 (one 0x400 window). The 705 also uses
 * bank-1 channels. First one found: on CI-V power-on (18 01) FUN_2011f254 clocks a
 * serial frame into the RF/PA shift registers by DMA-ing a word buffer to GPIO PSR6
 * (P6_0/1/2/5) on DMAC ch10, paced by MTU2 ch2 (FUN_2011ebbc), then spins until the
 * DMA-end path clears its busy flag (0x20380b58+4). With no ch10 the power-on hung.
 *
 * Channel n register window at 0x40*(n-8):
 *   0x00 N0SA  0x04 N0DA  0x08 N0TB  0x0c N1SA  0x10 N1DA  0x14 N1TB
 *   0x18 CRSA  0x1c CRDA  0x20 CRTB  0x24 CHSTAT 0x28 CHCTRL 0x2c CHCFG ...
 * CHCTRL (write-only command bits, reads 0): SETEN bit0, CLREN 1, STG 2, SWRST 3,
 *   CLRRQ 4, CLREND 5, CLRTC 6, SETSUS 8, CLRSUS 9.
 * CHSTAT: EN bit0, END bit6, TC bit7(... kept simple: EN, END).
 * CHCFG: SDS [15:12], DDS [19:16] (0=1B,1=2B,2=4B), SAD bit20 / DAD bit21 (1 = fixed),
 *   DEM bit24 (mask DMA-end interrupt).
 *
 * Model: SETEN on an enabled channel (chmask property, default ch10 + ch13 [#19]) copies N0TB
 * bytes N0SA -> N0DA through the system address space, unit = max(SDS,DDS) size,
 * honouring fixed/increment addressing, after DMAC_HI_DELAY_NS + per-unit time; then
 * CHSTAT.END is set and DMAINTn (GIC 41+n) pulses unless DEM. Other channels: SETEN
 * is logged and ignored (unchanged behaviour vs. the catch-all). Ch15 (sub-CPU SCIF3
 * TX) is deliberately excluded by default: the sub-CPU link works without it today.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "system/address-spaces.h"

#include "rz_a1h.h"
#include "rza1h_debug.h"

#define TYPE_RZA1H_DMAC_HI "rza1h-dmac-hi"
OBJECT_DECLARE_SIMPLE_TYPE(RZA1HDmacHiState, RZA1H_DMAC_HI)

#define DMAC_HI_NCH       8          /* channels 8..15 */
#define DMAC_HI_SIZE      0x400
#define DMAC_HI_DELAY_NS  20000      /* 20 us setup */
#define DMAC_HI_UNIT_NS   500        /* per transferred unit (MTU2-paced in reality) */

#define R_N0SA   0x00
#define R_N0DA   0x04
#define R_N0TB   0x08
#define R_CHSTAT 0x24
#define R_CHCTRL 0x28
#define R_CHCFG  0x2c

#define CHCTRL_SETEN  (1u << 0)
#define CHCTRL_CLREN  (1u << 1)
#define CHCTRL_SWRST  (1u << 3)
#define CHCTRL_CLREND (1u << 5)
#define CHSTAT_EN     (1u << 0)
#define CHSTAT_END    (1u << 6)
#define CHCFG_DEM     (1u << 24)

struct RZA1HDmacHiState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq[DMAC_HI_NCH];
    QEMUTimer *timer[DMAC_HI_NCH];
    uint32_t regs[DMAC_HI_SIZE / 4];
    uint32_t chstat[DMAC_HI_NCH];
    uint32_t chmask;                 /* bit n = channel n (8..15) performs transfers */
};

#define CHREG(s, c, off) ((s)->regs[((c) * 0x40 + (off)) / 4])

static unsigned unit_bytes(uint32_t field)
{
    switch (field & 0xf) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 4;
    default: return 4;
    }
}

typedef struct { RZA1HDmacHiState *s; int c; } DmacHiCtx;
static DmacHiCtx dmac_hi_ctx[DMAC_HI_NCH];

static void dmac_hi_run(RZA1HDmacHiState *s, int c)
{
    uint32_t cfg = CHREG(s, c, R_CHCFG);
    uint32_t sa = CHREG(s, c, R_N0SA), da = CHREG(s, c, R_N0DA), tb = CHREG(s, c, R_N0TB);
    unsigned u = MAX(unit_bytes(cfg >> 12), unit_bytes(cfg >> 16));
    bool sfix = cfg & (1u << 20), dfix = cfg & (1u << 21);
    uint8_t buf[4];
    uint32_t done;

    for (done = 0; done + u <= tb; done += u) {
        address_space_read(&address_space_memory, sa, MEMTXATTRS_UNSPECIFIED, buf, u);
        address_space_write(&address_space_memory, da, MEMTXATTRS_UNSPECIFIED, buf, u);
        if (!sfix) {
            sa += u;
        }
        if (!dfix) {
            da += u;
        }
    }
    rza1h_debug("dmachi", "ch%d moved %u bytes (%u-byte units) %08x -> %08x%s",
                c + 8, done, u, CHREG(s, c, R_N0SA), CHREG(s, c, R_N0DA),
                dfix ? " (dst fixed)" : "");
}

static void dmac_hi_complete(void *opaque)
{
    DmacHiCtx *x = opaque;
    RZA1HDmacHiState *s = x->s;
    int c = x->c;

    dmac_hi_run(s, c);
    /* END: bit 6 per the 7300 model's reading; the 705 DSP-link parser (FUN_201fff08) polls
     * ch13's CHSTAT for 0x20, so set bit 5 too. */
    s->chstat[c] = (s->chstat[c] & ~CHSTAT_EN) | CHSTAT_END | 0x20;
    if (!(CHREG(s, c, R_CHCFG) & CHCFG_DEM)) {
        qemu_irq_pulse(s->irq[c]);
    }
}

static uint64_t dmac_hi_read(void *opaque, hwaddr off, unsigned size)
{
    RZA1HDmacHiState *s = RZA1H_DMAC_HI(opaque);
    int c = off / 0x40;
    hwaddr r = off % 0x40;
    uint32_t v;

    if (off >= DMAC_HI_NCH * 0x40) {
        v = s->regs[off / 4];
    } else if (r == R_CHSTAT) {
        v = s->chstat[c];
    } else if (r == R_CHCTRL) {
        v = 0;
    } else {
        v = CHREG(s, c, r & ~3);
    }
    return extract64(v, (off & 3) * 8, size * 8);
}

static void dmac_hi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    RZA1HDmacHiState *s = RZA1H_DMAC_HI(opaque);
    int c = off / 0x40;
    hwaddr r = off % 0x40;

    if (size != 4) {
        uint32_t cur = s->regs[(off & ~3) / 4];
        val = deposit64(cur, (off & 3) * 8, size * 8, val);
        off &= ~3;
        r &= ~3;
    }
    if (off >= DMAC_HI_NCH * 0x40) {
        s->regs[off / 4] = val;
        return;
    }
    if (r != R_CHCTRL) {
        CHREG(s, c, r) = val;
        return;
    }
    if (val & CHCTRL_SWRST) {
        timer_del(s->timer[c]);
        s->chstat[c] = 0;
    }
    if (val & CHCTRL_CLREND) {
        s->chstat[c] &= ~CHSTAT_END;
    }
    if (val & CHCTRL_CLREN) {
        timer_del(s->timer[c]);
        s->chstat[c] &= ~CHSTAT_EN;
    }
    if (val & CHCTRL_SETEN) {
        if (!(s->chmask & (1u << (c + 8)))) {
            rza1h_debug("dmachi", "ch%d SETEN ignored (not in chmask)", c + 8);
            return;
        }
        uint32_t tb = CHREG(s, c, R_N0TB);
        unsigned u = MAX(unit_bytes(CHREG(s, c, R_CHCFG) >> 12),
                         unit_bytes(CHREG(s, c, R_CHCFG) >> 16));
        s->chstat[c] = (s->chstat[c] | CHSTAT_EN) & ~CHSTAT_END;
        timer_mod(s->timer[c], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  DMAC_HI_DELAY_NS + (int64_t)(tb / u) * DMAC_HI_UNIT_NS);
    }
}

static const MemoryRegionOps dmac_hi_ops = {
    .read = dmac_hi_read,
    .write = dmac_hi_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void dmac_hi_reset(DeviceState *dev)
{
    RZA1HDmacHiState *s = RZA1H_DMAC_HI(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->chstat, 0, sizeof(s->chstat));
    for (int c = 0; c < DMAC_HI_NCH; c++) {
        timer_del(s->timer[c]);
    }
}

static void dmac_hi_init(Object *obj)
{
    RZA1HDmacHiState *s = RZA1H_DMAC_HI(obj);

    memory_region_init_io(&s->iomem, obj, &dmac_hi_ops, s, TYPE_RZA1H_DMAC_HI, DMAC_HI_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int c = 0; c < DMAC_HI_NCH; c++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[c]);
        dmac_hi_ctx[c].s = s;
        dmac_hi_ctx[c].c = c;
        s->timer[c] = timer_new_ns(QEMU_CLOCK_VIRTUAL, dmac_hi_complete, &dmac_hi_ctx[c]);
    }
}

static const Property dmac_hi_props[] = {
    DEFINE_PROP_UINT32("chmask", RZA1HDmacHiState, chmask, (1u << 10) | (1u << 13)),
};

static void dmac_hi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, dmac_hi_reset);
    device_class_set_props(dc, dmac_hi_props);
}

static const TypeInfo dmac_hi_info = {
    .name          = TYPE_RZA1H_DMAC_HI,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HDmacHiState),
    .instance_init = dmac_hi_init,
    .class_init    = dmac_hi_class_init,
};

static void dmac_hi_register_types(void)
{
    type_register_static(&dmac_hi_info);
}

type_init(dmac_hi_register_types)
