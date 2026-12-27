/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Runs the CPU test program (build.sh) on our interpreter, with the same memory map as QEMU's rz-a1h machine
 * (flash window 0x18000000, RAM 0x20000000) and the two semihosting calls the program uses.
 * usage: run_core cputest.bin
 */
#include "../../core/armv7.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *pr[ARM_PAGES], *pw[ARM_PAGES];
static int stop;

static uint32_t bus_read(void *o, uint32_t pa, int size) { (void)o; (void)size; fprintf(stderr, "bus read %08x\n", pa); return 0; }
static void bus_write(void *o, uint32_t pa, uint32_t v, int size) { (void)o; (void)size; fprintf(stderr, "bus write %08x = %08x\n", pa, v); }

static void undef_hook(ArmCpu *c, uint32_t insn, uint32_t pc)
{
    fprintf(stderr, "UNDEFINED %08x at %08x (cpsr %08x)\n", insn, pc, c->cpsr);
    stop = 1;
}

static void map(uint32_t base, uint32_t size, uint8_t *host, int writable)
{
    uint32_t i;
    for (i = 0; i < size >> ARM_PAGE_BITS; i++) {
        pr[(base >> ARM_PAGE_BITS) + i] = host + ((size_t)i << ARM_PAGE_BITS);
        if (writable) pw[(base >> ARM_PAGE_BITS) + i] = host + ((size_t)i << ARM_PAGE_BITS);
    }
}

int main(int argc, char **argv)
{
    static ArmCpu cpu;
    ArmCpu *c = &cpu;
    uint8_t *flash = calloc(1, 1 << 20), *ram = calloc(1, 0xA00000), *vec = calloc(1, 4096);
    FILE *f;
    size_t n;
    uint64_t steps = 0;
    ArmBus bus = { NULL, bus_read, bus_write };
    if (argc < 2) return 2;
    f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    n = fread(flash, 1, 1 << 20, f);
    fclose(f);
    (void)n;
    map(0x18000000u, 1 << 20, flash, 0);
    map(0x20000000u, 0xA00000, ram, 1);
    /* SVC vector: movs pc, lr (semihosting is handled before it runs) */
    vec[8] = 0x0e; vec[9] = 0xf0; vec[10] = 0xb0; vec[11] = 0xe1;
    map(0, 4096, vec, 0);
    arm_init(c, pr, pw, bus);
    c->r[15] = 0x18000000u;
    c->undef_hook = undef_hook;
    while (!stop && steps < 50000000ull) {
        uint32_t ipa;
        if (!(c->cpsr & 0x20) && arm_virt_to_phys(c, c->r[15], &ipa) && pr[ipa >> 12]
            && !memcmp(pr[ipa >> 12] + (ipa & 0xfff), "\x56\x34\x12\xef", 4)) {   /* svc 0x123456: semihosting, no exception (as QEMU) */
            uint32_t op = c->r[0], a = c->r[1];
            c->r[15] += 4;
            if (op == 0x18) break;
            if (op == 4) {
                uint32_t pa;
                char ch;
                while (arm_virt_to_phys(c, a, &pa) && pr[pa >> 12] && (ch = pr[pa >> 12][pa & 0xfff]) != 0) {
                    putchar(ch);
                    a++;
                }
            }
            continue;
        }
        steps += arm_run(c, 1);
        if (c->halted) { fprintf(stderr, "halted at %08x\n", c->r[15]); break; }
    }
    fprintf(stderr, "%llu instructions, pc %08x cpsr %08x\n", (unsigned long long)c->insns, c->r[15], c->cpsr);
    return stop;
}
