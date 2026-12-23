/* SPDX-License-Identifier: MIT */
/*
 * RZ/A1H GPIO/port register block -- direct C port of
 * emu/peripherals/gpio.py. See that module's own docstring for the full
 * derivation (register offsets/roles from rza1.svd and direct
 * decompilation of real body.bin code; PSR/PMSR/PMCSR/PNOT semantics are a
 * structurally well-motivated inference, not independently confirmed --
 * same caveat carried over here unchanged).
 *
 * One wide MMIO claim covering the whole PORT_BASE/IBC_BASE cluster (well
 * over a hundred registers) with an internal address decode, exactly
 * mirroring the Python module's own `_by_addr` table -- see
 * `gpio_group_table[]` below for the same (prefix, offset, valid-port-
 * range) rows as gpio.py's `_PLAIN_16`/`_SET_CLEAR_32`/`_IBC_PLAIN_16`.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "ui/input.h"

#include "rz_a1h.h"
#include "rza1h_debug.h"

OBJECT_DECLARE_SIMPLE_TYPE(RZA1HGpioState, RZA1H_GPIO)

#define NUM_PORTS 12 /* ports 0..11 */

typedef enum {
    G_NONE,
    G_P, G_PSR, G_PPR, G_PM, G_PMC, G_PFC, G_PFCE, G_PNOT, G_PMSR, G_PMCSR,
    G_PFCAE, G_SNCR, G_PIBC, G_PBDC, G_PIPC,
} RegGroup;

struct GpioGroupRow {
    RegGroup group;
    hwaddr base_offset;   /* relative to this device's own MMIO base (PORT_BASE) */
    int port_lo, port_hi; /* inclusive; SNCR uses lo=hi=-1 (no port index) */
};

/* Same rows as gpio.py's _PLAIN_16/_SET_CLEAR_32 (PORT_BASE-relative) and
 * _IBC_PLAIN_16 (IBC_BASE-relative, offset by RZA1H_GPIO_IBC_REL_OFFSET
 * here since this device covers both clusters in one MemoryRegion). */
static const struct GpioGroupRow gpio_group_table[] = {
    { G_P,     0x000, 1, 11 },
    { G_PSR,   0x100, 1, 11 },
    { G_PPR,   0x200, 0, 11 },
    { G_PM,    0x300, 1, 11 },
    { G_PMC,   0x400, 0, 11 },
    { G_PFC,   0x500, 1, 11 },
    { G_PFCE,  0x600, 1, 11 },
    { G_PNOT,  0x700, 1, 11 },
    { G_PMSR,  0x800, 1, 11 },
    { G_PMCSR, 0x900, 0, 11 },
    { G_PFCAE, 0xA00, 1, 11 },
    { G_SNCR,  0xC00, -1, -1 },
    { G_PIBC,  RZA1H_GPIO_IBC_REL_OFFSET + 0x000, 0, 11 },
    { G_PBDC,  RZA1H_GPIO_IBC_REL_OFFSET + 0x100, 1, 11 },
    { G_PIPC,  RZA1H_GPIO_IBC_REL_OFFSET + 0x200, 1, 11 },
};

struct RZA1HGpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;

    uint16_t p[NUM_PORTS];         /* P: output data latch */
    uint16_t pm[NUM_PORTS];        /* PM: direction, reset all-input (0xffff) */
    uint16_t pmc[NUM_PORTS];       /* PMC: GPIO vs. alternate function */
    uint16_t pin_level[NUM_PORTS]; /* PPR: simulated real pin level, read-only */
    bool subcpu_req;               /* IC-705 #10: P7_11 request asserted (driven low) */
    char pin_last[48];             /* IC-705 #11: last 'pin' property command */
    /* IC-705 #26: ADS7843-class touch controller (IC41), bit-banged on port 3 -- see ads_*() */
    int ads_state, ads_nbits, ads_bit;
    uint8_t ads_cmd;
    uint16_t ads_val;
    bool ads_pen;                  /* pen down (P3_12 low) */
    int ads_sx, ads_sy;            /* screen position, 0..479 / 0..271 */
    uint32_t ads_convs;            /* conversions served (debug) */
    QemuInputHandlerState *ads_input;
    bool ads_input_active;
    /* IC-705 #29: front knob encoders (quadrature on port 8, sampled by FUN_2008e2f0 each tick) */
    QEMUTimer *enc_timer;
    int enc_pending[3];            /* quarter-steps still to emit, signed */
    int enc_phase[3];              /* Gray-code phase 0..3 */
    /* Fallback plain storage for every other register (PFC/PFCE/PFCAE/
     * PBDC/PIPC/SNCR) -- keyed by raw offset within this device, like
     * gpio.py's self._storage dict keyed by absolute address. */
    uint8_t storage[RZA1H_GPIO_SIZE];

    uint32_t sr_shift;             /* P2 74AHC595 serial stream, see gpio_p2_update */
    uint16_t p2_prev;

    /* INTC external-IRQ front-end (2026-09-20) -- a genuinely separate small register
     * block/MMIO region from the port registers above, see its own ops' plate comment. */
    MemoryRegion iomem_extirq;
    qemu_irq irq7;
    qemu_irq irq3;
    uint16_t icr0, icr1;
    uint16_t irqrr;
    QEMUTimer *rtc1hz;   /* IC-705 #39: RTC 1 Hz output on IRQ0 */
};

