#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds the CPU test program (arm-none-eabi-gcc) and runs it on QEMU's rz-a1h machine (Cortex-A9) with semihosting.
# usage: build.sh OUTDIR [QEMU]
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$1; q=${2:-qemu-system-arm}
mkdir -p "$out"
arm-none-eabi-gcc -mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -marm -O2 -fno-math-errno -ffreestanding -nostdlib \
    -T "$here/link.ld" "$here/start.S" "$here/t32.S" "$here/main.c" -lgcc -o "$out/cputest.elf"
arm-none-eabi-objcopy -O binary -j .text "$out/cputest.elf" "$out/cputest.bin"
timeout 30 "$q" -M rz-a1h -display none -monitor none -serial none -semihosting -kernel "$out/cputest.bin" > "$out/qemu.out" 2>&1 || true
