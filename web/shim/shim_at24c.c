/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Our own AT24C-family I2C EEPROM for the lite engines, with the behaviour of QEMU's "at24c-eeprom" device
 * (which the QEMU machine uses): 1 address byte up to 256 bytes, else 2; the address wraps at the ROM size;
 * the address pointer is reset by a START for writing and by STOP; a read while the address is half sent
 * returns 0xFF; writes go to memory (the engine saves the bytes, there is no drive).
 * Properties: "rom-size", "address-size" (0 = derive), "writable".
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "hw/nvram/eeprom_at24c.h"

typedef struct LiteAt24c {
    I2CSlave parent_obj;
    uint32_t rsize, asize, cur;
    bool writable, changed;
    uint8_t haveaddr;
    uint8_t *mem;
} LiteAt24c;

#define MAX_EE 16
static LiteAt24c *all_ee[MAX_EE];
static int n_ee;

static int ee_event(I2CSlave *s, enum i2c_event event)
{
    LiteAt24c *ee = (LiteAt24c *)s;
    switch (event) {
    case I2C_START_SEND:
    case I2C_FINISH:
        ee->haveaddr = 0;
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t ee_recv(I2CSlave *s)
{
    LiteAt24c *ee = (LiteAt24c *)s;
    uint8_t v;
    if (ee->haveaddr > 0 && ee->haveaddr < ee->asize) return 0xff;
    v = ee->mem[ee->cur];
    ee->cur = (ee->cur + 1u) % ee->rsize;
    return v;
}

static int ee_send(I2CSlave *s, uint8_t data)
{
    LiteAt24c *ee = (LiteAt24c *)s;
    if (ee->haveaddr < ee->asize) {
        ee->cur = (ee->cur << 8) | data;
        if (++ee->haveaddr == ee->asize) ee->cur %= ee->rsize;
    } else {
        if (ee->writable) { ee->mem[ee->cur] = data; ee->changed = true; }
        ee->cur = (ee->cur + 1u) % ee->rsize;
    }
    return 0;
}

static void ee_realize(DeviceState *dev, Error **errp)
{
    LiteAt24c *ee = (LiteAt24c *)dev;
    if (!ee->rsize) { error_setg(errp, "at24c-eeprom: rom-size is 0"); return; }
    if (!ee->asize) ee->asize = ee->rsize > 256 ? 2 : 1;
    if (!ee->mem) { ee->mem = g_malloc(ee->rsize); memset(ee->mem, 0, ee->rsize); }
    if (n_ee < MAX_EE) all_ee[n_ee++] = ee;
}

static const Property ee_props[] = {
    DEFINE_PROP_UINT32("rom-size", LiteAt24c, rsize, 0),
    DEFINE_PROP_UINT32("address-size", LiteAt24c, asize, 0),
    DEFINE_PROP_BOOL("writable", LiteAt24c, writable, true),
};

static void ee_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);
    dc->realize = ee_realize;
    k->event = ee_event;
    k->recv = ee_recv;
    k->send = ee_send;
    device_class_set_props(dc, ee_props);
}

static const TypeInfo ee_info = {
    .name = "at24c-eeprom",
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(LiteAt24c),
    .class_init = ee_class_init,
};

static void ee_register(void) { type_register_static(&ee_info); }
type_init(ee_register)

I2CSlave *at24c_eeprom_init_rom(I2CBus *bus, uint8_t address, uint32_t rom_size,
                                const uint8_t *init_rom, uint32_t init_rom_size)
{
    LiteAt24c *ee = (LiteAt24c *)i2c_slave_new("at24c-eeprom", address);
    qdev_prop_set_uint32(DEVICE(ee), "rom-size", rom_size);
    ee->mem = g_malloc(rom_size);
    memset(ee->mem, 0, rom_size);
    if (init_rom) memcpy(ee->mem, init_rom, init_rom_size < rom_size ? init_rom_size : rom_size);
    i2c_slave_realize_and_unref(I2C_SLAVE(ee), bus, &error_fatal);
    return I2C_SLAVE(ee);
}

I2CSlave *at24c_eeprom_init(I2CBus *bus, uint8_t address, uint32_t rom_size)
{
    return at24c_eeprom_init_rom(bus, address, rom_size, NULL, 0);
}

uint8_t *shim_at24c_mem(int n, uint8_t *address, uint32_t *size, bool *changed)
{
    if (n < 0 || n >= n_ee) return NULL;
    if (address) *address = I2C_SLAVE(all_ee[n])->address;
    if (size) *size = all_ee[n]->rsize;
    if (changed) { *changed = all_ee[n]->changed; all_ee[n]->changed = false; }
    return all_ee[n]->mem;
}