/* --- INTC external-IRQ front-end (2026-09-20) ---
 * A small, separate register block for this real IC-7300 firmware's own external-IRQ
 * sense/pending logic (ICR1 sense-select, IRQRR pending/ack) -- confirmed via direct
 * decompile (pwrk_irq7_config_init/pwrk_irq7_isr, notes/ic7300-signal-chain.md's "PWRK
 * handler located" section) to sit at a DIFFERENT base (0xFCFEF800, derived directly
 * from the real pointer values those functions use) than the generic Renesas reference
 * package's own documented `INTC` struct base (0xE8201000 -- this project's already-
 * modeled GIC distributor's own base). A real, confirmed divergence from the generic
 * sample header, not a mistake -- this real firmware's own ICR1/IRQRR pointers land 2
 * bytes apart (0xFCFEF802/0xFCFEF804) exactly matching the reference struct's own
 * *field* layout, just at a different base address.
 *
 * Two lines modeled: IRQ7 (PWRK, GIC ID 39) and, added 2026-09-20, IRQ3 (GIC ID 35).
 * Live-checked `GICD_ICFGR2`: both IDs are left at the `arm_gic` default (level-triggered,
 * `0b00`) -- real firmware never touches them -- so this front-end must itself hold the
 * GIC-facing line asserted (a real, software-clearable latch, exactly like `riic.c`'s
 * `SR2`/`mtu2.c`'s `TSR`) rather than pulse it, matching the standard Renesas architecture
 * where the chip-specific IRQ front-end does its own edge detection and presents a plain
 * level to the downstream ARM-architected distributor, cleared by writing 0 to the
 * front-end's own pending-flag bit.
 *
 * **CORRECTED, same day, after a fresh-eyes review caught a real bit-arithmetic error**: the
 * `ICR1` value both `pwrk_irq7_config_init` and IRQ3's own config function (`FUN_20010ea8`)
 * program is bit-`N`0S=1/bit-`N`1S=0 (bit14=1/bit15=0 for IRQ7, bit6=1/bit7=0 for IRQ3) --
 * with `IRQnS0` as the LSB of the 2-bit sense field, that value is binary `01`, not `10` as
 * first (wrongly) read here. Cross-checked directly against the vendored Renesas reference
 * driver already in this repo (`scratch/r01an5093ej0170-rza1-swpkg/.../r_switch_driver.c`),
 * which sets the *identical* bit for its own `IRQ3`/`IRQ5` with an explicit comment: `// IRQ3
 * config = '01' = Falling Edge`. **Both lines are falling-edge, not rising-edge** -- since
 * PWRK is active-low, `IRQ7` genuinely fires on the *press* (high-to-low), not the release.
 * This also means `pwrk_irq7_isr` is not purely a "release/re-press detector" as first
 * described -- it is the *only* place `press_active` (the flag whose value at
 * `power_state_pwrk_wait_and_bringup`'s own finalize check decides whether bring-up
 * completes) is set based on hold duration: if `P1_7` is still low for the ISR's own full
 * ~90ms debounce window (it enters on the press, so this is testing a held press, not a
 * bounce), `press_active` is cleared to 0 -- an entirely ordinary "hold the power key long
 * enough" completion path, independent of `civ_state`/`IRQ3` entirely. See
 * qemu-machine/README.md's PWRK Status sections for the full correction and re-test.
 *
 * IRQ3's own real handler (`FUN_20186a58`, confirmed via its real `register_event_handler`-
 * equivalent call site) is the gate `power_state_pwrk_wait_and_bringup`'s own CI-V/SCIF1
 * servicing sub-loop needs (`civ_state` from `2` to `3`) -- a real, separate CI-V privilege-
 * tier mechanism, not part of the ordinary power-on completion path above. The real pin is
 * now CONFIRMED, not just the most likely of several candidates: `FUN_20010ea8` (IRQ3's own
 * config function, structurally identical to `pwrk_irq7_config_init`) does the same 6-
 * register port-mux septet write, at the identical `0xFCFE7100` (PBDC) base, at port 7's own
 * offset (`+0x1c`), bit `0x800` (bit 11) -- **`P7_11`**, matching `notes/
 * ic7300-signal-chain.md`'s `CRXD`/`CBSY` label exactly, and called from
 * `power_state_dispatch` (`0x2002b29c`) itself, before either boot branch splits off. */
#define INTC_EXT_ICR0  0x0
#define INTC_EXT_ICR1  0x2
#define INTC_EXT_IRQRR 0x4
#define INTC_EXT_IRQ3F 0x08
#define INTC_EXT_IRQ7F 0x80

/* IC-705 #39: the RTC (RX-8803 on RIIC1) drives IRQ0 once per second. The firmware polls IRQRR.IRQ0F
 * (FUN_200e4588: if set, clear it and read the time) instead of taking the interrupt. Without it the
 * clock copy refreshed only every few seconds, and ICAP (which needs every consecutive second, each on
 * a steady ms grid) never locked. With -rtc clock=vm the RTC's seconds roll over at whole virtual
 * seconds, so the flag is set there. RZA1H_RTC_1HZ=0 disables. */
static void rza1h_gpio_rtc1hz(void *opaque)
{
    RZA1HGpioState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->irqrr |= 0x01;
    timer_mod(s->rtc1hz, (now / NANOSECONDS_PER_SECOND + 1) * NANOSECONDS_PER_SECOND);
}

static uint64_t rza1h_gpio_extirq_read(void *opaque, hwaddr offset, unsigned size)
{
    RZA1HGpioState *s = RZA1H_GPIO(opaque);

    switch (offset) {
    case INTC_EXT_ICR0: return s->icr0;
    case INTC_EXT_ICR1: return s->icr1;
    case INTC_EXT_IRQRR: return s->irqrr;
    default: return 0;
    }
}

