/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Our own model of the ARM GIC as the rz-a1h machine uses it: one CPU interface, no security extensions,
 * architecture revision 1 (PL390 / GIC-390), properties "num-cpu" (must be 1), "num-irq" and
 * "num-priority-bits". The behaviour follows QEMU's arm_gic device in that configuration (the QEMU machine
 * runs on it), so that the web engine and qemu-system-arm see the same interrupt order:
 *  - SPIs are level-sensitive after reset (ICFGR), SGIs edge; a level-sensitive line counts as pending while
 *    it is high, an edge latches the pending bit; raising a disabled level line does not latch.
 *  - IAR returns the enabled, pending, not active interrupt with the lowest priority value (lowest ID on a
 *    tie) if it is below PMR and below the running priority, else 1023; it activates the interrupt and
 *    clears its pending latch.
 *  - Active priorities are kept as QEMU does (bit = group priority >> 1, BPR masks the group priority);
 *    EOIR drops the highest active priority and deactivates the interrupt named.
 *  - Priorities keep num-priority-bits bits (the RZ/A1H has 5).
 * Distributor: 0x1000 bytes, CPU interface: 0x100 bytes (sysbus MMIO 0 and 1); output IRQ 0 = CPU IRQ.
 * GPIO input n = interrupt ID 32 + n (QEMU's numbering for SPIs).
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/intc/arm_gic.h"

#define GIC_MAXIRQ 1020
#define GIC_INTERNAL 32
#define GIC_NR_SGIS 16

typedef struct LiteGic {
    SysBusDevice parent_obj;
    MemoryRegion dist, cpu;
    qemu_irq irq;
    uint32_t num_cpu, num_irq, n_prio_bits;

    uint32_t ctlr, cpu_ctlr, pmr, bpr, running_priority, current_pending;
    uint32_t apr[4];
    uint8_t enabled[GIC_MAXIRQ], pending[GIC_MAXIRQ], active[GIC_MAXIRQ], level[GIC_MAXIRQ], edge[GIC_MAXIRQ];
    uint8_t prio[GIC_MAXIRQ];
    uint8_t sgi_src[GIC_NR_SGIS];
} LiteGic;

#define LITE_GIC(obj) ((LiteGic *)(obj))

static uint32_t prio_mask(LiteGic *s) { return (~0u << (8 - s->n_prio_bits)) & 0xff; }

static int is_pending(LiteGic *s, int irq)
{
    return s->pending[irq] || (!s->edge[irq] && s->level[irq]);
}

static void gic_update(LiteGic *s)
{
    int irq, best = 1023, best_prio = 0x100, lvl = 0;
    s->current_pending = 1023;
    if (!(s->ctlr & 1) || !(s->cpu_ctlr & 1)) {
        qemu_set_irq(s->irq, 0);
        return;
    }
    for (irq = 0; irq < (int)s->num_irq; irq++) {
        if (s->enabled[irq] && is_pending(s, irq) && !s->active[irq] && s->prio[irq] < best_prio) {
            best_prio = s->prio[irq];
            best = irq;
        }
    }
    if (best_prio < (int)s->pmr) {
        s->current_pending = best;
        if (best_prio < (int)s->running_priority)
            lvl = 1;
    }
    qemu_set_irq(s->irq, lvl);
}

static void gic_set_irq(void *opaque, int n, int level)
{
    LiteGic *s = opaque;
    int irq = n + GIC_INTERNAL;
    if (irq >= (int)s->num_irq) return;
    level = level != 0;
    if (level == s->level[irq]) return;
    s->level[irq] = level;
    if (level && (s->edge[irq] || s->enabled[irq]))
        s->pending[irq] = 1;
    gic_update(s);
}

static int group_prio(LiteGic *s, int irq)
{
    return s->prio[irq] & (~0u << ((s->bpr & 7) + 1));
}

static uint32_t prio_from_apr(LiteGic *s)
{
    int i;
    for (i = 0; i < 4; i++)
        if (s->apr[i]) return (uint32_t)(i * 32 + __builtin_ctz(s->apr[i])) << 1;
    return 0x100;
}

static uint32_t gic_ack(LiteGic *s)
{
    int irq = s->current_pending, gp, lvl;
    uint32_t ret;
    if (irq >= GIC_MAXIRQ) return irq;
    if (s->prio[irq] >= s->running_priority) return 1023;
    gp = group_prio(s, irq);
    lvl = gp >> 1;
    s->apr[lvl / 32] |= 1u << (lvl % 32);
    s->running_priority = gp;
    s->active[irq] = 1;
    if (irq < GIC_NR_SGIS) {
        int src = s->sgi_src[irq] ? __builtin_ctz(s->sgi_src[irq]) : 0;
        s->sgi_src[irq] &= ~(1u << src);
        if (!s->sgi_src[irq]) s->pending[irq] = 0;
        ret = irq | ((src & 7) << 10);
    } else {
        s->pending[irq] = 0;
        ret = irq;
    }
    gic_update(s);
    return ret;
}

static void gic_eoi(LiteGic *s, uint32_t value)
{
    int irq = value & 0x3ff, i;
    if (irq >= (int)s->num_irq) return;
    if (!s->active[irq]) return;                     /* QEMU: EOI of an inactive interrupt is ignored */
    for (i = 0; i < 4; i++) {
        if (s->apr[i]) { s->apr[i] &= s->apr[i] - 1; break; }
    }
    s->running_priority = prio_from_apr(s);
    s->active[irq] = 0;
    gic_update(s);
}

/* ---------------------------------------------------------------- distributor */

static uint32_t dist_readb(LiteGic *s, hwaddr off)
{
    int irq, i;
    uint32_t r = 0;
    if (off < 0x100) {
        if (off == 0) return s->ctlr;
        if (off == 4) return ((s->num_irq / 32) - 1) | ((s->num_cpu - 1) << 5);
        if (off == 8) return 0x3b;
        if (off == 9) return 0x04;
        return 0;
    }
    if (off < 0x500 && off >= 0x100 && off < 0x400) {
        unsigned bank = (off - 0x100) / 0x80;              /* 0 ISENABLER 1 ICENABLER 2 ISPENDR 3 ICPENDR 4 ISACTIVER 5 ICACTIVER */
        irq = ((off - 0x100) % 0x80) * 8;
        if (irq >= (int)s->num_irq) return 0;
        for (i = 0; i < 8; i++) {
            int b = 0;
            switch (bank) {
            case 0: case 1: b = s->enabled[irq + i]; break;
            case 2: case 3: b = is_pending(s, irq + i); break;
            default: b = s->active[irq + i]; break;
            }
            r |= (uint32_t)b << i;
        }
        return r;
    }
    if (off >= 0x400 && off < 0x800) {
        irq = off - 0x400;
        return irq < (int)s->num_irq ? s->prio[irq] & prio_mask(s) : 0;
    }
    if (off >= 0x800 && off < 0xc00)
        return 0;                                            /* uniprocessor: ITARGETSR RAZ/WI */
    if (off >= 0xc00 && off < 0xf00) {
        irq = (off - 0xc00) * 4;
        if (irq >= (int)s->num_irq) return 0;
        for (i = 0; i < 4; i++)
            if (s->edge[irq + i]) r |= 2u << (i * 2);
        return r;
    }
    if (off >= 0xfe0 && off < 0x1000) {
        static const uint8_t id[] = { 0x90, 0xb3, 0x1b, 0x00, 0x0d, 0xf0, 0x05, 0xb1 };   /* PL390 / GIC v1 IDs */
        return id[((off - 0xfe0) >> 2) & 7];
    }
    return 0;
}

static void dist_writeb(LiteGic *s, hwaddr off, uint32_t v)
{
    int irq, i;
    if (off == 0) { s->ctlr = v & 1; return; }
    if (off >= 0x100 && off < 0x400) {
        unsigned bank = (off - 0x100) / 0x80;
        irq = ((off - 0x100) % 0x80) * 8;
        if (irq >= (int)s->num_irq) return;
        if (irq < GIC_NR_SGIS && bank <= 1) v = 0xff;        /* SGIs are always enabled */
        for (i = 0; i < 8; i++) {
            int n = irq + i;
            if (!(v & (1u << i)) || n >= (int)s->num_irq) continue;
            switch (bank) {
            case 0:
                s->enabled[n] = 1;
                if (!s->edge[n] && s->level[n]) s->pending[n] = 1;
                break;
            case 1:
                if (n >= GIC_NR_SGIS) s->enabled[n] = 0;
                break;
            case 2:
                if (n >= GIC_NR_SGIS) s->pending[n] = 1;
                break;
            case 3:
                if (n >= GIC_NR_SGIS) s->pending[n] = 0;
                break;
            case 4:
                s->active[n] = 1;
                break;
            default:
                s->active[n] = 0;
                break;
            }
        }
        return;
    }
    if (off >= 0x400 && off < 0x800) {
        irq = off - 0x400;
        if (irq < (int)s->num_irq) s->prio[irq] = v & prio_mask(s);
        return;
    }
    if (off >= 0xc00 && off < 0xf00) {
        irq = (off - 0xc00) * 4;
        if (irq >= (int)s->num_irq) return;
        if (irq < GIC_NR_SGIS) v |= 0xaa;
        for (i = 0; i < 4; i++)
            s->edge[irq + i] = (v >> (i * 2 + 1)) & 1;
        return;
    }
}

static uint64_t dist_read(void *opaque, hwaddr off, unsigned size)
{
    LiteGic *s = opaque;
    uint32_t r = 0;
    unsigned i;
    for (i = 0; i < size; i++) r |= dist_readb(s, off + i) << (8 * i);
    return r;
}

static void dist_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    LiteGic *s = opaque;
    unsigned i;
    if (off == 0xf00 && size == 4) {                         /* GICD_SGIR: one CPU, so every target is CPU 0 */
        int irq = v & 0xf, mode = (v >> 24) & 3;
        if (mode == 0 && !((v >> 16) & 1)) { gic_update(s); return; }
        s->pending[irq] = 1;
        s->sgi_src[irq] |= 1;
        gic_update(s);
        return;
    }
    for (i = 0; i < size; i++) dist_writeb(s, off + i, (v >> (8 * i)) & 0xff);
    gic_update(s);
}

