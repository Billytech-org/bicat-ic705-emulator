/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * qemu-shim: an SDHC memory card on the SD bus, written from the SD Physical Layer Simplified
 * Specification's command set: CMD0 2 3 6 7 8 9 10 12 13 16 17 18 24 25 55, ACMD6 13 41 51.
 * Responses are big-endian bytes (R1/R3/R6/R7: 4, R2: 16 with its CRC7), as the controller model
 * reads them. The card's data is the drive's buffer (the host keeps it). Own code.
 */
#include "qemu-shim-hw.h"

enum { ST_IDLE, ST_READY, ST_IDENT, ST_STBY, ST_TRAN, ST_DATA, ST_RCV, ST_PRG, ST_DIS };

struct SDState {
    DeviceState parent_obj;
    BlockBackend *blk;
    int state;
    bool app;
    uint16_t rca;
    uint32_t blocklen;
    uint32_t status;              /* error bits of R1 */
    uint8_t cid[16], csd[16];
    /* data stage */
    bool reading, writing, multi;
    uint64_t addr;                /* byte address of the current block */
    uint32_t pos;                 /* byte in the current block */
    uint8_t buf[512];
    uint32_t buflen;              /* for register reads (SCR, SSR, switch status) */
    bool regread;
};

static uint8_t crc7(const uint8_t *d, int n)
{
    uint8_t crc = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; j++) {
            crc <<= 1;
            if ((b ^ crc) & 0x80) crc ^= 0x09;
            b <<= 1;
        }
    }
    return crc & 0x7f;
}

static void put_bits(uint8_t *r, int hi, int lo, uint32_t v)      /* r is a 128-bit big-endian register */
{
    for (int b = lo; b <= hi; b++, v >>= 1) {
        int byte = 15 - b / 8, bit = b % 8;
        if (v & 1) r[byte] |= 1 << bit; else r[byte] &= ~(1 << bit);
    }
}

static void card_setup(SDState *sd)
{
    uint64_t size = sd->blk ? sd->blk->size : 0;
    uint32_t c_size = size ? (uint32_t)(size / (512 * 1024)) - 1 : 0;
    memset(sd->cid, 0, 16);
    sd->cid[0] = 0x00;                                   /* manufacturer: none */
    memcpy(sd->cid + 1, "EM", 2);                        /* OEM id */
    memcpy(sd->cid + 3, "LITE0", 5);                     /* product name */
    sd->cid[8] = 0x10;                                   /* revision 1.0 */
    sd->cid[9] = 0x12; sd->cid[10] = 0x34; sd->cid[11] = 0x56; sd->cid[12] = 0x78;   /* serial */
    sd->cid[13] = 0x01; sd->cid[14] = 0x9a;              /* manufactured 2025-10 */
    sd->cid[15] = crc7(sd->cid, 15) << 1 | 1;
    memset(sd->csd, 0, 16);
    put_bits(sd->csd, 127, 126, 1);                      /* CSD version 2.0 (SDHC/SDXC) */
    put_bits(sd->csd, 119, 112, 0x0e);                   /* TAAC */
    put_bits(sd->csd, 103, 96, 0x32);                    /* TRAN_SPEED 25 MHz */
    put_bits(sd->csd, 95, 84, 0x5b5);                    /* CCC */
    put_bits(sd->csd, 83, 80, 9);                        /* READ_BL_LEN 512 */
    put_bits(sd->csd, 69, 48, c_size);
    put_bits(sd->csd, 46, 46, 1);                        /* ERASE_BLK_EN */
    put_bits(sd->csd, 45, 39, 0x7f);                     /* SECTOR_SIZE */
    put_bits(sd->csd, 28, 26, 2);                        /* R2W_FACTOR */
    put_bits(sd->csd, 25, 22, 9);                        /* WRITE_BL_LEN 512 */
    sd->csd[15] = crc7(sd->csd, 15) << 1 | 1;
}