static void rza1h_gpio_extirq_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size)
{
    RZA1HGpioState *s = RZA1H_GPIO(opaque);

    switch (offset) {
    case INTC_EXT_ICR0: s->icr0 = value; break;
    case INTC_EXT_ICR1: s->icr1 = value; break;
    case INTC_EXT_IRQRR: {
        /* Real hardware: write 0 to a bit clears that flag, write 1 is a no-op -- same
         * AND-style convention already established for riic.c's SR2/mtu2.c's TSR. */
        uint16_t cleared = s->irqrr & ~(uint16_t)value;

        s->irqrr &= value;
        if (cleared & INTC_EXT_IRQ7F) {
            qemu_irq_lower(s->irq7);
        }
        if (cleared & INTC_EXT_IRQ3F) {
            qemu_irq_lower(s->irq3);
        }
        break;
    }
    default: break;
    }
}

static const MemoryRegionOps rza1h_gpio_extirq_ops = {
    .read = rza1h_gpio_extirq_read,
    .write = rza1h_gpio_extirq_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t load_le(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void store_le(uint8_t *p, unsigned size, uint64_t value)
{
    for (unsigned i = 0; i < size; i++) {
        p[i] = (value >> (8 * i)) & 0xff;
    }
}

static bool gpio_decode(hwaddr offset, RegGroup *group, int *port)
{
    for (size_t i = 0; i < ARRAY_SIZE(gpio_group_table); i++) {
        const struct GpioGroupRow *row = &gpio_group_table[i];

        if (row->port_lo < 0) { /* SNCR: single register, no port index */
            if (offset == row->base_offset) {
                *group = row->group;
                *port = -1;
                return true;
            }
            continue;
        }
        if (offset < row->base_offset) {
            continue;
        }
        hwaddr rel = offset - row->base_offset;
        if (rel % 4 != 0) {
            continue;
        }
        int n = rel / 4;
        if (n >= row->port_lo && n <= row->port_hi) {
            *group = row->group;
            *port = n;
            return true;
        }
    }
    *group = G_NONE;
    return false;
}

/* SSIF word-select inputs (2026-09-24, audio link, notes/dsp-protocol.md): P2_9 = SSIWS0 and
 * P3_5 = SSIF1's WS, driven by the (FPGA's) 96 kHz I2S frame clock. SSIF bring-up
 * (FUN_200605fc) counts 10 edges on each under a 1 ms timeout and only enables its audio pumps
 * if they arrive. A square wave on the virtual clock, no timer. Nothing else reads these pins. */
#define SSIF_FRAME_HZ 96000
static uint16_t ssif_ws_pins(int port)
{
    bool level;

    static int off = -1;

    if (off < 0) {
        const char *e = getenv("RZA1H_SSIF");
        off = e && !strcmp(e, "off");   /* keep the pins still: audio never starts */
    }
    if (off || (port != 2 && port != 3)) {
        return 0;
    }
    level = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) * 2 * SSIF_FRAME_HZ /
             NANOSECONDS_PER_SECOND) & 1;
    return level ? (port == 2 ? 0x200 : 0x20) : 0;
}

/*
 * IC-705 #26: touch panel. IC41 on the front unit is an ADS7843-class 4-wire resistive touch
 * controller, bit-banged by the firmware on port 3 (touch task FUN_2008f5c4 / FUN_2008e524):
 *   P3_10 CS (low active)   P3_4 DCLK   P3_5 DIN      -- outputs, written through PSR3
 *   P3_6  DOUT              P3_11 BUSY  P3_12 PENIRQ  -- inputs, read from PPR3 (0xFCFE320C)
 * The command byte (0xD0 = X, 0x90 = Y: 12-bit, differential) is clocked out MSB first: the
 * first five bits by DMAC ch2 writing a PSR3 word table (0x202e55bc), the last three by the CPU.
 * Then, exactly as the real chip: BUSY rises after the 8th falling DCLK edge and falls after the
 * 9th; the firmware then reads 12 data bits, sampling DOUT right after each rising edge.
 * The main loop starts a conversion while PENIRQ is low (FUN_2008d830); the TGI4B ISR re-reads
 * PENIRQ to discard samples taken after release.
 * Raw values: the firmware maps raw -> screen with its 4-corner calibration (0x20380474,
 * defaults X raw 0xE77/0x19F -> 25/454 and Y raw 0xD10/0x28D -> 25/246; with the 479-x / 271-y
 * flip in FUN_2008d4f8/FUN_2008d5b0 the net result is raw 0xE77 -> screen x 25). The model
 * inverts that so a host click at (x,y) lands at (x,y) -- verified by reading the firmware's own
 * calibrated result (touch struct 0x2038044c +0x14/+0x16) for the four corners and the centre.
 * Input: the QEMU pointer (VNC/noVNC clicks; absolute axes) or QOM "touch" = "X,Y" | "up".
 */
enum { ADS_IDLE, ADS_CMD, ADS_CMD_DONE, ADS_BUSY, ADS_DATA };
#define ADS_CS   (1u << 10)
#define ADS_DCLK (1u << 4)
#define ADS_DIN  (1u << 5)
#define ADS_DOUT (1u << 6)
#define ADS_BUSYP (1u << 11)
#define ADS_PEN  (1u << 12)

static uint16_t ads_raw(RZA1HGpioState *s, int axis_x)
{
    int t, raw;

    if (axis_x) {
        t = s->ads_sx;          /* measured: the firmware's mapping already mirrors (see #26) */
        raw = 0xE77 + (t - 25) * (0x19F - 0xE77) / (454 - 25);
    } else {
        t = s->ads_sy;
        raw = 0xD10 + (t - 25) * (0x28D - 0xD10) / (246 - 25);
    }
    return MIN(MAX(raw, 0), 4095);
}

static void ads_set_pin(RZA1HGpioState *s, uint16_t bit, bool v)
{
    if (v) {
        s->pin_level[3] |= bit;
    } else {
        s->pin_level[3] &= ~bit;
    }
}

