/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A small Cortex-A9 (ARMv7-A, uniprocessor, no Security Extensions in use) interpreter for the
 * single-threaded web build of the IC-705 machine (native and wasm).
 *
 * Grown from the TH-D7x project's own ARM926EJ-S interpreter (web/core/arm926.c there, commit c1f3945):
 * same structure (page maps, soft TLB, fetch cache, bus callbacks), with the ARMv7-A parts added:
 * short-descriptor MMU with TTBR0/TTBR1/TTBCR, AP[2], XN; VBAR; the v7 cp15 registers; v6/v7 ARM
 * instructions; Thumb-2; VFPv3 / NEON (the subset the firmware runs, see web/README.md).
 *
 * Behaviour follows qemu-system-arm -cpu cortex-a9 where the architecture leaves a choice, so that
 * lock-step traces against QEMU compare exactly.
 */
#ifndef ARMV7_H
#define ARMV7_H

#include <stdint.h>
#include <stddef.h>

#define ARM_PAGE_BITS 12
#define ARM_PAGES     (1u << (32 - ARM_PAGE_BITS))
#define ARM_TLB_SIZE  256

enum { ARM_MODE_USR = 0x10, ARM_MODE_FIQ = 0x11, ARM_MODE_IRQ = 0x12, ARM_MODE_SVC = 0x13,
       ARM_MODE_ABT = 0x17, ARM_MODE_UND = 0x1B, ARM_MODE_SYS = 0x1F };

typedef struct ArmTlbEntry {
    uint32_t tag;          /* (va >> 12) | 1 when valid, 0 = empty */
    uint32_t pa;           /* physical page base */
    uint8_t *host;         /* host pointer of the page, or NULL = I/O */
} ArmTlbEntry;

typedef struct ArmCpu ArmCpu;

typedef struct ArmBus {
    void *opaque;
    /* I/O (and anything not in the fast page maps). size = 1, 2, 4. */
    uint32_t (*read)(void *opaque, uint32_t pa, int size);
    void (*write)(void *opaque, uint32_t pa, uint32_t val, int size);
} ArmBus;

struct ArmCpu {
    uint32_t r[16];
    uint32_t cpsr;            /* NZCVQ, IT, GE, E, A, I, F, T, mode */
    uint32_t spsr;            /* of the current mode (0 in usr/sys) */
    /* banks: 0 usr/sys, 1 fiq, 2 irq, 3 svc, 4 abt, 5 und */
    uint32_t bank_r13[6], bank_r14[6], bank_spsr[6];
    uint32_t usr_r8_12[5], fiq_r8_12[5];

    /* cp15 (v7) */
    uint32_t sctlr, actlr, cpacr, ttbr0, ttbr1, ttbcr, dacr, dfsr, ifsr, dfar, ifar, par;
    uint32_t prrr, nmrr, vbar, contextid, tpidr[3], csselr, cbar;

    /* VFPv3-D32 / NEON */
    uint64_t d[32];
    uint32_t fpscr, fpexc;

    /* exclusive monitor (LDREX/STREX) */
    uint32_t excl_addr;       /* 1 = open (addresses are aligned), ~0 = closed */
    int excl_size;

    /* interrupt inputs (levels) */
    int irq_line, fiq_line;
    int halted;               /* in WFI / WFE */
    int event;                /* event register (SEV, exceptions) */
    int wfe_is_nop;           /* 1: WFE never sleeps (QEMU's TCG treats it as a yield) */
    int pending;              /* re-check exceptions before the next insn */
    int stop_req;             /* host: leave arm_run after this insn */
    /* idle hint: taking the branch at idle_branch to idle_target sleeps like WFI (0 = off). */
    uint32_t idle_branch, idle_target;
    uint32_t idle_branch2, idle_branch3;
    uint64_t idle_hits;

    uint64_t insns;           /* executed instructions */

    /* physical page maps: host pointer per 4 KiB page, read and write separately */
    uint8_t **pmap_r, **pmap_w;
    ArmBus bus;

    /* soft TLB: [user][kind 0=r 1=w 2=x] */
    ArmTlbEntry tlb[2][3][ARM_TLB_SIZE];

    /* instruction fetch cache: page of the current PC */
    uint32_t fetch_tag;       /* va page | 1, 0 = invalid */
    uint8_t *fetch_host;      /* host ptr of that page, NULL = use bus */
    uint32_t fetch_pa;
    int fetch_user;

    /* set during an insn when it took an abort (stop the insn) */
    int exc;

    /* hooks */
    void (*undef_hook)(ArmCpu *, uint32_t insn, uint32_t pc); /* before the UND exception, may be NULL */
    int trace;                /* 1: print state per insn to trace_fp */
    void *trace_fp;
};

void arm_init(ArmCpu *c, uint8_t **pmap_r, uint8_t **pmap_w, ArmBus bus);
void arm_reset(ArmCpu *c);
/* Run up to n instructions; stops early when halted (WFI/WFE) with nothing pending. Returns executed. */
uint64_t arm_run(ArmCpu *c, uint64_t n);
void arm_set_irq(ArmCpu *c, int level);
void arm_set_fiq(ArmCpu *c, int level);
void arm_tlb_flush(ArmCpu *c);
/* Debug/host access through the MMU, privileged: returns 0 on fault */
int arm_virt_to_phys(ArmCpu *c, uint32_t va, uint32_t *pa);
uint32_t arm_get_reg(ArmCpu *c, int mode, int n);

#endif
