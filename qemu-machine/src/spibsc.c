/* SPDX-License-Identifier: MIT */
/*
 * RZ/A1H SPI multi I/O bus controller (SPIBSC0) + the IC-7300's boot flash (IC391, EN25Q64).
 *
 * Replaces spi_boot.c's one-register "always ready" stub (2026-09-25) so the firmware's own
 * SD-card updater can erase and program flash. External address space read mode (XIP at
 * 0x18000000) stays what it was: the flash contents are the "rza1h.flash" ROM region that
 * -kernel loads, read directly by the CPU. This device adds SPI operating mode, the register
 * sequence body.bin's flash driver uses (spi_flash_program 0x20024a60, spi_flash_erase_range
 * 0x20024bb8, status polls 0x2002497c/0x20024904; notes/firmware-update.md):
 *
 *   SMCMR[23:16] command, SMADR address, SMENR enables (CDE bit 14, ADE bits 11:8 = 0x7 for
 *   24-bit / 0xf for 32-bit, SPIDE bits 3:0 = 0x8/0xc/0xf for 8/16/32 data bits), SMWDR0 write
 *   data, SMRDR0 read data; SMCR = SPIE (bit 0, start) | SPIWE (1) | SPIRE (2) | SSLKP (8, keep
 *   SSL asserted after this transfer); CMNSR bit 0 TEND always 1 (transfers are instant).
 *
 * One SSL-asserted stretch is one flash command: the first transfer carries the opcode (+
 * address), later transfers only data, and the command completes when SSL is released. Data
 * words go to flash lowest byte first, so XIP reads return what the firmware had in RAM (it
 * memcmp()s flash against its buffer afterwards). NOR semantics: program ANDs, erase sets 0xff.
 *
 * Flash commands: 06 WREN, 04 WRDI, 05 RDSR, 01 WRSR, 9F RDID (1C 70 17), 03/0B read,
 * 02 page program (wraps in the 256-byte page), 20 4K erase, D8 64K erase, C7/60 chip erase.
 * Program/erase need WEL, which they clear. The flash is never busy (WIP reads 0).
 *
 * `-global rza1h-spibsc.save-file=PATH` writes the whole 8 MiB flash to PATH after every
 * erase/program, so an update's result survives into the next run (-kernel PATH).
 *
 * RZA1H_DEBUG=spibsc logs each command.
 *
 * IC-705 adaptation #42, 2026-11-28 (Icom's own SD-card firmware updater, factory -> B-ICAT in the emulator):
 *   -global rza1h-spibsc.size=16777216    flash size: addresses wrap here (IC-705: IS25LP128, 16 MiB; the default
 *                                         stays 8 MiB, the IC-7300's EN25Q64, so other runs are unchanged)
 *   -global rza1h-spibsc.jedec=0x9d6018   RDID bytes (IS25LP128 9D 60 18; default 1C 70 17)
 *   save-file is written 1 s (host time) after the last erase/program and at reset/exit, not after every page
 *   (a whole-image update is ~25 000 page programs). The whole XIP window (64 MiB) is saved, so the file boots
 *   with -kernel as it is. Also accepted: 32 (quad page program), D7 (ISSI 4K erase), 52 (32K erase),
 *   12 / 21 / DC (4-byte-address program / erases); any other opcode is logged once (LOG_UNIMP).
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "qemu/timer.h"
#include "system/runstate.h"
#include "system/system.h"
#include "qapi/error.h"
#include "system/address-spaces.h"

#include "rz_a1h.h"
#include "rza1h_debug.h"

OBJECT_DECLARE_SIMPLE_TYPE(RZA1HSpibscState, RZA1H_SPIBSC)

#define SPIBSC_SIZE   0x100
#define SMCR          0x20
#define SMCMR         0x24
#define SMADR         0x28
#define SMENR         0x30
#define SMRDR0        0x38
#define SMWDR0        0x40
#define CMNSR         0x48

#define SMCR_SPIE     (1 << 0)
#define SMCR_SPIWE    (1 << 1)
#define SMCR_SPIRE    (1 << 2)
#define SMCR_SSLKP    (1 << 8)
#define SMENR_CDE     (1 << 14)
#define CMNSR_TEND    (1 << 0)

#define FLASH_SIZE    (s_flash_size)        /* property size (default 8 MiB, EN25Q64) */
#define SAVE_SIZE     RZA1H_FLASH_SIZE      /* the whole XIP window, as -kernel loads it */
static uint32_t s_flash_size = 8 * 1024 * 1024;
#define FLASH_PAGE    256
#define SR_WIP        (1 << 0)
#define SR_WEL        (1 << 1)