static void ads_clock(RZA1HGpioState *s, uint16_t old, uint16_t now)
{
    if ((old & ADS_CS) && !(now & ADS_CS)) {          /* CS falling: new transaction */
        s->ads_state = ADS_CMD; s->ads_nbits = 0; s->ads_cmd = 0;
    }
    if (!(old & ADS_CS) && (now & ADS_CS)) {          /* CS rising: deselect */
        s->ads_state = ADS_IDLE;
        ads_set_pin(s, ADS_BUSYP, 0); ads_set_pin(s, ADS_DOUT, 0);
        return;
    }
    if (now & ADS_CS) {
        return;
    }
    if (!(old & ADS_DCLK) && (now & ADS_DCLK)) {      /* rising edge */
        if (s->ads_state == ADS_CMD) {
            int din = !!(now & ADS_DIN);
            if (s->ads_nbits || din) {                 /* wait for the start bit */
                s->ads_cmd = (s->ads_cmd << 1) | din;
                if (++s->ads_nbits == 8) {
                    s->ads_state = ADS_CMD_DONE;
                }
            }
        } else if (s->ads_state == ADS_DATA) {
            ads_set_pin(s, ADS_DOUT, s->ads_bit < 12 ? (s->ads_val >> (11 - s->ads_bit)) & 1 : 0);
            s->ads_bit++;
        }
    } else if ((old & ADS_DCLK) && !(now & ADS_DCLK)) { /* falling edge */
        if (s->ads_state == ADS_CMD_DONE) {
            ads_set_pin(s, ADS_BUSYP, 1);
            s->ads_state = ADS_BUSY;
        } else if (s->ads_state == ADS_BUSY) {
            int ch = (s->ads_cmd >> 4) & 7;
            ads_set_pin(s, ADS_BUSYP, 0);
            s->ads_state = ADS_DATA; s->ads_bit = 0;
            s->ads_val = ch == 5 ? ads_raw(s, 1) : ch == 1 ? ads_raw(s, 0) : 0;
            if (++s->ads_convs <= 8 || s->ads_convs % 200 == 0) {
                rza1h_debug("touch", "conv #%u cmd %02x -> %03x (pen %d, screen %d,%d)",
                            s->ads_convs, s->ads_cmd, s->ads_val, s->ads_pen, s->ads_sx, s->ads_sy);
            }
        }
    }
}

static void ads_pen(RZA1HGpioState *s, bool down)
{
    if (down != s->ads_pen) {
        rza1h_debug("touch", "pen %s at %d,%d", down ? "down" : "up", s->ads_sx, s->ads_sy);
    }
    s->ads_pen = down;
    ads_set_pin(s, ADS_PEN, !down);                    /* PENIRQ is active low */
}

static void ads_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    RZA1HGpioState *s = RZA1H_GPIO(dev);

    rza1h_debug("touchin", "input event type %d (abs axis %d val %d / btn %d down %d)", evt->type,
                evt->type == INPUT_EVENT_KIND_ABS ? evt->abs.axis : -1,
                evt->type == INPUT_EVENT_KIND_ABS ? (int)evt->abs.value : 0,
                evt->type == INPUT_EVENT_KIND_BTN ? evt->btn.button : -1,
                evt->type == INPUT_EVENT_KIND_BTN ? evt->btn.down : 0);
    if (evt->type == INPUT_EVENT_KIND_ABS) {
        if (evt->abs.axis == INPUT_AXIS_X) {
            s->ads_sx = qemu_input_scale_axis(evt->abs.value, INPUT_EVENT_ABS_MIN,
                                              INPUT_EVENT_ABS_MAX, 0, 479);
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            s->ads_sy = qemu_input_scale_axis(evt->abs.value, INPUT_EVENT_ABS_MIN,
                                              INPUT_EVENT_ABS_MAX, 0, 271);
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN) {
        if (evt->btn.button == INPUT_BUTTON_LEFT) {
            ads_pen(s, evt->btn.down);
        } else if ((evt->btn.button == INPUT_BUTTON_WHEEL_UP ||
                    evt->btn.button == INPUT_BUTTON_WHEEL_DOWN) && evt->btn.down) {
            /* Mouse wheel = main dial (MTU2 ch1 phase count, #24): one notch = 4 counts. */
            Object *mtu = object_resolve_path("/machine/mtu2", NULL);
            if (mtu) {
                uint64_t d = object_property_get_uint(mtu, "dial", NULL);
                d += evt->btn.button == INPUT_BUTTON_WHEEL_UP ? 4 : (uint64_t)-4;
                object_property_set_uint(mtu, "dial", (uint32_t)d, NULL);
            }
        }
    }
}

static const QemuInputHandler ads_input_handler = {
    .name  = "IC-705 touch panel (ADS7843 on P3)",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = ads_input_event,
};

static char *rza1h_gpio_get_touch(Object *obj, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    return g_strdup_printf("%s %d,%d convs=%u", s->ads_pen ? "down" : "up", s->ads_sx, s->ads_sy,
                           s->ads_convs);
}

static void rza1h_gpio_set_touch(Object *obj, const char *value, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    int x, y;

    if (!strcmp(value, "up")) {
        ads_pen(s, false);
    } else if (sscanf(value, "%d,%d", &x, &y) == 2) {
        s->ads_sx = MIN(MAX(x, 0), 479); s->ads_sy = MIN(MAX(y, 0), 271);
        ads_pen(s, true);
    } else {
        error_setg(errp, "touch: expected \"X,Y\" (screen pixels) or \"up\"");
    }
}

