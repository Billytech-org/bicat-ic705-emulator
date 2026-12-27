/* SPDX-License-Identifier: GPL-2.0-or-later */
/* lite build: QEMU's hw/nvram/eeprom_at24c.h API, served by shim_at24c.c (our own model) */
#pragma once
#include "../../../qemu-shim-hw.h"
I2CSlave *at24c_eeprom_init(I2CBus *bus, uint8_t address, uint32_t rom_size);
I2CSlave *at24c_eeprom_init_rom(I2CBus *bus, uint8_t address, uint32_t rom_size,
                                const uint8_t *init_rom, uint32_t init_rom_size);
/* web engine: the EEPROMs on all buses, for settings load/save (n = index, NULL past the last) */
uint8_t *shim_at24c_mem(int n, uint8_t *address, uint32_t *size, bool *changed);
