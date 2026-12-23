/* SPDX-License-Identifier: MIT */
/*
 * IC-705 DSP control over RSPI3 (0xE800E000) + DSP "ready" line P7_7.
 * [IC-705 machine adaptation #16]
 *
 * FUN_20119520(mode, run) (called during CI-V power-on, FUN_2011d3e0) writes a control
 * frame to an SPI device on RSPI3: SPCR = 0xE8, then SPDR bytes 02 00 00 XX with
 * XX = run<<7 | mode<<4. It is used as a DSP reset/run control:
 *   FUN_20119520(1)    -> XX=0x10, firmware then waits for P7_7 LOW  (DSP held in reset)
 *   FUN_20119520(2, 1) -> XX=0xA0, firmware then waits for P7_7 HIGH (DSP booted, ready)
 * (the DSP boots from SPI flash, set up by FUN_2011d1d4 / FUN_2011cf84 over RSPI4).
 *
 * Model: an RSPI-compatible register window (SPSR TEND|SPTEF always set, like rspi2.c);
 * SPCR writes start a new frame; every 4th SPDR byte completes it, and P7_7 is set to the
 * run bit DSP_CTL_BOOT_NS later (the DSP's boot time) via /machine/gpio "pin".
 * The DSP's own SPI protocol (RSPI0 + DMA ch5/ch13) is not modelled here.
 *
 * Version query (2026-11-23): FUN_201195b0(dev, part, dst) sends the frame
 * E0 00 00 (dev<<1|part); the device raises P7_6 ("data ready", also TINT 0x209); the
 * firmware then clocks FF FF FF FF (FUN_20118e38, state 6) and the SPRI3 ISR assembles the
 * received bytes MSB-first into a reply word. Reply 0xF? CC BB AA -> FUN_2011955c writes
 * "C.BA" + two digits (bits 24..27) to dst. FUN_200799d8 then requires
 * dev0 (+0x10) == "3.06", dev1 (+0x1D) == "3.00", dev2 (+0x2A) == "3.00" (E140 firmware),
 * else it raises the "DSP/FPGA firmware is wrong" popup.
 *
 * S-meter (IC-705 #25, 2026-11-23): the same reply path carries the receiver meter. The SPRI3
 * ISR (FUN_2011913c, state 6) hands each reply word to FUN_20118fa4, which stores it in the
 * reply table 0x20498770 + 4*(word>>28) (type 9 is folded into 1). For type 1:
 *   bits 31..28 = 1 (9 = same + "busy" flag bit 31 -> +0x378)
 *   bits 27..26 = sub; sub 2 pushes bits 7..0 into a 10-entry smoothing ring (seq in bits 15..8)
 *   bits 25..16 = raw S-meter level, 0..0x3FF
 * FUN_2011e024 copies (word>>16)&0x3FF to 0x203e1b30+0x376, FUN_200b45cc maps it through a
 * table to 0..0x438D, and FUN_200b5c08 scales that to 0..255 for CI-V 15 02.
 * Model: once the DSP is running, every DSP_METER_NS the device offers a type-1 word with the
 * raw level from the `smeter` QOM property (qom-set /machine/dspctl smeter N), raising P7_6
 * like any other reply; a pending query reply is never overwritten.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"

#include "rz_a1h.h"
#include "rza1h_debug.h"

#define TYPE_RZA1H_DSPCTL "rza1h-dsp-ctl"
OBJECT_DECLARE_SIMPLE_TYPE(RZA1HDspCtlState, RZA1H_DSPCTL)

#define DSPCTL_SIZE      0x24
#define R_SPCR           0x00
#define R_SPSR           0x03
#define R_SPDR           0x04
#define SPSR_TEND        (1u << 6)
#define SPSR_SPTEF       (1u << 5)
#define SPSR_SPRF        (1u << 7)
#define SPCR_SPRIE       (1u << 7)
#define DSP_CTL_BOOT_NS  (20 * 1000 * 1000)   /* 20 ms virtual */
#define DSP_METER_START_NS (5000LL * 1000 * 1000) /* first meter word 5 s after DSP run */
#define DSP_METER_NS     (100 * 1000 * 1000)  /* then every 100 ms */