struct RZA1HSpibscState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[SPIBSC_SIZE / 4];
    char *save_file;
    uint32_t size, jedec;
    QEMUTimer *save_timer;
    uint8_t unimp_seen[32];

    bool ssl;                   /* a command is open (SSL asserted) */
    uint8_t cmd;
    uint32_t addr;              /* flash byte address the next data byte goes to / comes from */
    uint8_t sr;                 /* status register */
    uint8_t rdid_pos;
    uint32_t prog_bytes;
    bool dirty;
};

static void flash_read(uint32_t addr, uint8_t *buf, int len)
{
    address_space_read(&address_space_memory, RZA1H_FLASH_BASE + (addr % FLASH_SIZE),
                       MEMTXATTRS_UNSPECIFIED, buf, len);
}

static void flash_write(uint32_t addr, const uint8_t *buf, int len)
{
    address_space_write_rom(&address_space_memory, RZA1H_FLASH_BASE + (addr % FLASH_SIZE),
                            MEMTXATTRS_UNSPECIFIED, buf, len);
}

static void spibsc_save(RZA1HSpibscState *s)
{
    g_autofree uint8_t *img = NULL;
    g_autoptr(GError) err = NULL;

    if (!s->dirty || !s->save_file || !*s->save_file) {
        return;
    }
    img = g_malloc(SAVE_SIZE);
    address_space_read(&address_space_memory, RZA1H_FLASH_BASE, MEMTXATTRS_UNSPECIFIED, img, SAVE_SIZE);
    rza1h_debug("spibsc", "saving flash to %s", s->save_file);
    if (!g_file_set_contents(s->save_file, (const char *)img, SAVE_SIZE, &err)) {
        qemu_log_mask(LOG_GUEST_ERROR, "rza1h-spibsc: saving flash to %s: %s\n",
                      s->save_file, err->message);
    }
    s->dirty = false;
}
static void spibsc_save_cb(void *opaque) { spibsc_save(opaque); }
static void spibsc_touch(RZA1HSpibscState *s)    /* a write happened: save 1 s after the last one */
{
    s->dirty = true;
    if (s->save_timer) {
        timer_mod(s->save_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
    }
}
static void spibsc_unimp(RZA1HSpibscState *s, uint8_t cmd)
{
    if (!(s->unimp_seen[cmd >> 3] & (1 << (cmd & 7)))) {
        s->unimp_seen[cmd >> 3] |= 1 << (cmd & 7);
        qemu_log_mask(LOG_UNIMP, "rza1h-spibsc: flash opcode 0x%02x not modelled\n", cmd);
    }
}

static void flash_erase(RZA1HSpibscState *s, uint32_t start, uint32_t len)
{
    g_autofree uint8_t *ff = g_malloc(len);

    memset(ff, 0xff, len);
    flash_write(start, ff, len);
    spibsc_touch(s);
}

/* The command's opcode (+ address) has just been clocked out with SSL asserted. */
static void flash_begin(RZA1HSpibscState *s, uint8_t cmd, uint32_t addr, bool have_addr)
{
    s->cmd = cmd;
    s->addr = addr % FLASH_SIZE;
    s->rdid_pos = 0;
    s->prog_bytes = 0;
    switch (cmd) {
    case 0x06:
        s->sr |= SR_WEL;
        break;
    case 0x04:
        s->sr &= ~SR_WEL;
        break;
    case 0x20:
    case 0xd7:
    case 0x21:
    case 0x52:
    case 0xd8:
    case 0xdc:
        if (!have_addr || !(s->sr & SR_WEL)) {
            break;
        }
        {
            uint32_t size = (cmd == 0x20 || cmd == 0xd7 || cmd == 0x21) ? 0x1000 : cmd == 0x52 ? 0x8000 : 0x10000;
            uint32_t start = s->addr & ~(size - 1);

            rza1h_debug("spibsc", "erase %uK at 0x%06x", size / 1024, start);
            flash_erase(s, start, size);
        }
        s->sr &= ~SR_WEL;
        break;
    case 0xc7:
    case 0x60:
        if (s->sr & SR_WEL) {
            rza1h_debug("spibsc", "chip erase");
            flash_erase(s, 0, FLASH_SIZE);
        }
        s->sr &= ~SR_WEL;
        break;
    case 0x05: case 0x01: case 0x9f: case 0x03: case 0x0b: case 0x02: case 0x32: case 0x12:
    case 0x35: case 0x15: case 0x66: case 0x99: case 0xab: case 0xb9:
        break;
    default:
        spibsc_unimp(s, cmd);
        break;
    }
}

static void flash_data_out(RZA1HSpibscState *s, uint8_t b)      /* host -> flash */
{
    switch (s->cmd) {
    case 0x01:                  /* WRSR: keep only the block-protect bits' storage */
        if (s->sr & SR_WEL) {
            s->sr = (b & 0xbc) | (s->sr & SR_WEL);
        }
        break;
    case 0x02:
    case 0x32:
    case 0x12:
        if (s->sr & SR_WEL) {
            uint8_t old;
            uint32_t page = s->addr & ~(FLASH_PAGE - 1);

            flash_read(s->addr, &old, 1);
            old &= b;
            flash_write(s->addr, &old, 1);
            s->addr = page | ((s->addr + 1) & (FLASH_PAGE - 1));
            s->prog_bytes++;
            spibsc_touch(s);
        }
        break;
    default:
        break;
    }
}

static uint8_t flash_data_in(RZA1HSpibscState *s)               /* flash -> host */
{
    const uint8_t rdid[3] = { s->jedec >> 16, s->jedec >> 8, s->jedec };
    uint8_t b = 0xff;

    switch (s->cmd) {
    case 0x05:
        return s->sr;
    case 0x9f:
        return s->rdid_pos < 3 ? rdid[s->rdid_pos++] : 0;
    case 0x03:
    case 0x0b:
        flash_read(s->addr, &b, 1);
        s->addr = (s->addr + 1) % FLASH_SIZE;
        return b;
    default:
        return 0xff;
    }
}

static void flash_end(RZA1HSpibscState *s)
{
    if (s->cmd == 0x02 || s->cmd == 0x32 || s->cmd == 0x12 || s->cmd == 0x01) {
        if (s->cmd != 0x01 && s->prog_bytes) {
            rza1h_debug("spibsc", "page program: %u bytes up to 0x%06x", s->prog_bytes,
                       s->addr);
        }
        s->sr &= ~SR_WEL;
    }
    s->ssl = false;
}

static void spibsc_transfer(RZA1HSpibscState *s, uint32_t smcr)
{
    uint32_t enr = s->regs[SMENR / 4];
    int nbytes = 0;

    if ((enr & SMENR_CDE) && !s->ssl) {
        int ade = (enr >> 8) & 0xf;

        s->ssl = true;
        flash_begin(s, (s->regs[SMCMR / 4] >> 16) & 0xff, s->regs[SMADR / 4],
                    ade == 0x7 || ade == 0xf);
    } else if (!s->ssl) {
        s->ssl = true;      /* data-only transfer with no open command: talk to nothing */
        s->cmd = 0;
    }
    switch (enr & 0xf) {
    case 0x8: nbytes = 1; break;
    case 0xc: nbytes = 2; break;
    case 0xf: nbytes = 4; break;
    default: break;
    }
    if (nbytes && (smcr & SMCR_SPIWE)) {
        uint32_t w = s->regs[SMWDR0 / 4];

        for (int i = 0; i < nbytes; i++) {
            flash_data_out(s, w >> (8 * i));
        }
    }
    if (nbytes && (smcr & SMCR_SPIRE)) {
        uint32_t r = 0;

        for (int i = 0; i < nbytes; i++) {
            r |= (uint32_t)flash_data_in(s) << (8 * i);
        }
        s->regs[SMRDR0 / 4] = r;
    }
    if (!(smcr & SMCR_SSLKP)) {
        flash_end(s);
    }
}

static uint64_t spibsc_read(void *opaque, hwaddr offset, unsigned size)
{
    RZA1HSpibscState *s = RZA1H_SPIBSC(opaque);
    uint32_t v;

    if (offset == CMNSR) {
        return CMNSR_TEND;      /* bit 0 ready -- also what base.dat's boot poll waits for */
    }
    v = s->regs[offset / 4];
    return extract32(v, (offset & 3) * 8, size * 8);
}

static void spibsc_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    RZA1HSpibscState *s = RZA1H_SPIBSC(opaque);
    uint32_t *r = &s->regs[offset / 4];

    *r = deposit32(*r, (offset & 3) * 8, size * 8, value);
    if ((offset & ~3) == SMCR && (*r & SMCR_SPIE)) {
        spibsc_transfer(s, *r);
        *r &= ~SMCR_SPIE;
    }
}

