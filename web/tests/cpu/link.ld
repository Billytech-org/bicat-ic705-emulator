/* SPDX-License-Identifier: GPL-2.0-or-later */
/* text in the rz-a1h flash window (XIP entry 0x18000000), zero-initialised data in its RAM */
ENTRY(_start)
SECTIONS {
  . = 0x18000000;
  .text : { *(.text.start) *(.text*) *(.rodata*) }
  . = 0x20000000;
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
}