struct RZA1HDspCtlState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    QEMUTimer *timer;
    QEMUTimer *meter_timer;      /* #25: periodic S-meter reply word */
    uint32_t smeter;             /* #25: raw S-meter level 0..0x3FF (QOM "smeter") */
    uint32_t meter_words;        /* #25: meter words offered (debug) */
    bool running;
    qemu_irq irq;                /* SPRI3 (GIC 280): receive data available */
    int rx_pending;              /* bytes "received" (full-duplex echo of the frame) */
    uint8_t rx_data[4];          /* bytes returned on SPDR reads for the last frame */
    uint32_t reply;              /* pending reply word for a version query (0 = none) */
    uint8_t regs[DSPCTL_SIZE];
    uint8_t frame[4];
    int nbytes;
    bool run_pending;
};

static void dspctl_apply(void *opaque)
{
    RZA1HDspCtlState *s = opaque;
    Object *gpio = object_resolve_path("/machine/gpio", NULL);

    if (gpio) {
        object_property_set_str(gpio, "pin", s->run_pending ? "7.7=1" : "7.7=0", NULL);
    }
    rza1h_debug("dspctl", "DSP %s -> P7_7=%d", s->run_pending ? "running (booted)" : "reset",
                s->run_pending);
    s->running = s->run_pending;
    if (s->running) {
        timer_mod(s->meter_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_METER_START_NS);
    } else {
        timer_del(s->meter_timer);
    }
}

/* P7_6 = device "data ready" (reply pending), read by FUN_20118e68 / FUN_2011913c. */
static void dspctl_set_drdy(int level)
{
    Object *gpio = object_resolve_path("/machine/gpio", NULL);

    if (gpio) {
        object_property_set_str(gpio, "pin", level ? "7.6=1" : "7.6=0", NULL);
    }
}

/* #25: offer a type-1 meter word (see file comment) when no other reply is pending. */
static void dspctl_meter(void *opaque)
{
    RZA1HDspCtlState *s = opaque;

    if (!s->running) {
        return;
    }
    if (!s->reply) {
        s->reply = 0x10000000u | ((s->smeter & 0x3ff) << 16);
        if (++s->meter_words <= 3 || (s->meter_words % 600) == 0) {
            rza1h_debug("dspctl", "meter word #%u %08x", s->meter_words, s->reply);
        }
        dspctl_set_drdy(1);
    }
    timer_mod(s->meter_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_METER_NS);
}

static void dspctl_update_irq(RZA1HDspCtlState *s)
{
    qemu_set_irq(s->irq, s->rx_pending > 0 && (s->regs[R_SPCR] & SPCR_SPRIE));
}

static uint64_t dspctl_read(void *opaque, hwaddr off, unsigned size)
{
    RZA1HDspCtlState *s = opaque;
    uint64_t v = 0;

    if (off == R_SPSR) {
        return SPSR_TEND | SPSR_SPTEF | (s->rx_pending ? SPSR_SPRF : 0);
    }
    if (off == R_SPDR) {
        /* The SPRI3 ISR (FUN_2011913c) reads the full-duplex receive bytes back. */
        if (s->rx_pending > 0) {
            uint8_t b = s->rx_data[4 - s->rx_pending];
            s->rx_pending--;
            dspctl_update_irq(s);
            return b;
        }
        return 0;
    }
    if (off + size <= DSPCTL_SIZE) {
        memcpy(&v, &s->regs[off], size);
    }
    return v;
}