/*
 * IC-705 #29: knob encoders. FUN_2008e2f0 (called from the OS tick FUN_20104b0c) decodes three
 * quadrature encoders from PPR8: enc0 = P8_0/P8_1, enc1 = P8_8/P8_9 (both FUN_2008e200),
 * enc2 = P8_10/P8_11 (active low, FUN_2008e13c). QOM "enc" = "N,STEPS" queues STEPS detents
 * (4 Gray-code transitions each, sign = direction), emitted one transition every ENC_STEP_NS.
 */
#define ENC_STEP_NS (2 * 1000 * 1000)
static const uint16_t enc_pins[3][2] = { { 1u << 0, 1u << 1 }, { 1u << 8, 1u << 9 },
                                         { 1u << 10, 1u << 11 } };

static void enc_apply(RZA1HGpioState *s, int n)
{
    static const uint8_t gray[4] = { 0, 1, 3, 2 };
    uint8_t g = gray[s->enc_phase[n] & 3];
    s->pin_level[8] = (s->pin_level[8] & ~(enc_pins[n][0] | enc_pins[n][1])) |
                      ((g & 1) ? enc_pins[n][0] : 0) | ((g & 2) ? enc_pins[n][1] : 0);
}

static void enc_tick(void *opaque)
{
    RZA1HGpioState *s = opaque;
    bool more = false;

    for (int n = 0; n < 3; n++) {
        if (s->enc_pending[n]) {
            int d = s->enc_pending[n] > 0 ? 1 : -1;
            s->enc_phase[n] = (s->enc_phase[n] + d) & 3;
            s->enc_pending[n] -= d;
            enc_apply(s, n);
            more |= s->enc_pending[n] != 0;
        }
    }
    if (more) {
        timer_mod(s->enc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ENC_STEP_NS);
    }
}

static char *rza1h_gpio_get_enc(Object *obj, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    return g_strdup_printf("pending %d %d %d  PPR8=0x%04x", s->enc_pending[0], s->enc_pending[1],
                           s->enc_pending[2], s->pin_level[8]);
}

static void rza1h_gpio_set_enc(Object *obj, const char *value, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    int n, steps;

    if (sscanf(value, "%d,%d", &n, &steps) != 2 || n < 0 || n > 2) {
        error_setg(errp, "enc: expected \"N,STEPS\" with N = 0..2");
        return;
    }
    s->enc_pending[n] += steps * 4;
    rza1h_debug("enc", "encoder %d: %+d detents queued", n, steps);
    timer_mod(s->enc_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ENC_STEP_NS);
}

static uint64_t rza1h_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    RZA1HGpioState *s = RZA1H_GPIO(opaque);
    RegGroup group;
    int port;

    if (!gpio_decode(offset, &group, &port)) {
        return 0; /* unassigned register within this block's claimed range */
    }

    switch (group) {
    case G_P:
        return s->p[port];
    case G_PPR:
        return s->pin_level[port] | ssif_ws_pins(port);
    case G_PM:
        return s->pm[port];
    case G_PMC:
        return s->pmc[port];
    /* Set/clear registers: reading back isn't independently confirmed to
     * mean anything in particular, so mirror the underlying target
     * register, same as gpio.py's _read_named(). */
    case G_PSR:
        return s->p[port];
    case G_PMSR:
        return s->pm[port];
    case G_PMCSR:
        return s->pmc[port];
    default:
        return load_le(&s->storage[offset], size);
    }
}


/*
 * Port-2 serial shift-register bus (2026-09-23, from the user's schematic
 * reading): MDAT (P2_0) = SI, MCK (P2_1) = SCK, DRESH (P2_7) = /G, latch
 * strobes MSTB1 (P2_2) -> IC1301-IC1303 (3x SN74AHC595 in series, RF-unit
 * band-pass filters etc.), PSTB (P2_5) -> IC751 (PA-unit LPF relays), plus
 * MSTB2 (P2_3) / DSTB (P2_4) to further, not yet identified latches. The
 * firmware streams it by DMA (FUN_200b5dc0 -> FUN_200b5c60 writes one PSR2
 * word per half clock, MSB first). Nothing downstream is modeled; each latch
 * is decoded into the schematic signal names and logged (RZA1H_DEBUG=sr595).
 */
static const char *const sr_mstb1_names[24] = {
    "B0S", "B1S", "B2S", "B3S", "B4S", "B5S", "B6S", "B7S",
    "B8S", "B9S", "B10S", "B11S", "B11TXS", "B12S", "B12TXS", NULL,
    "NSBS", "AMS", "HPR2S", "HPR1S", "HPOFS", "HATTS", "HATOFS", NULL,
};
static const char *const sr_pstb_names[8] = {
    "LPF0.03-2", "LPF2-4", "LPF4-7.3", "LPF7.3-14.35", "LPF14.35-21.45",
    "LPF21.45-33", "LPF33-76", NULL,
};

static void gpio_sr_log(const char *strobe, uint32_t v, int nbits,
                        const char *const *names)
{
    char line[256] = "";

    for (int i = 0; names && i < nbits; i++) {
        if ((v >> i & 1) && names[i]) {
            g_strlcat(line, " ", sizeof(line));
            g_strlcat(line, names[i], sizeof(line));
        }
    }
    rza1h_debug("sr595", "%s latch %0*x:%s", strobe, (nbits + 3) / 4,
                v & (uint32_t)((1ull << nbits) - 1), line);
}

