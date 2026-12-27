/* SPDX-License-Identifier: GPL-2.0-or-later */
/* lite build: QEMU's target/arm/cpu.h; the machine sources only name the CPU type and its IRQ input */
#include "../../../qemu-shim-hw.h"
#define current_cpu ((ARMCPU *)NULL)