static void dspctl_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    RZA1HDspCtlState *s = opaque;

    if (off == R_SPDR) {
        if (s->nbytes < 4) {
            s->frame[s->nbytes++] = val & 0xff;
        }
        if (s->nbytes == 4) {
            bool run = s->frame[3] & 0x80;
            rza1h_debug("dspctl", "frame %02x %02x %02x %02x (mode %d, run %d)",
                        s->frame[0], s->frame[1], s->frame[2], s->frame[3],
                        (s->frame[3] >> 4) & 3, run);
            /* Only control writes (opcode 0x02) change reset/run; other transactions on
             * this SPI device (e.g. an all-zero frame right after power-on) leave it. */
            if (s->frame[0] == 0x02 && run != s->run_pending) {
                s->run_pending = run;
                timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_CTL_BOOT_NS);
            }
            s->nbytes = 0;
            /* Version query / read-back (see file comment). */
            memset(s->rx_data, 0, sizeof(s->rx_data));
            if (s->frame[0] == 0xff && s->frame[1] == 0xff && s->reply) {
                s->rx_data[0] = s->reply >> 24;
                s->rx_data[1] = s->reply >> 16;
                s->rx_data[2] = s->reply >> 8;
                s->rx_data[3] = s->reply;
                rza1h_debug("dspctl", "read-back reply %08x", s->reply);
                s->reply = 0;
                dspctl_set_drdy(0);
            } else if (s->frame[0] == 0xe0) {
                static const char *ver[3] = { "306", "300", "300" };
                unsigned dev = (s->frame[3] >> 1) & 3, part = s->frame[3] & 1;
                const char *v = dev < 3 ? ver[dev] : "000";
                s->reply = 0xF0000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint8_t)v[2];
                rza1h_debug("dspctl", "version query dev %u part %u -> %08x", dev, part, s->reply);
                dspctl_set_drdy(1);
            }
            /* Frame done: 4 bytes received (full duplex) -> SPRI3, which the firmware's
             * RSPI3 receive ISR (FUN_2011913c, GIC 280) uses to advance its queue. */
            s->rx_pending = 4;
            dspctl_update_irq(s);
        }
        return;
    }
    if (off == R_SPCR) {
        s->nbytes = 0;              /* new frame */
    }
    if (off + size <= DSPCTL_SIZE) {
        memcpy(&s->regs[off], &val, size);
    }
    if (off == R_SPCR) {
        if (!(s->regs[R_SPCR] & 0x40)) {   /* SPE cleared: receive buffer flushed */
            s->rx_pending = 0;
        }
        dspctl_update_irq(s);
    }
}

static const MemoryRegionOps dspctl_ops = {
    .read = dspctl_read,
    .write = dspctl_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void dspctl_reset(DeviceState *dev)
{
    RZA1HDspCtlState *s = RZA1H_DSPCTL(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->nbytes = 0;
    s->run_pending = false;
    s->rx_pending = 0;
    s->reply = 0;
    s->running = false;
    s->meter_words = 0;
    timer_del(s->timer);
    timer_del(s->meter_timer);
    qemu_set_irq(s->irq, 0);
}

static void dspctl_init(Object *obj)
{
    RZA1HDspCtlState *s = RZA1H_DSPCTL(obj);

    memory_region_init_io(&s->iomem, obj, &dspctl_ops, s, TYPE_RZA1H_DSPCTL, DSPCTL_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dspctl_apply, s);
    s->meter_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dspctl_meter, s);
    object_property_add_uint32_ptr(obj, "smeter", &s->smeter, OBJ_PROP_FLAG_READWRITE);
}

static void dspctl_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), dspctl_reset);
}

static const TypeInfo dspctl_info = {
    .name          = TYPE_RZA1H_DSPCTL,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HDspCtlState),
    .instance_init = dspctl_init,
    .class_init    = dspctl_class_init,
};

static void dspctl_register_types(void)
{
    type_register_static(&dspctl_info);
}

type_init(dspctl_register_types)