static void gpio_p2_update(RZA1HGpioState *s)
{
    uint16_t now = s->p[2], rise = now & ~s->p2_prev;

    if (rise & (1 << 1)) {                  /* MCK: shift in MDAT */
        s->sr_shift = s->sr_shift << 1 | (now & 1);
    }
    if (rise & (1 << 2)) {
        gpio_sr_log("MSTB1(IC1301-1303)", s->sr_shift, 24, sr_mstb1_names);
    }
    if (rise & (1 << 3)) {
        gpio_sr_log("MSTB2", s->sr_shift, 32, NULL);
    }
    if (rise & (1 << 4)) {
        gpio_sr_log("DSTB", s->sr_shift, 32, NULL);
    }
    if (rise & (1 << 5)) {
        gpio_sr_log("PSTB(IC751)", s->sr_shift, 8, sr_pstb_names);
    }
    s->p2_prev = now;
}

static void rza1h_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RZA1HGpioState *s = RZA1H_GPIO(opaque);
    RegGroup group;
    int port;
    uint16_t set_bits, clear_bits;

    if (!gpio_decode(offset, &group, &port)) {
        return;
    }
    uint16_t p3_old = s->p[3];
    /* IC-705 #26: claim the pointer for the touch panel (late, so it wins over handlers
     * registered by other devices at realize time). */
    if (!s->ads_input_active && s->ads_input) {
        qemu_input_handler_activate(s->ads_input);
        s->ads_input_active = true;
        rza1h_debug("touchin", "pointer handler active; qemu_input_is_absolute=%d",
                    qemu_input_is_absolute(NULL));
    }
    if (port == 2 && (group == G_P || group == G_PSR || group == G_PNOT)) {
        rza1h_debug("gpio2", "P2 %s <- %08x (P2 was %04x)",
                    group == G_P ? "P" : group == G_PSR ? "PSR" : "PNOT",
                    (uint32_t)value, s->p[2]);
    }

    switch (group) {
    case G_P:
        s->p[port] = value & 0xffff;
        break;
    case G_PPR:
        break; /* read-only real pin level; ignore writes */
    case G_PM:
        s->pm[port] = value & 0xffff;
        break;
    case G_PMC:
        s->pmc[port] = value & 0xffff;
        break;
    case G_PNOT:
        s->p[port] ^= value & 0xffff;
        break;
    /* Masked set/clear: lower 16 bits = bits to set, upper 16 = bits to
     * clear -- see this file's own module docstring / gpio.py's for the
     * "not independently confirmed" caveat on this inference. */
    case G_PSR:
        /* High half = per-bit write enable, low half = data (2026-09-23
         * correction: the old "low = set, high = clear" reading turned
         * the firmware's "drive bit n high" (E=D=1<<n) into a no-op). */
        clear_bits = (value >> 16) & 0xffff;
        set_bits = value & clear_bits;
        s->p[port] = (s->p[port] & ~clear_bits) | set_bits;
        break;
    case G_PMSR:
        /* High half = per-bit write enable, low half = data (2026-09-23
         * correction: the old "low = set, high = clear" reading turned
         * the firmware's "drive bit n high" (E=D=1<<n) into a no-op). */
        clear_bits = (value >> 16) & 0xffff;
        set_bits = value & clear_bits;
        s->pm[port] = (s->pm[port] & ~clear_bits) | set_bits;
        break;
    case G_PMCSR:
        /* High half = per-bit write enable, low half = data (2026-09-23
         * correction: the old "low = set, high = clear" reading turned
         * the firmware's "drive bit n high" (E=D=1<<n) into a no-op). */
        clear_bits = (value >> 16) & 0xffff;
        set_bits = value & clear_bits;
        s->pmc[port] = (s->pmc[port] & ~clear_bits) | set_bits;
        break;
    default:
        store_le(&s->storage[offset], size, value);
        break;
    }
    if (port == 2) {
        gpio_p2_update(s);
    }
    if (port == 3 && s->p[3] != p3_old) {
        ads_clock(s, p3_old, s->p[3]);               /* IC-705 #26 */
    }
    /* IC-705 #13: port-2 peer handshake: P2_3 (ack, input) follows P2_2 (request). */
    if (port == 2 && (group == G_P || group == G_PSR || group == G_PNOT)) {
        bool req = s->p[2] & 0x4;
        if (req != !!(s->pin_level[2] & 0x8)) {
            rza1h_debug("p2hs", "P2_2 %s -> P2_3 %s", req ? "high" : "low", req ? "high" : "low");
        }
        if (req) {
            s->pin_level[2] |= 0x8;
        } else {
            s->pin_level[2] &= ~0x8;
        }
    }
    /* IC-705 #10: sub-CPU link handshake. P7_11 low = request; the emulated sub-CPU
     * acks at once by pulling P7_9 low, and returns it high when P7_11 is released. */
    if (port == 7) {
        bool touched = false, level = false;
        if (group == G_PSR && ((value >> 16) & 0x800)) {
            touched = true; level = value & 0x800;
        } else if (group == G_P) {
            touched = true; level = value & 0x800;
        }
        if (touched) {
            s->subcpu_req = !level;
            if (s->subcpu_req) {
                s->pin_level[7] &= ~0x200;
            } else {
                s->pin_level[7] |= 0x200;
            }
            rza1h_debug("subcpu", "P7_11 %s -> P7_9 %s", level ? "high (release)" : "low (REQ)",
                        s->subcpu_req ? "low (ACK)" : "high (idle)");
        }
    }
}

