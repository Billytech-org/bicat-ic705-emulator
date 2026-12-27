/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * qemu-shim: AMD command-set (CFI 0002) parallel NOR flash for the lite build, with
 * Write-to-Buffer (0x25 .. 0x29). Own code, written from the command set as flash datasheets
 * describe it. Programming and erasing complete at once (a status read then returns the final
 * data, which satisfies DQ7 data polling and the DQ6 toggle test). The array is the drive's
 * buffer itself: changes land in the host's copy of the image.
 */
#include "qemu-shim-hw.h"

struct PFlashCFI02 {
    MemoryRegion mem;
    BlockBackend *blk;
    uint8_t *data;
    uint64_t size;
    uint32_t sector_len;
    int width;
    uint16_t ident[4];
    uint32_t unlock0, unlock1;     /* in bus-width units */
    int wcycle;
    uint8_t cmd;
    enum { M_ARRAY, M_AUTOSEL, M_CFI } mode;
    int wb_left;
    uint64_t wb_sector;
    uint8_t cfi[0x50];
};

static void set_mode(PFlashCFI02 *f, int mode)
{
    f->mode = mode;
    memory_region_rom_device_set_romd(&f->mem, mode == M_ARRAY);
}

static uint64_t fl_read(void *opaque, hwaddr off, unsigned size)
{
    PFlashCFI02 *f = opaque;
    uint32_t w = off / f->width;
    uint64_t v = 0;
    if (f->mode == M_AUTOSEL) {
        switch (w & 0xff) {
        case 0x00: v = f->ident[0]; break;
        case 0x01: v = f->ident[1]; break;
        case 0x02: v = 0; break;                          /* sector not protected */
        case 0x0e: v = f->ident[2]; break;
        case 0x0f: v = f->ident[3]; break;
        default: v = 0; break;
        }
        return v;
    }
    if (f->mode == M_CFI) {
        return (w & 0xff) < sizeof(f->cfi) ? f->cfi[w & 0xff] : 0;
    }
    memcpy(&v, f->data + off, size);
    return v;
}

static void program(PFlashCFI02 *f, hwaddr off, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size && off + i < f->size; i++)
        f->data[off + i] &= value >> (8 * i);
    if (f->blk) f->blk->dirty = true;
}

static void fl_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    PFlashCFI02 *f = opaque;
    uint32_t w = off / f->width;
    uint8_t cmd = value;
    if (f->cmd == 0x25 && f->wb_left >= 0) {          /* inside a Write-to-Buffer */
        if (f->wb_left == 0x10000) {                  /* the count */
            f->wb_left = (value & 0xffff) + 1;
            return;
        }
        if (f->wb_left > 0) { program(f, off, value, size); f->wb_left--; return; }
        /* count done: expect 0x29 at the sector */
        f->cmd = 0; f->wcycle = 0; f->wb_left = -1;
        return;                                        /* 0x29 (or an abort): programming is immediate */
    }
    if (cmd == 0xf0 || cmd == 0xff) {                  /* reset */
        f->wcycle = 0; f->cmd = 0;
        set_mode(f, M_ARRAY);
        return;
    }
    if (f->cmd == 0xa0) {                              /* program word */
        program(f, off, value, size);
        f->cmd = 0; f->wcycle = 0;
        return;
    }
    switch (f->wcycle) {
    case 0:
        if (cmd == 0x98 && (w & 0xfff) == 0x55) { set_mode(f, M_CFI); return; }
        if ((w & 0xfff) == f->unlock0 && cmd == 0xaa) { f->wcycle = 1; return; }
        return;
    case 1:
        if ((w & 0xfff) == f->unlock1 && cmd == 0x55) { f->wcycle = 2; return; }
        f->wcycle = 0;
        return;
    case 2:
        if (cmd == 0x25) {                             /* Write to Buffer at a sector address */
            f->cmd = 0x25; f->wb_left = 0x10000; f->wb_sector = off;
            return;
        }
        if ((w & 0xfff) != f->unlock0) { f->wcycle = 0; return; }
        if (cmd == 0x90) { set_mode(f, M_AUTOSEL); f->wcycle = 0; return; }
        if (cmd == 0xa0) { f->cmd = 0xa0; f->wcycle = 3; return; }
        if (cmd == 0x80) { f->wcycle = 3; f->cmd = 0x80; return; }
        f->wcycle = 0;
        return;
    case 3:                                            /* after 0x80: AA */
        if (f->cmd == 0x80 && (w & 0xfff) == f->unlock0 && cmd == 0xaa) { f->wcycle = 4; return; }
        f->wcycle = 0; f->cmd = 0;
        return;
    case 4:
        if ((w & 0xfff) == f->unlock1 && cmd == 0x55) { f->wcycle = 5; return; }
        f->wcycle = 0; f->cmd = 0;
        return;
    case 5:
        if (cmd == 0x10 && (w & 0xfff) == f->unlock0) {         /* chip erase */
            memset(f->data, 0xff, f->size);
        } else if (cmd == 0x30) {                                /* sector erase */
            uint64_t s = off & ~(uint64_t)(f->sector_len - 1);
            memset(f->data + s, 0xff, f->sector_len);
        }
        if (f->blk) f->blk->dirty = true;
        f->wcycle = 0; f->cmd = 0;
        return;
    }
}