/* ---------------------------------------------------------------- CPU interface */

static uint64_t cpu_read(void *opaque, hwaddr off, unsigned size)
{
    LiteGic *s = opaque;
    switch (off) {
    case 0x00: return s->cpu_ctlr;
    case 0x04: return s->pmr;
    case 0x08: return s->bpr;
    case 0x0c: return gic_ack(s);
    case 0x14: return s->running_priority == 0x100 ? 0xff : s->running_priority;
    case 0x18: return s->current_pending;
    case 0x1c: return s->bpr;                                 /* ABPR without groups */
    case 0xfc: return 0x0002043b;                             /* GICC_IIDR */
    default: return 0;
    }
}

static void cpu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    LiteGic *s = opaque;
    switch (off) {
    case 0x00: s->cpu_ctlr = v & 1; break;
    case 0x04: s->pmr = v & prio_mask(s); break;
    case 0x08: s->bpr = v & 7; break;
    case 0x10: gic_eoi(s, v); return;
    default: return;
    }
    gic_update(s);
}

static const MemoryRegionOps dist_ops = {
    .read = dist_read, .write = dist_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps cpu_ops = {
    .read = cpu_read, .write = cpu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void gic_reset(DeviceState *dev)
{
    LiteGic *s = LITE_GIC(dev);
    int i;
    s->ctlr = s->cpu_ctlr = s->pmr = s->bpr = 0;
    s->running_priority = 0x100;
    s->current_pending = 1023;
    memset(s->apr, 0, sizeof(s->apr));
    memset(s->enabled, 0, sizeof(s->enabled));
    memset(s->pending, 0, sizeof(s->pending));
    memset(s->active, 0, sizeof(s->active));
    memset(s->prio, 0, sizeof(s->prio));
    memset(s->edge, 0, sizeof(s->edge));
    memset(s->sgi_src, 0, sizeof(s->sgi_src));
    for (i = 0; i < GIC_NR_SGIS; i++) { s->enabled[i] = 1; s->edge[i] = 1; }
    qemu_set_irq(s->irq, 0);
}

static void gic_realize(DeviceState *dev, Error **errp)
{
    LiteGic *s = LITE_GIC(dev);
    if (s->num_cpu != 1 || s->num_irq > GIC_MAXIRQ || s->num_irq < GIC_INTERNAL || s->n_prio_bits < 4 || s->n_prio_bits > 8) {
        error_setg(errp, "arm_gic (lite): one CPU, 32..1020 interrupts, 4..8 priority bits");
        return;
    }
    memory_region_init_io(&s->dist, OBJECT(s), &dist_ops, s, "gic_dist", 0x1000);
    memory_region_init_io(&s->cpu, OBJECT(s), &cpu_ops, s, "gic_cpu", 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->dist);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->cpu);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
    qdev_init_gpio_in(dev, gic_set_irq, s->num_irq - GIC_INTERNAL);
    gic_reset(dev);
}

static const Property gic_props[] = {
    DEFINE_PROP_UINT32("num-cpu", LiteGic, num_cpu, 1),
    DEFINE_PROP_UINT32("num-irq", LiteGic, num_irq, 32),
    DEFINE_PROP_UINT32("num-priority-bits", LiteGic, n_prio_bits, 8),
};

static void gic_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = gic_realize;
    device_class_set_legacy_reset(dc, gic_reset);
    device_class_set_props(dc, gic_props);
}

static const TypeInfo gic_info = {
    .name = TYPE_ARM_GIC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(LiteGic),
    .class_init = gic_class_init,
};

static void gic_register(void) { type_register_static(&gic_info); }
type_init(gic_register)