static const MemoryRegionOps rza1h_gpio_ops = {
    .read = rza1h_gpio_read,
    .write = rza1h_gpio_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void rza1h_gpio_reset(DeviceState *dev)
{
    RZA1HGpioState *s = RZA1H_GPIO(dev);

    memset(s->p, 0, sizeof(s->p));
    for (int i = 0; i < NUM_PORTS; i++) {
        s->pm[i] = 0xffff; /* reset: all input */
    }
    memset(s->pmc, 0, sizeof(s->pmc));
    memset(s->pin_level, 0, sizeof(s->pin_level));
    memset(s->storage, 0, sizeof(s->storage));

    /* P1_6 ("PDV") is IC361's (NJU7704F3) real power-fail/brownout
     * detector output wired directly into the CPU -- confirmed low ==
     * brownout, high == supply healthy (notes/firmware-update.md's
     * main_idle_loop watchdog-reset trace, and independently
     * cross-confirmed 2026-09-08 tracing FUN_2002b29c's own cold-boot
     * branch decision -- both read this exact bit and both need it high
     * for the normal/no-fault path). A real board's supply is healthy by
     * the time firmware runs at all; defaulting every unmodeled GPIO
     * input to 0 (this device's general, otherwise-correct convention)
     * would read as a permanent brownout condition here, which no real
     * boot ever observes -- so this one pin gets a real, justified
     * exception rather than staying at the generic default. */
    s->pin_level[1] |= 0x40;

    /* P8_9 ("HSK1") is the DSP's real hardware ready/handshake line, polled by
     * `scif5_wait_hsk1_ready` right after `scif5_dsp_link_driver_init` during cold boot, and
     * separately by the firmware-update DSP/Front-CPU chunk-transfer path
     * (`notes/ic7300-signal-chain.md`'s 27th session traced both) -- two independent call sites
     * agreeing this is a real ready signal, not a guess. A real DSP is presumably already
     * powered and asserting this line well before the main CPU's boot reaches either check, so
     * (like `P1_6` above) this pin gets a justified exception instead of the generic all-zero
     * default -- without it, `scif5_wait_hsk1_ready` never sees it ready and busy-waits its full
     * ~16-minute software timeout instead (see qemu-machine/README.md's Status section). */
    s->pin_level[8] |= 0x200;
    s->pin_level[8] |= 0x80;   /* P8_7 RTD idles at mark (see rza1h_gpio_set_rtd) */

    /* P1_7 ("PWRK") is the front-panel power key -- a plain pull-up + switch-to-ground button,
     * confirmed active-low (2026-09-20, see notes/ic7300-signal-chain.md's "PWRK handler
     * located" section and power_state_pwrk_wait_and_bringup's own busy-wait, 0x20029918:
     * `while ((PPR1 & 0x80) != 0) ...`). Idle/unpressed reads high on real hardware; defaulting
     * to the generic all-zero convention here would read as "already pressed" from the very
     * first check, letting that wait loop exit trivially at t=0 instead of genuinely waiting --
     * same justified-exception reasoning as P1_6/P8_9 above. See rza1h_gpio_set_pwrk_pressed()
     * for how to actually simulate a live press for testing. */
    s->pin_level[1] |= 0x80;

    /* P7_11 ("CRXD"/"CBSY", the leading IRQ3 candidate -- see the extirq front-end's own
     * plate comment) idles high/not-busy by default, same "unmodeled real input defaults
     * to its real idle level, not the generic all-zero convention" reasoning as P1_6/
     * P8_9/P1_7 above. See rza1h_gpio_set_civ_bus_busy() for how to simulate it going busy. */
    s->pin_level[7] |= 0x800;
    /* IC-705 #10: P7_9 = sub-CPU ACK line, idle high (no request pending). */
    s->pin_level[7] |= 0x200;
    s->subcpu_req = false;
    /* IC-705 #26: touch controller idle: PENIRQ high (no touch), BUSY/DOUT low. */
    s->pin_level[3] |= ADS_PEN;
    s->ads_state = ADS_IDLE; s->ads_pen = false; s->ads_sx = 240; s->ads_sy = 136;
    /* IC-705 #29: encoders at rest, phase 0 (both pins low). Keep P8_7 (RTD idle) etc. as above. */
    for (int n = 0; n < 3; n++) {
        s->enc_pending[n] = 0; s->enc_phase[n] = n == 1 ? 3 : 0; enc_apply(s, n);
    }   /* enc1 starts at phase 3 = P8_9 high, the level the 7300-era reset already gave it */

    s->icr0 = s->icr1 = 0;
    s->irqrr = 0;
    qemu_irq_lower(s->irq7);
    qemu_irq_lower(s->irq3);
}

/* Live PWRK press/release for testing (2026-09-20) -- not a real hardware input this project
 * has any other way to drive, and this project's own PPR write handler correctly ignores guest
 * writes (PPR is real-hardware read-only), so a host-side QOM property is the only way to
 * simulate a user physically pressing the button while a boot is running. Toggle via QMP:
 * `qom-set /machine/unattached/device[N] pwrk-pressed true` (find N via `qom-list`/
 * `info qom-tree`), or `-global rza1h-gpio.pwrk-pressed=on` to start already pressed. */

/* IC-705 #11: generic input-pin control, "P.B=V". */
static char *rza1h_gpio_get_pin(Object *obj, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    int port = 0, bit = 0, val = 0;

    if (sscanf(s->pin_last, "%d.%d=%d", &port, &bit, &val) == 3 && port >= 0 && port < NUM_PORTS) {
        return g_strdup_printf("%s (PPR%d=0x%04x)", s->pin_last, port, s->pin_level[port]);
    }
    return g_strdup(s->pin_last);
}

static void rza1h_gpio_set_pin(Object *obj, const char *value, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    int port, bit, val;

    if (sscanf(value, "%d.%d=%d", &port, &bit, &val) != 3 || port < 0 || port >= NUM_PORTS ||
        bit < 0 || bit > 15) {
        error_setg(errp, "pin: expected \"PORT.BIT=0|1\", got '%s'", value);
        return;
    }
    if (val) {
        s->pin_level[port] |= 1u << bit;
    } else {
        s->pin_level[port] &= ~(1u << bit);
    }
    snprintf(s->pin_last, sizeof(s->pin_last), "%d.%d=%d", port, bit, val ? 1 : 0);
    rza1h_debug("gpio", "pin P%d_%d <- %d (host)", port, bit, val ? 1 : 0);
}

static bool rza1h_gpio_get_pwrk_pressed(Object *obj, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);

    return (s->pin_level[1] & 0x80) == 0;
}