static const MemoryRegionOps spibsc_ops = {
    .read = spibsc_read,
    .write = spibsc_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void spibsc_reset(DeviceState *dev)
{
    RZA1HSpibscState *s = RZA1H_SPIBSC(dev);

    spibsc_save(s);             /* a reset (the updater's watchdog restart) keeps what was written */
    memset(s->regs, 0, sizeof(s->regs));
    s->ssl = false;
    s->sr = 0;
}

static void spibsc_exit_notify(Notifier *n, void *data);
static Notifier spibsc_exit_n = { .notify = spibsc_exit_notify };
static RZA1HSpibscState *spibsc_dev;
static void spibsc_exit_notify(Notifier *n, void *data) { if (spibsc_dev) spibsc_save(spibsc_dev); }

static void spibsc_realize(DeviceState *dev, Error **errp)
{
    RZA1HSpibscState *s = RZA1H_SPIBSC(dev);

    if (s->size < 0x10000 || s->size > RZA1H_FLASH_SIZE || (s->size & (s->size - 1))) {
        error_setg(errp, "rza1h-spibsc: size must be a power of two, 64 KiB .. 64 MiB");
        return;
    }
    s_flash_size = s->size;
    s->save_timer = timer_new_ms(QEMU_CLOCK_REALTIME, spibsc_save_cb, s);
    spibsc_dev = s;
    qemu_add_exit_notifier(&spibsc_exit_n);
}

static void spibsc_init(Object *obj)
{
    RZA1HSpibscState *s = RZA1H_SPIBSC(obj);

    memory_region_init_io(&s->iomem, obj, &spibsc_ops, s, TYPE_RZA1H_SPIBSC, SPIBSC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const Property spibsc_props[] = {
    DEFINE_PROP_STRING("save-file", RZA1HSpibscState, save_file),
    DEFINE_PROP_UINT32("size", RZA1HSpibscState, size, 8 * 1024 * 1024),
    DEFINE_PROP_UINT32("jedec", RZA1HSpibscState, jedec, 0x1c7017),
};

static void spibsc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, spibsc_reset);
    dc->realize = spibsc_realize;
    device_class_set_props(dc, spibsc_props);
}

static const TypeInfo spibsc_info = {
    .name          = TYPE_RZA1H_SPIBSC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RZA1HSpibscState),
    .instance_init = spibsc_init,
    .class_init    = spibsc_class_init,
};

static void spibsc_register_types(void)
{
    type_register_static(&spibsc_info);
}

type_init(spibsc_register_types)