static const MemoryRegionOps fl_ops = {
    .read = fl_read, .write = fl_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { 1, 4 }, .impl = { 1, 4 },
};

PFlashCFI02 *pflash_cfi02_register(hwaddr base, const char *name, hwaddr size, BlockBackend *blk,
                                   uint32_t sector_len, int nb_mappings, int width,
                                   uint16_t id0, uint16_t id1, uint16_t id2, uint16_t id3,
                                   uint16_t unlock_addr0, uint16_t unlock_addr1, int be)
{
    PFlashCFI02 *f = g_new0(PFlashCFI02, 1);
    (void)nb_mappings; (void)be;
    f->blk = blk;
    f->size = size;
    f->sector_len = sector_len;
    f->width = width;
    f->ident[0] = id0; f->ident[1] = id1; f->ident[2] = id2; f->ident[3] = id3;
    f->unlock0 = unlock_addr0; f->unlock1 = unlock_addr1;
    f->wb_left = -1;
    memory_region_init_io(&f->mem, NULL, &fl_ops, f, name, size);
    if (blk && blk->size >= size) {
        f->data = blk->data;                       /* zero copy: the host's buffer */
    } else {
        f->data = g_malloc(size);
        memset(f->data, 0xff, size);
    }
    f->mem.ram = f->data;
    f->mem.romd_mode = true;
    /* CFI query: the basics (QRY, command set 0002, size, one erase region) */
    f->cfi[0x10] = 'Q'; f->cfi[0x11] = 'R'; f->cfi[0x12] = 'Y';
    f->cfi[0x13] = 0x02; f->cfi[0x15] = 0x40;
    f->cfi[0x1b] = 0x27; f->cfi[0x1c] = 0x36; f->cfi[0x1f] = 0x07; f->cfi[0x20] = 0x07;
    f->cfi[0x21] = 0x09; f->cfi[0x22] = 0x0c; f->cfi[0x23] = 0x01; f->cfi[0x24] = 0x00;
    f->cfi[0x25] = 0x0a; f->cfi[0x26] = 0x0d;
    f->cfi[0x27] = ctz32(size); f->cfi[0x28] = 0x02; f->cfi[0x2a] = 0x05;
    f->cfi[0x2c] = 1;
    f->cfi[0x2d] = (size / sector_len - 1) & 0xff; f->cfi[0x2e] = (size / sector_len - 1) >> 8;
    f->cfi[0x2f] = (sector_len >> 8) & 0xff; f->cfi[0x30] = sector_len >> 16;
    f->cfi[0x40] = 'P'; f->cfi[0x41] = 'R'; f->cfi[0x42] = 'I'; f->cfi[0x43] = '1'; f->cfi[0x44] = '0';
    memory_region_add_subregion(get_system_memory(), base, &f->mem);
    return f;
}