static void card_reset(SDState *sd)
{
    sd->state = ST_IDLE;
    sd->app = false;
    sd->rca = 0;
    sd->blocklen = 512;
    sd->status = 0;
    sd->reading = sd->writing = sd->regread = false;
}

static uint32_t r1(SDState *sd)
{
    uint32_t st = sd->status | (uint32_t)sd->state << 9 | 1u << 8 | (sd->app ? 1u << 5 : 0);
    sd->status = 0;
    return st;
}

static int resp4(uint8_t *r, uint32_t v) { r[0] = v >> 24; r[1] = v >> 16; r[2] = v >> 8; r[3] = v; return 4; }

static void start_read_reg(SDState *sd, const uint8_t *data, uint32_t len)
{
    memcpy(sd->buf, data, len);
    sd->buflen = len;
    sd->pos = 0;
    sd->regread = true;
    sd->reading = true;
    sd->state = ST_DATA;
}

static void load_block(SDState *sd)
{
    if (sd->blk && sd->addr + 512 <= sd->blk->size) blk_pread(sd->blk, sd->addr, 512, sd->buf, 0);
    else { memset(sd->buf, 0, 512); sd->status |= 1u << 31; }       /* OUT_OF_RANGE */
    sd->pos = 0;
}

int sdbus_do_command(SDBus *bus, SDRequest *req, uint8_t *rsp, size_t respsz)
{
    SDState *sd = bus->card;
    bool app = sd ? sd->app : false;
    (void)respsz;
    if (!sd) return 0;
    sd->app = false;
    if (app) {
        switch (req->cmd) {
        case 6: return resp4(rsp, r1(sd));                               /* bus width */
        case 13: {                                                        /* SD status, 64 bytes */
            uint8_t ssr[64] = { 0 };
            uint32_t r = r1(sd);
            start_read_reg(sd, ssr, 64);
            return resp4(rsp, r);
        }
        case 41:                                                          /* OCR: powered up, SDHC, 3.2-3.4 V */
            if (sd->state == ST_IDLE) sd->state = ST_READY;
            return resp4(rsp, 0xC0FF8000u);
        case 51: {                                                        /* SCR, 8 bytes */
            static const uint8_t scr[8] = { 0x02, 0x35, 0x80, 0x00, 0, 0, 0, 0 };
            uint32_t r = r1(sd);
            start_read_reg(sd, scr, 8);
            return resp4(rsp, r);
        }
        default: break;                                                   /* fall through to the normal command */
        }
    }
    switch (req->cmd) {
    case 0: card_reset(sd); return 0;
    case 2: if (sd->state != ST_READY) return 0; sd->state = ST_IDENT; memcpy(rsp, sd->cid, 16); return 16;
    case 3: sd->rca = 0x1234; sd->state = ST_STBY;
        return resp4(rsp, (uint32_t)sd->rca << 16 | (uint32_t)sd->state << 9 | 1u << 8);
    case 6: {                                                             /* switch function: 64-byte status */
        uint8_t sw[64] = { 0 };
        uint32_t r = r1(sd);
        sw[0] = 0x00; sw[1] = 0x01;                                       /* max current */
        sw[13] = 0x03;                                                    /* group 1 supports 0, 1 */
        sw[16] = (req->arg & 0xf) == 1 ? 0x01 : 0x00;
        start_read_reg(sd, sw, 64);
        return resp4(rsp, r);
    }
    case 7:
        if ((req->arg >> 16) == sd->rca) { uint32_t r = r1(sd); sd->state = ST_TRAN; return resp4(rsp, r); }
        sd->state = ST_STBY;
        return 0;
    case 8: return resp4(rsp, req->arg & 0xfff);
    case 9: memcpy(rsp, sd->csd, 16); return 16;
    case 10: memcpy(rsp, sd->cid, 16); return 16;
    case 12: { uint32_t r = r1(sd); sd->reading = sd->writing = sd->regread = false; sd->state = ST_TRAN; return resp4(rsp, r); }
    case 13: return resp4(rsp, r1(sd));
    case 16: sd->blocklen = req->arg; return resp4(rsp, r1(sd));
    case 17: case 18: {
        uint32_t r = r1(sd);
        sd->addr = (uint64_t)req->arg * 512;                              /* SDHC: block addressing */
        sd->multi = req->cmd == 18;
        sd->reading = true; sd->writing = false; sd->regread = false;
        sd->state = ST_DATA;
        load_block(sd);
        return resp4(rsp, r);
    }
    case 24: case 25: {
        uint32_t r = r1(sd);
        sd->addr = (uint64_t)req->arg * 512;
        sd->multi = req->cmd == 25;
        sd->writing = true; sd->reading = false;
        sd->pos = 0;
        sd->state = ST_RCV;
        return resp4(rsp, r);
    }
    case 55: sd->app = true; return resp4(rsp, r1(sd));
    default:
        sd->status |= 1u << 22;                                           /* ILLEGAL_COMMAND */
        return 0;
    }
}