static void rza1h_gpio_set_pwrk_pressed(Object *obj, bool pressed, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    bool was_pressed = (s->pin_level[1] & 0x80) == 0;

    if (pressed) {
        s->pin_level[1] &= ~0x80; /* pulled low -- pressed */
        if (!was_pressed) {
            /* Falling edge (high -> low) -- see the INTC external-IRQ front-end's own
             * plate comment for the corrected ICR1 polarity: real firmware's ICR1
             * configuration fires IRQ7 on the PRESS, not the release. */
            s->irqrr |= INTC_EXT_IRQ7F;
            qemu_irq_raise(s->irq7);
        }
    } else {
        s->pin_level[1] |= 0x80; /* released -- idle high */
    }
}

/* Live CI-V-bus-busy assertion for testing (2026-09-20) -- the IRQ3 counterpart to
 * rza1h_gpio_set_pwrk_pressed() above, same rationale (no other host-side way to simulate
 * this line changing while a boot is running). `true` pulls P7_11 low (bus asserted busy),
 * raising IRQ3 on that falling edge -- see the extirq front-end's own plate comment for the
 * corrected ICR1 polarity (both IRQ7/IRQ3 are falling-edge, not rising). `false` releases it
 * back to idle-high with no interrupt. Toggle via QMP `qom-set ... civ-bus-busy true` (then
 * `false`), or `-global rza1h-gpio.civ-bus-busy=on` to start already busy. */
static bool rza1h_gpio_get_civ_bus_busy(Object *obj, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);

    return (s->pin_level[7] & 0x800) == 0;
}

static void rza1h_gpio_set_civ_bus_busy(Object *obj, bool busy, Error **errp)
{
    RZA1HGpioState *s = RZA1H_GPIO(obj);
    bool was_busy = (s->pin_level[7] & 0x800) == 0;

    if (busy) {
        s->pin_level[7] &= ~0x800;
        if (!was_busy) {
            s->irqrr |= INTC_EXT_IRQ3F;
            qemu_irq_raise(s->irq3);
        }
    } else {
        s->pin_level[7] |= 0x800;
    }
}

/* P8_7 = RTD, the DSP's RTTY receive data (demodulated FSK mark/space, 1 = mark), driven by
 * ssif.c's fake-DSP demodulator through the "rtd" GPIO line; sampled by the firmware at 1 kHz
 * from MTU2 TGI1A (rtty_rx_tgi1a_sample_rtd, 0x200b0ad8). See notes/dsp-protocol.md. */
static void rza1h_gpio_set_rtd(void *opaque, int n, int level)
{
    RZA1HGpioState *s = RZA1H_GPIO(opaque);

    if (level) {
        s->pin_level[8] |= 0x80;
    } else {
        s->pin_level[8] &= ~0x80;
    }
}

static void rza1h_gpio_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    RZA1HGpioState *s = RZA1H_GPIO(obj);

    memory_region_init_io(&s->iomem, obj, &rza1h_gpio_ops, s,
                          TYPE_RZA1H_GPIO, RZA1H_GPIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);

    memory_region_init_io(&s->iomem_extirq, obj, &rza1h_gpio_extirq_ops, s,
                          TYPE_RZA1H_GPIO ".extirq", RZA1H_INTC_EXT_SIZE);
    sysbus_init_mmio(sbd, &s->iomem_extirq);
    sysbus_init_irq(sbd, &s->irq7);
    sysbus_init_irq(sbd, &s->irq3);
    if (!(getenv("RZA1H_RTC_1HZ") && !atoi(getenv("RZA1H_RTC_1HZ")))) {   /* IC-705 #39 */
        s->rtc1hz = timer_new_ns(QEMU_CLOCK_VIRTUAL, rza1h_gpio_rtc1hz, s);
        timer_mod(s->rtc1hz, NANOSECONDS_PER_SECOND);
    }
    qdev_init_gpio_in_named(DEVICE(obj), rza1h_gpio_set_rtd, "rtd", 1);

    object_property_add_bool(obj, "pwrk-pressed", rza1h_gpio_get_pwrk_pressed,
                             rza1h_gpio_set_pwrk_pressed);
    object_property_add_str(obj, "pin", rza1h_gpio_get_pin, rza1h_gpio_set_pin);
    object_property_add_str(obj, "touch", rza1h_gpio_get_touch, rza1h_gpio_set_touch);
    object_property_add_str(obj, "enc", rza1h_gpio_get_enc, rza1h_gpio_set_enc);   /* #29 */
    s->enc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, enc_tick, s);
    s->ads_input = qemu_input_handler_register(DEVICE(obj), &ads_input_handler);
    object_property_add_bool(obj, "civ-bus-busy", rza1h_gpio_get_civ_bus_busy,
                             rza1h_gpio_set_civ_bus_busy);
}

static void rza1h_gpio_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, rza1h_gpio_reset);
}

static const TypeInfo rza1h_gpio_info = {
    .name          = TYPE_RZA1H_GPIO,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HGpioState),
    .instance_init = rza1h_gpio_init,
    .class_init    = rza1h_gpio_class_init,
};

static void rza1h_gpio_register_types(void)
{
    type_register_static(&rza1h_gpio_info);
}

type_init(rza1h_gpio_register_types)
