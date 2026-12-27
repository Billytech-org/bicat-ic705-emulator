/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Lock-step check of our ARMv7-A interpreter against QEMU on the real firmware, without device models:
 * QEMU (with the recorder plugin rec_plugin.c) writes the PC of every executed instruction and the value of
 * every I/O load; this program runs the same flash image on our interpreter, answers its I/O loads from the
 * recording, raises the IRQ where QEMU took one, and stops at the first instruction whose address differs.
 * I/O stores are dropped (the recording already carries their effect on later loads).
 *
 * usage: replay FLASH.bin REC.bin [-b]
 * -b: benchmark: run free (batches of 1 M instructions, no PC comparison, I/O loads answered in recorded order)
 *     for as many instructions as the recording holds; valid only for a stretch without interrupts.
 */
#include <time.h>
#include "../../core/armv7.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *pr[ARM_PAGES], *pw[ARM_PAGES];
static uint32_t *rec;
static size_t nrec, ri;
static int bad;
static uint32_t hist[32];
static unsigned hn;

static uint8_t cpg[0x520];       /* CPG main (0x500) + deep standby (0x20): plain RAM in the QEMU machine */

static uint8_t *cpg_at(uint32_t pa, int size)
{
    if (pa >= 0xfcfe0000u && pa + size <= 0xfcfe0500u) return cpg + (pa - 0xfcfe0000u);
    if (pa >= 0xfcff1800u && pa + size <= 0xfcff1820u) return cpg + 0x500 + (pa - 0xfcff1800u);
    return NULL;
}

static uint32_t bus_read(void *o, uint32_t pa, int size)
{
    uint8_t *m = cpg_at(pa, size);
    (void)o;
    if (m) { uint32_t v = 0; memcpy(&v, m, size); return v; }
    if (ri + 2 < nrec && (rec[ri] & 1)) {
        uint32_t sz = 1u << (rec[ri] >> 1), a = rec[ri + 1], v = rec[ri + 2];
        if (a == pa && (int)sz == size) { ri += 3; return v; }
        fprintf(stderr, "I/O load mismatch: core %08x/%d, recording %08x/%u\n", pa, size, a, sz);
    } else {
        fprintf(stderr, "I/O load %08x/%d not in the recording\n", pa, size);
    }
    bad = 1;
    return 0;
}

static void bus_write(void *o, uint32_t pa, uint32_t v, int size)
{
    uint8_t *m = cpg_at(pa, size);
    (void)o;
    if (m) memcpy(m, &v, size);
}

static void undef_hook(ArmCpu *c, uint32_t insn, uint32_t pc)
{
    fprintf(stderr, "UNDEFINED %08x at %08x (cpsr %08x)\n", insn, pc, c->cpsr);
}

static void map(uint32_t base, uint32_t size, uint8_t *host, int writable)
{
    uint32_t i;
    for (i = 0; i < size >> 12; i++) {
        pr[(base >> 12) + i] = host + ((size_t)i << 12);
        if (writable) pw[(base >> 12) + i] = host + ((size_t)i << 12);
    }
}

static void *load(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    void *b;
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    b = malloc(*n + 16);
    if (fread(b, 1, *n, f) != *n) { perror(p); exit(2); }
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    static ArmCpu cpu;
    ArmCpu *c = &cpu;
    size_t fn, rn, i, n;
    uint8_t *flash, *ram = calloc(1, 0xA00000);
    ArmBus bus = { NULL, bus_read, bus_write };
    uint64_t steps = 0, irqs = 0, wakes = 0;
    if (argc < 3) { fprintf(stderr, "usage: replay FLASH.bin REC.bin\n"); return 2; }
    flash = load(argv[1], &fn);
    rec = load(argv[2], &rn);
    nrec = rn / 4;
    map(0x18000000u, (uint32_t)(fn & ~0xfffu), flash, 0);
    map(0x20000000u, 0xA00000, ram, 1);
    arm_init(c, pr, pw, bus);
    c->r[15] = 0x18000000u;
    c->undef_hook = undef_hook;
    if (argc > 3 && !strcmp(argv[3], "-b")) {
        uint64_t total = 0;
        struct timespec t0, t1;
        for (i = 0; i < nrec; i++) total += !(rec[i] & 1);
        /* the I/O loads are answered in order: skip the PC words */
        for (i = 0, n = 0; i < nrec; i++) {
            if (rec[i] & 1) { rec[n++] = rec[i]; rec[n++] = rec[i + 1]; rec[n++] = rec[i + 2]; i += 2; }
        }
        nrec = n; ri = 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (c->insns < total - (1 << 20) && !bad) arm_run(c, 1 << 20);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        {
            double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
            fprintf(stderr, "benchmark: %llu instructions in %.3f s = %.1f M/s, pc %08x%s\n", (unsigned long long)c->insns,
                    s, c->insns / s / 1e6, c->r[15], bad ? " (I/O mismatch)" : "");
        }
        return 0;
    }
    while (ri < nrec && !bad) {
        uint32_t want;
        while (ri < nrec && (rec[ri] & 1)) {
            fprintf(stderr, "recording has an I/O load the core did not make: %08x at step %llu\n", rec[ri + 1], (unsigned long long)steps);
            bad = 1;
            break;
        }
        if (bad) break;
        want = rec[ri];
        if (c->r[15] != want || c->halted) {
            uint32_t vbase = (c->sctlr & (1u << 13)) ? 0xffff0000u : c->vbar;
            if (want == vbase + 0x18) { c->irq_line = 1; c->pending = 1; irqs++; }
            else if (c->halted && c->r[15] == want) { c->halted = 0; wakes++; }
            else {
                fprintf(stderr, "DIVERGED at step %llu: core pc %08x, QEMU pc %08x (cpsr %08x, halted %d)\n",
                        (unsigned long long)steps, c->r[15], want, c->cpsr, c->halted);
                bad = 2;
                break;
            }
        }
        ri++;
        hist[hn++ & 31] = want;
        if (arm_run(c, 1) != 1 && !bad) {
            fprintf(stderr, "core did not execute at step %llu (pc %08x)\n", (unsigned long long)steps, c->r[15]);
            bad = 3;
        }
        c->irq_line = 0;
        steps++;
    }
    fprintf(stderr, "%llu instructions in lock-step, %llu IRQs, %llu WFE/WFI wake-ups, %s\n",
            (unsigned long long)steps, (unsigned long long)irqs, (unsigned long long)wakes, bad ? "STOPPED" : "end of recording");
    if (bad) {
        fprintf(stderr, "last PCs:");
        for (i = 0; i < 32; i++) fprintf(stderr, " %08x", hist[(hn + i) & 31]);
        fprintf(stderr, "\nregs:");
        for (i = 0; i < 16; i++) fprintf(stderr, " %08x", c->r[i]);
        fprintf(stderr, " cpsr %08x sctlr %08x\n", c->cpsr, c->sctlr);
    }
    return bad ? 1 : 0;
}