void sdbus_read_data(SDBus *bus, void *buf, size_t length)
{
    SDState *sd = bus->card;
    uint8_t *b = buf;
    if (!sd || !sd->reading) { memset(buf, 0, length); return; }
    for (size_t i = 0; i < length; i++) {
        if (sd->regread) {
            b[i] = sd->pos < sd->buflen ? sd->buf[sd->pos] : 0;
            if (++sd->pos >= sd->buflen) { sd->reading = sd->regread = false; sd->state = ST_TRAN; }
            if (!sd->reading) { memset(b + i + 1, 0, length - i - 1); return; }
            continue;
        }
        b[i] = sd->buf[sd->pos++];
        if (sd->pos == 512) {
            if (sd->multi) { sd->addr += 512; load_block(sd); }
            else { sd->reading = false; sd->state = ST_TRAN; memset(b + i + 1, 0, length - i - 1); return; }
        }
    }
}

void sdbus_write_data(SDBus *bus, const void *buf, size_t length)
{
    SDState *sd = bus->card;
    const uint8_t *b = buf;
    if (!sd || !sd->writing) return;
    for (size_t i = 0; i < length; i++) {
        sd->buf[sd->pos++] = b[i];
        if (sd->pos == 512) {
            if (sd->blk && sd->addr + 512 <= sd->blk->size) {
                blk_pwrite(sd->blk, sd->addr, 512, sd->buf, 0);
            }
            sd->addr += 512;
            sd->pos = 0;
            if (!sd->multi) { sd->writing = false; sd->state = ST_TRAN; return; }
        }
    }
}

void sdbus_write_byte(SDBus *sd, uint8_t value) { sdbus_write_data(sd, &value, 1); }
uint8_t sdbus_read_byte(SDBus *sd) { uint8_t v; sdbus_read_data(sd, &v, 1); return v; }
bool sdbus_data_ready(SDBus *bus) { return bus->card && bus->card->reading; }
bool sdbus_get_inserted(SDBus *bus) { return bus->card != NULL; }
bool sdbus_get_readonly(SDBus *bus) { (void)bus; return false; }

static void sd_realize(DeviceState *dev, Error **errp)
{
    SDState *sd = (SDState *)dev;
    (void)errp;
    card_setup(sd);
}
static void sd_reset(DeviceState *dev) { card_reset((SDState *)dev); }
static const Property sd_props[] = { DEFINE_PROP_DRIVE("drive", SDState, blk) };
static void sd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    (void)data;
    dc->realize = sd_realize;
    device_class_set_legacy_reset(dc, sd_reset);
    device_class_set_props(dc, sd_props);
}
static const TypeInfo sd_type = { .name = TYPE_SD_CARD, .parent = TYPE_DEVICE, .instance_size = sizeof(SDState),
                                  .class_init = sd_class_init };
static void sd_register(void) { type_register_static(&sd_type); }
type_init(sd_register)
