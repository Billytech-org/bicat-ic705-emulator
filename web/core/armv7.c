/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM926EJ-S interpreter (ARMv5TE, ARM and Thumb state; no Jazelle, no VFP).
 * See arm926.h. Own code of the TH-D7x emulator.
 */
#include "armv7.h"
#include <string.h>
#include <stdio.h>

#define CPSR_N (1u << 31)
#define CPSR_Z (1u << 30)
#define CPSR_C (1u << 29)
#define CPSR_V (1u << 28)
#define CPSR_Q (1u << 27)
#define CPSR_A (1u << 8)
#define CPSR_I (1u << 7)
#define CPSR_F (1u << 6)
#define CPSR_T (1u << 5)
#define CPSR_E (1u << 9)
#define CPSR_GE (0xfu << 16)
#define CPSR_IT 0x0600fc00u

#define ARM_MIDR 0x410fc090u     /* Cortex-A9 r0p0, as QEMU */
#define ARM_CTR  0x80038003u
#define ARM_RESET_SCTLR 0x00c50078u

/* per-instruction context */
static uint32_t g_npc;          /* address of the next instruction */
static uint32_t g_pc;           /* address of this instruction */

static inline uint32_t ror32(uint32_t v, unsigned s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }

static inline int bank_of(uint32_t mode)
{
    switch (mode & 0x1f) {
    case ARM_MODE_FIQ: return 1;
    case ARM_MODE_IRQ: return 2;
    case ARM_MODE_SVC: return 3;
    case ARM_MODE_ABT: return 4;
    case ARM_MODE_UND: return 5;
    default: return 0;
    }
}

static inline int is_user(ArmCpu *c) { return (c->cpsr & 0x1f) == ARM_MODE_USR; }

/* ---------------------------------------------------------------- modes */

static void switch_bank(ArmCpu *c, uint32_t oldmode, uint32_t newmode)
{
    int ob = bank_of(oldmode), nb = bank_of(newmode);
    if (ob == nb)
        return;
    c->bank_r13[ob] = c->r[13];
    c->bank_r14[ob] = c->r[14];
    c->bank_spsr[ob] = c->spsr;
    if (ob == 1) {
        memcpy(c->fiq_r8_12, &c->r[8], 20);
        memcpy(&c->r[8], c->usr_r8_12, 20);
    } else if (nb == 1) {
        memcpy(c->usr_r8_12, &c->r[8], 20);
        memcpy(&c->r[8], c->fiq_r8_12, 20);
    }
    c->r[13] = c->bank_r13[nb];
    c->r[14] = c->bank_r14[nb];
    c->spsr = c->bank_spsr[nb];
}

static void cpsr_write(ArmCpu *c, uint32_t v)
{
    uint32_t old = c->cpsr;
    if ((old ^ v) & 0x1f) {
        switch_bank(c, old, v);
        if (((old & 0x1f) == ARM_MODE_USR) != ((v & 0x1f) == ARM_MODE_USR))
            c->fetch_tag = 0;
    }
    c->cpsr = v;
    c->pending = 1;
}

uint32_t arm_get_reg(ArmCpu *c, int mode, int n)
{
    int cb = bank_of(c->cpsr), b = bank_of(mode);
    if (cb == b || n < 8 || n == 15)
        return c->r[n];
    if (n < 13) {
        if (b == 1) return c->fiq_r8_12[n - 8];
        if (cb == 1) return c->usr_r8_12[n - 8];
        return c->r[n];
    }
    return n == 13 ? c->bank_r13[b] : c->bank_r14[b];
}

/* user-bank register access for LDM/STM ^ */
static uint32_t user_reg(ArmCpu *c, int n)
{
    return arm_get_reg(c, ARM_MODE_USR, n);
}

static void set_user_reg(ArmCpu *c, int n, uint32_t v)
{
    int cb = bank_of(c->cpsr);
    if (cb == 0 || n < 8 || n == 15) { c->r[n] = v; return; }
    if (n < 13) {
        if (cb == 1) c->usr_r8_12[n - 8] = v; else c->r[n] = v;
        return;
    }
    if (n == 13) c->bank_r13[0] = v; else c->bank_r14[0] = v;
}

/* ---------------------------------------------------------------- MMU */

void arm_tlb_flush(ArmCpu *c)
{
    memset(c->tlb, 0, sizeof(c->tlb));
    c->fetch_tag = 0;
}

static uint32_t phys_read32(ArmCpu *c, uint32_t pa)
{
    uint8_t *h = c->pmap_r[pa >> ARM_PAGE_BITS];
    uint32_t v;
    if (h) { memcpy(&v, h + (pa & 0xffc), 4); return v; }
    return c->bus.read(c->bus.opaque, pa & ~3u, 4);
}

/* v7 access permissions AP[2:0] (SCTLR.AFE = 0) */
static int ap_ok(unsigned ap, int write, int user)
{
    switch (ap) {
    case 0: return 0;
    case 1: return !user;
    case 2: return !user || !write;
    case 3: return 1;
    case 5: return !user && !write;
    case 6: case 7: return !write;
    default: return 0;               /* 4: reserved */
    }
}

/* v7 short-descriptor walk. Returns 0 or the FSR status (domain in bits 7:4, FS[4] in bit 10).
 * *uniform: the whole 4 KiB page has the same mapping and rights (always, in v7). */
static uint32_t mmu_walk(ArmCpu *c, uint32_t va, int kind, int user, uint32_t *pa, int *uniform)
{
    unsigned n = c->ttbcr & 7;
    uint32_t base, l1, l2, dom, dacr, ap, xn;
    int section;
    *uniform = 1;
    if (n && (va >> (32 - n)) != 0) {
        if (c->ttbcr & 0x20) return 0x5;         /* PD1 */
        l1 = phys_read32(c, (c->ttbr1 & 0xffffc000u) | ((va >> 20) << 2));
    } else {
        if (c->ttbcr & 0x10) return 0x5;         /* PD0 */
        base = c->ttbr0 & ~((1u << (14 - n)) - 1);
        l1 = phys_read32(c, base | (((va >> 20) & (0xfffu >> n)) << 2));
    }
    dom = (l1 >> 5) & 15;
    switch (l1 & 3) {
    case 0:
    case 3:                                      /* (PXN tables / reserved: fault, as without LPAE) */
        return 0x5;
    case 2:
        section = 1;
        if (l1 & (1u << 18)) {                   /* supersection, domain 0 */
            dom = 0;
            *pa = (l1 & 0xff000000u) | (va & 0x00ffffffu);
        } else {
            *pa = (l1 & 0xfff00000u) | (va & 0x000fffffu);
        }
        ap = ((l1 >> 10) & 3) | ((l1 >> 13) & 4);
        xn = (l1 >> 4) & 1;
        break;
    default:
        section = 0;
        l2 = phys_read32(c, (l1 & 0xfffffc00u) | ((va >> 10) & 0x3fc));
        switch (l2 & 3) {
        case 0:
            return (dom << 4) | 0x7;
        case 1:                                  /* large 64K */
            *pa = (l2 & 0xffff0000u) | (va & 0xffff);
            xn = (l2 >> 15) & 1;
            break;
        default:                                 /* small 4K, XN in bit 0 */
            *pa = (l2 & 0xfffff000u) | (va & 0xfff);
            xn = l2 & 1;
            break;
        }
        ap = ((l2 >> 4) & 3) | ((l2 >> 7) & 4);
        break;
    }
    dacr = (c->dacr >> (dom * 2)) & 3;
    if (dacr == 0 || dacr == 2)
        return (dom << 4) | (section ? 0x9 : 0xB);
    if (dacr == 1 && (!ap_ok(ap, kind == 1, user) || (kind == 2 && xn)))
        return (dom << 4) | (section ? 0xD : 0xF);
    return 0;
}

int arm_virt_to_phys(ArmCpu *c, uint32_t va, uint32_t *pa)
{
    int u;
    if (!(c->sctlr & 1)) { *pa = va; return 1; }
    return mmu_walk(c, va, 0, 0, pa, &u) == 0;
}

/* kind: 0 read, 1 write, 2 exec. Returns the TLB entry or NULL on fault (exception state set). */
static ArmTlbEntry *tlb_fill(ArmCpu *c, uint32_t va, int kind, int user, ArmTlbEntry *e, ArmTlbEntry *tmp)
{
    uint32_t pa, fsr;
    int uniform = 1;
    if (!(c->sctlr & 1)) {
        pa = va;
    } else {
        fsr = mmu_walk(c, va, kind, user, &pa, &uniform);
        if (fsr) {
            c->exc = kind == 2 ? 2 : 1;
            if (kind == 2) {
                c->ifsr = fsr & ~0xf0u;
                c->ifar = va;
            } else {
                c->dfsr = fsr | (kind == 1 ? 0x800u : 0);
                c->dfar = va;
            }
            return NULL;
        }
    }
    if (!uniform)
        e = tmp;
    e->tag = (va & ~0xfffu) | 1;
    e->pa = pa & ~0xfffu;
    e->host = (kind == 1 ? c->pmap_w : c->pmap_r)[pa >> ARM_PAGE_BITS];
    return e;
}

static inline ArmTlbEntry *tlb_get(ArmCpu *c, uint32_t va, int kind, int user, ArmTlbEntry *tmp)
{
    ArmTlbEntry *e = &c->tlb[user][kind][(va >> 12) & (ARM_TLB_SIZE - 1)];
    if (e->tag == ((va & ~0xfffu) | 1))
        return e;
    return tlb_fill(c, va, kind, user, e, tmp);
}

static inline uint32_t fcse(ArmCpu *c, uint32_t va) { (void)c; return va; }

/* QEMU semantics: plain accesses may be unaligned unless SCTLR.A is set or the MMU is off
 * (memory is Device then); LDM/STM/SWP/LDRD/STRD always need alignment (force=1). */
static int align_fault_f(ArmCpu *c, uint32_t va, int size, int force)
{
    if ((va & (size - 1)) && (force || (c->sctlr & 2) || !(c->sctlr & 1))) {
        c->exc = 1;
        c->dfsr = 0x1;
        c->dfar = va;
        return 1;
    }
    return 0;
}
#define align_fault(c, va, size) align_fault_f(c, va, size, 0)

static uint32_t rd_slow(ArmCpu *c, uint32_t va, int size, int user)
{
    ArmTlbEntry tmp, *e;
    uint32_t v;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return 0;
    if ((va & 0xfff) + size > 0x1000) {      /* page-crossing: byte-wise */
        int i;
        for (v = 0, i = 0; i < size && !c->exc; i++)
            v |= rd_slow(c, va + i, 1, user) << (8 * i);
        return c->exc ? 0 : v;
    }
    e = tlb_get(c, va, 0, user, &tmp);
    if (!e)
        return 0;
    if (e->host) {
        uint8_t *p = e->host + (va & 0xfff);
        if (size == 4) { memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t h; memcpy(&h, p, 2); return h; }
        return *p;
    }
    return c->bus.read(c->bus.opaque, e->pa | (va & 0xfff), size);
}

static void wr_slow(ArmCpu *c, uint32_t va, uint32_t v, int size, int user)
{
    ArmTlbEntry tmp, *e;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return;
    if ((va & 0xfff) + size > 0x1000) {
        int i;
        for (i = 0; i < size && !c->exc; i++)
            wr_slow(c, va + i, (v >> (8 * i)) & 0xff, 1, user);
        return;
    }
    e = tlb_get(c, va, 1, user, &tmp);
    if (!e)
        return;
    if (e->host) {
        uint8_t *p = e->host + (va & 0xfff);
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = v; memcpy(p, &h, 2); }
        else *p = v;
        return;
    }
    c->bus.write(c->bus.opaque, e->pa | (va & 0xfff), v, size);
}

/* inline fast paths: an aligned access through a TLB hit on RAM (cannot cross a page, cannot fault) */
static inline uint32_t rd(ArmCpu *c, uint32_t va, int size, int user)
{
    const ArmTlbEntry *e = &c->tlb[user][0][(va >> 12) & (ARM_TLB_SIZE - 1)];
    if (__builtin_expect(e->tag == ((va & ~0xfffu) | 1) && e->host && !(va & (size - 1)), 1)) {
        const uint8_t *p = e->host + (va & 0xfff);
        uint32_t v;
        if (size == 4) { memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t h; memcpy(&h, p, 2); return h; }
        return *p;
    }
    return rd_slow(c, va, size, user);
}
static inline void wr(ArmCpu *c, uint32_t va, uint32_t v, int size, int user)
{
    const ArmTlbEntry *e = &c->tlb[user][1][(va >> 12) & (ARM_TLB_SIZE - 1)];
    if (__builtin_expect(e->tag == ((va & ~0xfffu) | 1) && e->host && !(va & (size - 1)), 1)) {
        uint8_t *p = e->host + (va & 0xfff);
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = v; memcpy(p, &h, 2); }
        else *p = v;
        return;
    }
    wr_slow(c, va, v, size, user);
}

/* QEMU does not rotate unaligned LDR on v5: a plain unaligned access (or an alignment fault) */
static inline uint32_t ld32(ArmCpu *c, uint32_t a, int u) { return rd(c, a, 4, u); }
static inline void st32(ArmCpu *c, uint32_t a, uint32_t v, int u) { wr(c, a, v, 4, u); }

/* instruction fetch; returns 0 on prefetch abort */
static int fetch_slow(ArmCpu *c, uint32_t pc, uint32_t *insn, int size);

static inline int fetch(ArmCpu *c, uint32_t pc, uint32_t *insn, int size)
{
    if (c->fetch_tag == ((pc & ~0xfffu) | 1) && c->fetch_host) {
        if (size == 4) memcpy(insn, c->fetch_host + (pc & 0xfff), 4);
        else { uint16_t h; memcpy(&h, c->fetch_host + (pc & 0xfff), 2); *insn = h; }
        return 1;
    }
    return fetch_slow(c, pc, insn, size);
}

static int fetch_slow(ArmCpu *c, uint32_t pc, uint32_t *insn, int size)
{
    uint32_t va = fcse(c, pc);
    int user = is_user(c);
    if (c->fetch_tag != ((va & ~0xfffu) | 1)) {
        ArmTlbEntry tmp, *e = tlb_get(c, va, 2, user, &tmp);
        if (!e) {
            return 0;
        }
        c->fetch_tag = e == &tmp ? 0 : e->tag;
        c->fetch_host = e->host;
        c->fetch_pa = e->pa;
        if (e == &tmp) {   /* non-uniform page: fetch through it once */
            if (e->host) {
                if (size == 4) memcpy(insn, e->host + (va & 0xfff), 4);
                else { uint16_t h; memcpy(&h, e->host + (va & 0xfff), 2); *insn = h; }
            } else {
                *insn = c->bus.read(c->bus.opaque, e->pa | (va & 0xfff), size);
            }
            return 1;
        }
    }
    if (c->fetch_host) {
        if (size == 4) memcpy(insn, c->fetch_host + (va & 0xfff), 4);
        else { uint16_t h; memcpy(&h, c->fetch_host + (va & 0xfff), 2); *insn = h; }
    } else {
        *insn = c->bus.read(c->bus.opaque, c->fetch_pa | (va & 0xfff), size);
    }
    return 1;
}

/* ---------------------------------------------------------------- exceptions */

/* mask bits as QEMU: UND/SVC set I; aborts and IRQ set A|I; FIQ A|I|F */
static void take_exception(ArmCpu *c, uint32_t mode, uint32_t off, uint32_t lr, int fiq)
{
    uint32_t old = c->cpsr;
    uint32_t n = (old & ~(0x1fu | CPSR_T | CPSR_IT | CPSR_E)) | mode | CPSR_I | (fiq ? CPSR_F : 0)
                 | ((mode == ARM_MODE_UND || mode == ARM_MODE_SVC) ? 0 : CPSR_A)
                 | ((c->sctlr & (1u << 30)) ? CPSR_T : 0) | ((c->sctlr & (1u << 25)) ? CPSR_E : 0);
    cpsr_write(c, n);
    c->spsr = old;
    c->r[14] = lr;
    g_npc = ((c->sctlr & (1u << 13)) ? 0xffff0000u : c->vbar) + off;
    c->halted = 0;
    c->excl_addr = ~0u;
}

void arm_set_irq(ArmCpu *c, int level) { c->irq_line = level; c->pending = 1; }
void arm_set_fiq(ArmCpu *c, int level) { c->fiq_line = level; c->pending = 1; }

static void undef(ArmCpu *c, uint32_t insn)
{
    /* LR_und = address + 4 in ARM state, address + 2 in Thumb state for 16- AND 32-bit instructions (ARMv7
     * TakeUndefInstrException: PC-2 with PC = address+4; QEMU: offset 2 from pc_curr). The firmware's lazy-VFP
     * handler resumes at LR-2; +4 for Thumb-2 resumed mid-instruction and hung the lite boot at 13 s. */
    uint32_t lr = g_pc + ((c->cpsr & CPSR_T) ? 2 : 4);
    if (c->undef_hook)
        c->undef_hook(c, insn, g_pc);
    take_exception(c, ARM_MODE_UND, 0x04, lr, 0);
}

/* ---------------------------------------------------------------- helpers */

static inline void set_nz(ArmCpu *c, uint32_t r)
{
    c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z)) | (r & CPSR_N) | (r ? 0 : CPSR_Z);
}

static inline void set_nzcv(ArmCpu *c, uint32_t r, int cf, int vf)
{
    c->cpsr = (c->cpsr & 0x0fffffffu) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (cf ? CPSR_C : 0) | (vf ? CPSR_V : 0);
}

static inline uint32_t add_flags(ArmCpu *c, uint32_t a, uint32_t b, uint32_t cin, int s)
{
    uint64_t r = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r;
    if (s)
        set_nzcv(c, res, (r >> 32) & 1, ((a ^ ~b) & (a ^ res)) >> 31);
    return res;
}

static inline int cond_pass(uint32_t cpsr, unsigned cond)
{
    int n = cpsr >> 31, z = (cpsr >> 30) & 1, cf = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
    switch (cond) {
    case 0: return z;
    case 1: return !z;
    case 2: return cf;
    case 3: return !cf;
    case 4: return n;
    case 5: return !n;
    case 6: return v;
    case 7: return !v;
    case 8: return cf && !z;
    case 9: return !cf || z;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return !z && n == v;
    case 13: return z || n != v;
    default: return 1;
    }
}

static inline uint32_t reg(ArmCpu *c, int n) { return c->r[n]; }

/* write a register; PC writes branch (no interworking) */
static inline void setr(ArmCpu *c, int n, uint32_t v)
{
    if (n == 15)
        g_npc = v & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
    else
        c->r[n] = v;
}

/* write from a load: v5T interworking on PC */
static inline void setr_load(ArmCpu *c, int n, uint32_t v)
{
    if (n == 15) {
        if (v & 1) { c->cpsr |= CPSR_T; g_npc = v & ~1u; }
        else { c->cpsr &= ~CPSR_T; g_npc = v & ~3u; }
    } else {
        c->r[n] = v;
    }
}

static inline void bx(ArmCpu *c, uint32_t v)
{
    setr_load(c, 15, v);
}

static inline int32_t sat_add(ArmCpu *c, int32_t a, int32_t b)
{
    int64_t r = (int64_t)a + b;
    if (r > 0x7fffffff) { c->cpsr |= CPSR_Q; return 0x7fffffff; }
    if (r < -0x7fffffffll - 1) { c->cpsr |= CPSR_Q; return (int32_t)0x80000000; }
    return (int32_t)r;
}

static inline int32_t sat_sub(ArmCpu *c, int32_t a, int32_t b)
{
    int64_t r = (int64_t)a - b;
    if (r > 0x7fffffff) { c->cpsr |= CPSR_Q; return 0x7fffffff; }
    if (r < -0x7fffffffll - 1) { c->cpsr |= CPSR_Q; return (int32_t)0x80000000; }
    return (int32_t)r;
}

/* shifter: returns operand, *co carry out */
static uint32_t shift_imm(ArmCpu *c, uint32_t v, unsigned type, unsigned amt, int *co)
{
    int cin = (c->cpsr >> 29) & 1;
    switch (type) {
    case 0:
        if (!amt) { *co = cin; return v; }
        *co = (v >> (32 - amt)) & 1; return v << amt;
    case 1:
        if (!amt) { *co = v >> 31; return 0; }
        *co = (v >> (amt - 1)) & 1; return v >> amt;
    case 2:
        if (!amt) { *co = v >> 31; return (uint32_t)((int32_t)v >> 31); }
        *co = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt);
    default:
        if (!amt) { *co = v & 1; return (v >> 1) | ((uint32_t)cin << 31); }
        *co = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

static uint32_t shift_reg(ArmCpu *c, uint32_t v, unsigned type, unsigned amt, int *co)
{
    int cin = (c->cpsr >> 29) & 1;
    amt &= 0xff;
    if (!amt) { *co = cin; return v; }
    switch (type) {
    case 0:
        if (amt < 32) { *co = (v >> (32 - amt)) & 1; return v << amt; }
        *co = amt == 32 ? v & 1 : 0; return 0;
    case 1:
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return v >> amt; }
        *co = amt == 32 ? v >> 31 : 0; return 0;
    case 2:
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
        *co = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default:
        amt &= 31;
        if (!amt) { *co = v >> 31; return v; }
        *co = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

/* data processing core, shared by ARM and Thumb hi/ALU ops. returns 1 if rd written */
static void dp(ArmCpu *c, unsigned op, int s, int rdn, uint32_t a, uint32_t b, int sc)
{
    uint32_t r = 0;
    int cin = (c->cpsr >> 29) & 1;
    int logic = 0, write = 1;
    switch (op) {
    case 0x0: r = a & b; logic = 1; break;
    case 0x1: r = a ^ b; logic = 1; break;
    case 0x2: r = add_flags(c, a, ~b, 1, s && rdn != 15); break;
    case 0x3: r = add_flags(c, b, ~a, 1, s && rdn != 15); break;
    case 0x4: r = add_flags(c, a, b, 0, s && rdn != 15); break;
    case 0x5: r = add_flags(c, a, b, cin, s && rdn != 15); break;
    case 0x6: r = add_flags(c, a, ~b, cin, s && rdn != 15); break;
    case 0x7: r = add_flags(c, b, ~a, cin, s && rdn != 15); break;
    case 0x8: r = a & b; logic = 1; write = 0; break;
    case 0x9: r = a ^ b; logic = 1; write = 0; break;
    case 0xA: add_flags(c, a, ~b, 1, 1); write = 0; break;
    case 0xB: add_flags(c, a, b, 0, 1); write = 0; break;
    case 0xC: r = a | b; logic = 1; break;
    case 0xD: r = b; logic = 1; break;
    case 0xE: r = a & ~b; logic = 1; break;
    default: r = ~b; logic = 1; break;
    }
    if (!write) {
        if (logic) {
            c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (sc ? CPSR_C : 0);
        }
        return;
    }
    if (rdn == 15) {
        if (s) {               /* exception return: CPSR = SPSR */
            uint32_t sp = c->spsr;
            if (bank_of(c->cpsr) != 0) {
                cpsr_write(c, sp);
            }
            g_npc = r & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
        } else if (c->cpsr & CPSR_T) {
            setr(c, 15, r);
        } else {
            setr_load(c, 15, r);   /* v7 ARM state: ALUWritePC interworks */
        }
        return;
    }
    if (s && logic)
        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (sc ? CPSR_C : 0);
    c->r[rdn] = r;
}

/* ---------------------------------------------------------------- cp15 */

static int cp15(ArmCpu *c, uint32_t insn)
{
    int load = (insn >> 20) & 1, rdn = (insn >> 12) & 15;
    unsigned opc1 = (insn >> 21) & 7, crn = (insn >> 16) & 15, crm = insn & 15, opc2 = (insn >> 5) & 7;
    uint32_t v = 0, w = rdn == 15 ? g_pc + 8 : c->r[rdn];
    uint32_t key = (crn << 12) | (opc1 << 8) | (crm << 4) | opc2;
    uint32_t *reg = NULL;
    int flush = 0;
    if (is_user(c)) {
        /* user: TPIDRURW (rw), TPIDRURO (ro), barriers c7,c5,4 / c7,c10,4 / c7,c10,5 */
        if (key == 0xd002) reg = &c->tpidr[0];
        else if (key == 0xd003 && load) reg = &c->tpidr[1];
        else if (!load && (key == 0x7054 || key == 0x70a4 || key == 0x70a5)) return 1;
        else return 0;
        if (load) v = *reg; else *reg = w;
        goto done;
    }
    switch (key) {
    /* identification */
    case 0x0000: case 0x0004: case 0x0006: case 0x0007: v = ARM_MIDR; goto ro;
    case 0x0001: v = ARM_CTR; goto ro;
    case 0x0002: case 0x0003: v = 0; goto ro;                 /* TCMTR, TLBTR */
    case 0x0005: v = 0x80000000u; goto ro;                    /* MPIDR: uniprocessor format, CPU 0 */
    case 0x0010: v = 0x1031; goto ro; case 0x0011: v = 0x11; goto ro;
    case 0x0012: v = 0; goto ro; case 0x0013: v = 0; goto ro;
    case 0x0014: v = 0x00100103; goto ro; case 0x0015: v = 0x20000000; goto ro;
    case 0x0016: v = 0x01230000; goto ro; case 0x0017: v = 0x00002111; goto ro;
    case 0x0020: v = 0x00101111; goto ro; case 0x0021: v = 0x13112111; goto ro;
    case 0x0022: v = 0x21232041; goto ro; case 0x0023: v = 0x11112131; goto ro;
    case 0x0024: v = 0x00111142; goto ro; case 0x0025: v = 0; goto ro;
    case 0x0100: v = c->csselr & 1 ? 0x200fe019u : 0xe00fe019u; goto ro;   /* CCSIDR */
    case 0x0101: v = (1u << 27) | (1u << 24) | 3; goto ro;                 /* CLIDR */
    case 0x0107: v = 0; goto ro;                                           /* AIDR */
    case 0x0200: reg = &c->csselr; break;
    /* system control */
    case 0x1000:
        if (load) { v = c->sctlr; goto done; }
        if ((c->sctlr ^ w) & 0x10000007u) flush = 1;
        c->sctlr = w;
        c->fetch_tag = 0;
        goto fl;
    case 0x1001: reg = &c->actlr; break;
    case 0x1002: reg = &c->cpacr; break;
    case 0x2000: reg = &c->ttbr0; flush = 1; break;
    case 0x2001: reg = &c->ttbr1; flush = 1; break;
    case 0x2002: reg = &c->ttbcr; flush = 1; if (!load) w &= 0x37; break;
    case 0x3000: reg = &c->dacr; flush = 1; break;
    case 0x5000: reg = &c->dfsr; break;
    case 0x5001: reg = &c->ifsr; break;
    case 0x5100: case 0x5101: v = 0; if (!load) return 1; goto done;   /* ADFSR/AIFSR */
    case 0x6000: reg = &c->dfar; break;
    case 0x6002: reg = &c->ifar; break;
    case 0x7040: reg = &c->par; break;
    case 0xa220: reg = &c->prrr; break;
    case 0xa221: reg = &c->nmrr; break;
    case 0xc000: reg = &c->vbar; if (!load) w &= ~0x1fu; break;
    case 0xd001: reg = &c->contextid; break;
    case 0xd002: reg = &c->tpidr[0]; break;
    case 0xd003: reg = &c->tpidr[1]; break;
    case 0xd004: reg = &c->tpidr[2]; break;
    case 0xf400: v = c->cbar; goto ro;                        /* CBAR (A9) */
    default:
        if (crn == 7) {                                        /* cache maintenance, barriers, VA->PA */
            if (load) return 0;
            if (crm == 0 && opc2 == 4) { c->halted = 1; return 1; }     /* old-style WFI */
            if (crm == 8 && opc1 == 0) {                       /* ATS1Cxx */
                uint32_t pa; int u;
                uint32_t f = (c->sctlr & 1) ? mmu_walk(c, w, (opc2 & 1), (opc2 & 2) != 0, &pa, &u) : (pa = w, 0);
                c->par = f ? (((f & 0x400) >> 4) | ((f & 0xf) << 1) | 1) : (pa & 0xfffff000u);
                return 1;
            }
            if (crm == 5 && (opc2 == 0 || opc2 == 1)) c->fetch_tag = 0;  /* I-cache invalidate */
            return 1;
        }
        if (crn == 8) { if (load) return 0; arm_tlb_flush(c); return 1; }
        if (crn == 9) { if (load) v = 0; else return 1; goto done; }   /* PMU: reads 0, writes ignored */
        if (crn == 15) { if (load) v = 0; else return 1; goto done; }  /* A9 impl. defined: RAZ/WI */
        return 0;
    }
    if (load) v = *reg; else *reg = w;
    goto fl;
ro:
    if (!load) return 0;
    goto done;
fl:
    if (!load && flush) arm_tlb_flush(c);
done:
    if (load) {
        if (rdn == 15) c->cpsr = (c->cpsr & 0x0fffffffu) | (v & 0xf0000000u);
        else c->r[rdn] = v;
    }
    return 1;
}

/* ---------------------------------------------------------------- ARM */

static void msr(ArmCpu *c, uint32_t insn, uint32_t v)
{
    uint32_t mask = 0;
    if (insn & (1 << 16)) mask |= 0x000000ffu;
    if (insn & (1 << 17)) mask |= 0x0000ff00u;
    if (insn & (1 << 18)) mask |= 0x00ff0000u;
    if (insn & (1 << 19)) mask |= 0xff000000u;
    mask &= 0xf80001ffu;
    if (insn & (1 << 22)) {
        if (bank_of(c->cpsr) != 0)
            c->spsr = (c->spsr & ~mask) | (v & mask);
        return;
    }
    if (is_user(c))
        mask &= 0xf8000000u;
    mask &= ~CPSR_T;
    cpsr_write(c, (c->cpsr & ~mask) | (v & mask));
}

static void ldm_stm(ArmCpu *c, uint32_t insn, int thumb_list)
{
    int p = (insn >> 24) & 1, u = (insn >> 23) & 1, s = (insn >> 22) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
    int rn = (insn >> 16) & 15;
    uint32_t list = insn & 0xffff, base = c->r[rn], addr, wb;
    int n = __builtin_popcount(list), i;
    int user = s && !(l && (list & 0x8000));
    uint32_t vals[16];
    (void)thumb_list;
    if (!n) { undef(c, insn); return; }
    if (u) { addr = base + (p ? 4 : 0); wb = base + 4 * n; }
    else { addr = base - 4 * n + (p ? 0 : 4); wb = base - 4 * n; }
    if (align_fault_f(c, addr, 4, 1))
        return;
    if (l) {
        int k = 0;
        for (i = 0; i < 16; i++) if (list & (1u << i)) {
            vals[i] = rd(c, (addr + 4 * k), 4, is_user(c));
            if (c->exc) return;
            k++;
        }
        if (w) c->r[rn] = wb;
        for (i = 0; i < 15; i++) if (list & (1u << i)) {
            if (user) set_user_reg(c, i, vals[i]); else c->r[i] = vals[i];
        }
        if (list & 0x8000) {
            if (s) {
                if (bank_of(c->cpsr) != 0) cpsr_write(c, c->spsr);
                g_npc = vals[15] & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
            } else {
                setr_load(c, 15, vals[15]);
            }
        }
    } else {
        int k = 0;
        for (i = 0; i < 16; i++) if (list & (1u << i)) {
            uint32_t v = i == 15 ? g_pc + 8 : (user ? user_reg(c, i) : c->r[i]);
            wr(c, (addr + 4 * k), v, 4, is_user(c));
            if (c->exc) return;
            k++;
        }
        if (w) c->r[rn] = wb;
    }
}

/* ---------------------------------------------------------------- ARMv6/v7 additions (ARM state) */

static uint32_t bitrev(uint32_t v)
{
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0f0f0f0fu) | ((v & 0x0f0f0f0fu) << 4);
    return __builtin_bswap32(v);
}

/* exclusive monitor: one CPU, so only "is the monitor open for this address" matters */
static uint32_t ldrex(ArmCpu *c, uint32_t a, int size, uint32_t *hi)
{
    uint32_t v;
    if (align_fault_f(c, a, size > 4 ? 4 : size, 1)) return 0;
    if (size == 8) {
        v = rd(c, a, 4, is_user(c)); if (c->exc) return 0;
        *hi = rd(c, a + 4, 4, is_user(c)); if (c->exc) return 0;
    } else {
        v = rd(c, a, size, is_user(c)); if (c->exc) return 0;
    }
    c->excl_addr = a;
    c->excl_size = size;
    return v;
}

/* returns 0 = stored, 1 = failed */
static uint32_t strex(ArmCpu *c, uint32_t a, int size, uint32_t v, uint32_t hi)
{
    if (align_fault_f(c, a, size > 4 ? 4 : size, 1)) return 1;
    if (c->excl_addr != a || c->excl_size != size) { c->excl_addr = ~0u; return 1; }
    if (size == 8) {
        wr(c, a, v, 4, is_user(c)); if (c->exc) return 1;
        wr(c, a + 4, hi, 4, is_user(c)); if (c->exc) return 1;
    } else {
        wr(c, a, v, size, is_user(c)); if (c->exc) return 1;
    }
    c->excl_addr = ~0u;
    return 0;
}

static void hint(ArmCpu *c, unsigned op)
{
    switch (op) {
    case 2:                                   /* WFE */
        if (c->event) c->event = 0;
        else if (!c->wfe_is_nop) c->halted = 2;
        break;
    case 3: c->halted = 1; break;             /* WFI */
    case 4: c->event = 1; break;              /* SEV (one CPU: sets our own event) */
    default: break;                           /* NOP, YIELD, DBG */
    }
}

static int32_t ssat(ArmCpu *c, int64_t v, unsigned bits)       /* bits 1..32 */
{
    int64_t mx = ((int64_t)1 << (bits - 1)) - 1, mn = -((int64_t)1 << (bits - 1));
    if (v > mx) { c->cpsr |= CPSR_Q; return (int32_t)mx; }
    if (v < mn) { c->cpsr |= CPSR_Q; return (int32_t)mn; }
    return (int32_t)v;
}

static uint32_t usat(ArmCpu *c, int64_t v, unsigned bits)      /* bits 0..31 */
{
    int64_t mx = ((int64_t)1 << bits) - 1;
    if (v > mx) { c->cpsr |= CPSR_Q; return (uint32_t)mx; }
    if (v < 0) { c->cpsr |= CPSR_Q; return 0; }
    return (uint32_t)v;
}

/* SRS / RFE (ARM state; also used by Thumb-2) */
static void srs(ArmCpu *c, int p, int u, int w, unsigned mode)
{
    uint32_t base = arm_get_reg(c, mode, 13), a, wb;
    if (u) { a = base + (p ? 4 : 0); wb = base + 8; }
    else { a = base - 8 + (p ? 0 : 4); wb = base - 8; }
    wr(c, a, c->r[14], 4, 0); if (c->exc) return;
    wr(c, a + 4, c->spsr, 4, 0); if (c->exc) return;
    if (w) {
        int cb = bank_of(c->cpsr), b = bank_of(mode);
        if (cb == b) c->r[13] = wb; else c->bank_r13[b] = wb;
    }
}

static void rfe(ArmCpu *c, int p, int u, int w, int rn)
{
    uint32_t base = c->r[rn], a, wb, pc, ps;
    if (u) { a = base + (p ? 4 : 0); wb = base + 8; }
    else { a = base - 8 + (p ? 0 : 4); wb = base - 8; }
    pc = rd(c, a, 4, 0); if (c->exc) return;
    ps = rd(c, a + 4, 4, 0); if (c->exc) return;
    if (w) c->r[rn] = wb;
    cpsr_write(c, ps);
    g_npc = pc & ((ps & CPSR_T) ? ~1u : ~3u);
}

static void cps(ArmCpu *c, unsigned imod, int m, unsigned aif, unsigned mode)
{
    uint32_t v = c->cpsr;
    if (is_user(c)) return;
    if (imod == 2) v &= ~(aif << 6);
    else if (imod == 3) v |= aif << 6;
    if (m) v = (v & ~0x1fu) | mode;
    cpsr_write(c, v);
}

/* unconditional ARM space; returns 1 when handled */
static int exec_arm_uncond_v7(ArmCpu *c, uint32_t insn)
{
    if ((insn & 0x0ff10020u) == 0x01000000u) {                /* CPS */
        cps(c, (insn >> 18) & 3, (insn >> 17) & 1, (insn >> 6) & 7, insn & 0x1f);
        return 1;
    }
    if ((insn & 0x0ffffdffu) == 0x01010000u) {                /* SETEND */
        if (insn & 0x200) c->cpsr |= CPSR_E; else c->cpsr &= ~CPSR_E;
        return 1;
    }
    if ((insn & 0x0ffffff0u) == 0x057ff010u && (insn & 0xf) == 0xf) {   /* CLREX */
        c->excl_addr = ~0u;
        return 1;
    }
    if ((insn & 0x0fffff00u) == 0x057ff000u) {                /* DSB/DMB/ISB */
        if (((insn >> 4) & 0xf) == 6) c->fetch_tag = 0;
        return 1;
    }
    if ((insn & 0x0e000000u) == 0x04000000u && (insn & 0x0070f000u) == 0x0050f000u)   /* PLD/PLI imm */
        return 1;
    if ((insn & 0x0e000010u) == 0x06000000u && (insn & 0x0070f000u) == 0x0050f000u)   /* PLD/PLI reg */
        return 1;
    if ((insn & 0x0e5fffe0u) == 0x084d0500u) {                /* SRS */
        if (is_user(c)) { undef(c, insn); return 1; }
        srs(c, (insn >> 24) & 1, (insn >> 23) & 1, (insn >> 21) & 1, insn & 0x1f);
        return 1;
    }
    if ((insn & 0x0e50ffffu) == 0x08100a00u) {                /* RFE */
        if (is_user(c)) { undef(c, insn); return 1; }
        rfe(c, (insn >> 24) & 1, (insn >> 23) & 1, (insn >> 21) & 1, (insn >> 16) & 15);
        return 1;
    }
    return 0;
}

static void vfp_arm(ArmCpu *c, uint32_t insn);

/* conditional ARM v6/v7 instructions the v5 decoder does not know; returns 1 when handled */
static int exec_arm_v7(ArmCpu *c, uint32_t insn)
{
    int rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
    switch ((insn >> 25) & 7) {
    case 0:
        if ((insn & 0x0f8000f0u) == 0x01800090u) {            /* LDREX/STREX (word, D, B, H) */
            static const int sz[4] = { 4, 8, 1, 2 };
            int size = sz[(insn >> 21) & 3];
            uint32_t a = c->r[rn], hi = 0, v;
            if (insn & (1 << 20)) {
                v = ldrex(c, a, size, &hi);
                if (c->exc) return 1;
                if (size == 8) { c->r[rdn] = v; c->r[rdn + 1] = hi; }
                else setr(c, rdn, v);
            } else {
                v = strex(c, a, size, c->r[rm], size == 8 ? c->r[rm + 1] : 0);
                if (c->exc) return 1;
                setr(c, rdn, v);
            }
            return 1;
        }
        if ((insn & 0x0ff000f0u) == 0x00600090u) {            /* MLS */
            setr(c, rn, c->r[rdn] - c->r[rm] * c->r[rs]);
            return 1;
        }
        if ((insn & 0x0ff000f0u) == 0x00400090u) {            /* UMAAL */
            uint64_t r = (uint64_t)c->r[rm] * c->r[rs] + c->r[rdn] + c->r[rn];
            c->r[rdn] = (uint32_t)r;
            c->r[rn] = (uint32_t)(r >> 32);
            return 1;
        }
        return 0;
    case 1:
        if ((insn & 0x0ff00000u) == 0x03000000u) {            /* MOVW */
            setr(c, rdn, ((insn >> 4) & 0xf000) | (insn & 0xfff));
            return 1;
        }
        if ((insn & 0x0ff00000u) == 0x03400000u) {            /* MOVT */
            setr(c, rdn, (c->r[rdn] & 0xffff) | ((((insn >> 4) & 0xf000) | (insn & 0xfff)) << 16));
            return 1;
        }
        if ((insn & 0x0fffff00u) == 0x0320f000u) {            /* hints */
            hint(c, insn & 0xff);
            return 1;
        }
        return 0;
    case 3: {
        unsigned op1 = (insn >> 20) & 0x1f, op2 = (insn >> 5) & 7;
        if (!(insn & 0x10)) return 0;
        if ((op1 & 0x1e) == 0x1a && (op2 & 3) == 2) {         /* SBFX */
            unsigned lsb = (insn >> 7) & 31, w = ((insn >> 16) & 31) + 1;
            if (lsb + w > 32) { undef(c, insn); return 1; }
            setr(c, rdn, (uint32_t)(((int32_t)(c->r[rm] << (32 - lsb - w))) >> (32 - w)));
            return 1;
        }
        if ((op1 & 0x1e) == 0x1e && (op2 & 3) == 2) {         /* UBFX */
            unsigned lsb = (insn >> 7) & 31, w = ((insn >> 16) & 31) + 1;
            if (lsb + w > 32) { undef(c, insn); return 1; }
            setr(c, rdn, (c->r[rm] >> lsb) & (w == 32 ? ~0u : ((1u << w) - 1)));
            return 1;
        }
        if ((op1 & 0x1e) == 0x1c && (op2 & 3) == 0) {         /* BFI / BFC */
            unsigned lsb = (insn >> 7) & 31, msb = (insn >> 16) & 31;
            uint32_t mask, src;
            if (msb < lsb) { undef(c, insn); return 1; }
            mask = (msb - lsb == 31 ? ~0u : ((1u << (msb - lsb + 1)) - 1)) << lsb;
            src = rm == 15 ? 0 : c->r[rm] << lsb;
            setr(c, rdn, (c->r[rdn] & ~mask) | (src & mask));
            return 1;
        }
        if ((op1 & 0x18) == 0x08 && op2 == 3 && (insn & 0x300) == 0) {   /* SXTAB16..UXTAH */
            uint32_t v = ror32(c->r[rm], ((insn >> 10) & 3) * 8), a = rn == 15 ? 0 : c->r[rn], r;
            switch (op1 & 7) {
            case 0: r = ((a + (uint32_t)(int8_t)v) & 0xffff) | ((a & 0xffff0000u) + ((uint32_t)(int8_t)(v >> 16) << 16)); break;
            case 2: r = a + (uint32_t)(int8_t)v; break;
            case 3: r = a + (uint32_t)(int16_t)v; break;
            case 4: r = ((a + (v & 0xff)) & 0xffff) | ((a & 0xffff0000u) + (v & 0x00ff0000u)); break;
            case 6: r = a + (v & 0xff); break;
            case 7: r = a + (v & 0xffff); break;
            default: undef(c, insn); return 1;
            }
            setr(c, rdn, r);
            return 1;
        }
        if ((insn & 0x0fff0ff0u) == 0x06bf0f30u) { setr(c, rdn, __builtin_bswap32(c->r[rm])); return 1; }   /* REV */
        if ((insn & 0x0fff0ff0u) == 0x06bf0fb0u) {                                                         /* REV16 */
            uint32_t v = c->r[rm];
            setr(c, rdn, ((v >> 8) & 0x00ff00ffu) | ((v & 0x00ff00ffu) << 8));
            return 1;
        }
        if ((insn & 0x0fff0ff0u) == 0x06ff0fb0u) {                                                         /* REVSH */
            uint32_t v = c->r[rm];
            setr(c, rdn, (uint32_t)(int16_t)(((v >> 8) & 0xff) | ((v & 0xff) << 8)));
            return 1;
        }
        if ((insn & 0x0fff0ff0u) == 0x06ff0f30u) { setr(c, rdn, bitrev(c->r[rm])); return 1; }            /* RBIT */
        if ((op1 & 0x1a) == 0x0a && (op2 & 1) == 0) {         /* SSAT / USAT */
            unsigned sh = (insn >> 6) & 1, amt = (insn >> 7) & 31, sat = (insn >> 16) & 31;
            int32_t v = (int32_t)c->r[rm];
            v = sh ? (amt ? v >> amt : v >> 31) : (int32_t)((uint32_t)v << amt);
            if (op1 & 4) setr(c, rdn, usat(c, v, sat));
            else setr(c, rdn, (uint32_t)ssat(c, v, sat + 1));
            return 1;
        }
        if ((insn & 0x0ff00ff0u) == 0x06800fb0u) {            /* SEL */
            uint32_t ge = (c->cpsr >> 16) & 15, r = 0, i;
            for (i = 0; i < 4; i++)
                r |= ((ge >> i) & 1 ? c->r[rn] : c->r[rm]) & (0xffu << (8 * i));
            setr(c, rdn, r);
            return 1;
        }
        if ((insn & 0x0ff00030u) == 0x06800010u) {            /* PKHBT / PKHTB */
            unsigned amt = (insn >> 7) & 31;
            uint32_t a = c->r[rn], b = c->r[rm];
            if (insn & 0x40) {
                b = amt ? (uint32_t)((int32_t)b >> amt) : (uint32_t)((int32_t)b >> 31);
                setr(c, rdn, (a & 0xffff0000u) | (b & 0xffff));
            } else {
                setr(c, rdn, (a & 0xffff) | ((b << amt) & 0xffff0000u));
            }
            return 1;
        }
        if ((insn & 0x0ff000f0u) == 0x07800010u && rdn == 15) {   /* USAD8 */
            uint32_t a = c->r[rm], b = c->r[rs], r = 0, i;
            for (i = 0; i < 32; i += 8) {
                int d = (int)((a >> i) & 0xff) - (int)((b >> i) & 0xff);
                r += d < 0 ? -d : d;
            }
            setr(c, rn, r);
            return 1;
        }
        if ((insn & 0x0f8000d0u) == 0x07000010u && (insn & 0x00300000u) == 0) {   /* SMUAD/SMLAD/SMUSD/SMLSD and long */
            int x = (insn >> 5) & 1, sub = (insn >> 6) & 1;
            uint32_t m = x ? ror32(c->r[rs], 16) : c->r[rs], a = c->r[rm];
            int64_t p1 = (int64_t)(int16_t)a * (int16_t)m, p2 = (int64_t)(int16_t)(a >> 16) * (int16_t)(m >> 16);
            int64_t sum = sub ? p1 - p2 : p1 + p2;
            if (insn & (1 << 22)) {                          /* SMLALD / SMLSLD */
                uint64_t acc = ((uint64_t)c->r[rn] << 32) | c->r[rdn];
                acc += (uint64_t)sum;
                c->r[rdn] = (uint32_t)acc; c->r[rn] = (uint32_t)(acc >> 32);
            } else {
                int64_t r = sum + (rdn == 15 ? 0 : (int64_t)(int32_t)c->r[rdn]);
                if (r != (int32_t)r) c->cpsr |= CPSR_Q;
                setr(c, rn, (uint32_t)r);
            }
            return 1;
        }
        if ((insn & 0x0ff000d0u) == 0x07500010u || (insn & 0x0ff000d0u) == 0x075000d0u) {   /* SMMUL/SMMLA/SMMLS */
            int round = (insn >> 5) & 1;
            int64_t p = (int64_t)(int32_t)c->r[rm] * (int32_t)c->r[rs];
            if ((insn & 0xc0) == 0xc0) p = ((int64_t)c->r[rdn] << 32) - p;
            else if (rdn != 15) p += (int64_t)c->r[rdn] << 32;
            if (round) p += 0x80000000ll;
            setr(c, rn, (uint32_t)(p >> 32));
            return 1;
        }
        return 0;
    }
    case 6:
    case 7:
        if (((insn >> 9) & 7) == 5 && !((insn >> 24 & 0xf) == 0xf)) {   /* cp10/cp11: VFP */
            vfp_arm(c, insn);
            return 1;
        }
        return 0;
    default:
        return 0;
    }
}

static void exec_arm(ArmCpu *c, uint32_t insn)
{
    unsigned cond = insn >> 28;
    c->r[15] = g_pc + 8;
    if (cond == 0xF) {
        if ((insn & 0x0e000000u) == 0x0a000000u) {          /* BLX imm */
            int32_t off = ((int32_t)(insn << 8) >> 6) | ((insn >> 23) & 2);
            c->r[14] = g_pc + 4;
            c->cpsr |= CPSR_T;
            g_npc = g_pc + 8 + off;
            return;
        }
        if (exec_arm_uncond_v7(c, insn))
            return;
        undef(c, insn);
        return;
    }
    if (cond != 0xE && !cond_pass(c->cpsr, cond))
        return;
    /* v6/v7 additions live in four corners of the v5 map: route only those to exec_arm_v7 */
    switch ((insn >> 25) & 7) {
    case 0: if ((insn & 0xf0) == 0x90 && exec_arm_v7(c, insn)) return; break;      /* LDREX family, MLS, UMAAL */
    case 1: if ((insn & 0x01900000u) == 0x01000000u && exec_arm_v7(c, insn)) return; break;   /* MOVW/MOVT/hints */
    case 3: if ((insn & 0x10) && exec_arm_v7(c, insn)) return; break;              /* media */
    case 6: case 7: if (((insn >> 9) & 7) == 5 && exec_arm_v7(c, insn)) return; break;   /* VFP */
    default: break;
    }

    switch ((insn >> 25) & 7) {
    case 0:
        if ((insn & 0x90) == 0x90) {
            int rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
            if ((insn & 0x60) == 0) {
                if ((insn & 0x0fc000f0u) == 0x00000090u) {           /* MUL/MLA: rd=19:16 */
                    uint32_t r = c->r[rm] * c->r[rs];
                    if (insn & (1 << 21)) r += c->r[rdn];
                    if (insn & (1 << 20)) set_nz(c, r);
                    setr(c, rn, r);
                    return;
                }
                if ((insn & 0x0f8000f0u) == 0x00800090u) {           /* long multiply */
                    uint64_t r;
                    if (insn & (1 << 22)) r = (uint64_t)((int64_t)(int32_t)c->r[rm] * (int32_t)c->r[rs]);
                    else r = (uint64_t)c->r[rm] * c->r[rs];
                    if (insn & (1 << 21)) r += ((uint64_t)c->r[rn] << 32) | c->r[rdn];
                    if (insn & (1 << 20))
                        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z)) | ((uint32_t)(r >> 32) & CPSR_N) | (r ? 0 : CPSR_Z);
                    c->r[rdn] = (uint32_t)r;
                    c->r[rn] = (uint32_t)(r >> 32);
                    return;
                }
                if ((insn & 0x0fb00ff0u) == 0x01000090u) {           /* SWP/SWPB */
                    uint32_t a = c->r[rn], v;
                    if (insn & (1 << 22)) {
                        v = rd(c, a, 1, is_user(c)); if (c->exc) return;
                        wr(c, a, c->r[rm] & 0xff, 1, is_user(c)); if (c->exc) return;
                    } else {
                        if (align_fault_f(c, a, 4, 1)) return;
                        v = ld32(c, a, is_user(c)); if (c->exc) return;
                        st32(c, a, c->r[rm], is_user(c)); if (c->exc) return;
                    }
                    setr(c, rdn, v);
                    return;
                }
                undef(c, insn);
                return;
            }
            /* extra load/store */
            {
                int p = (insn >> 24) & 1, u = (insn >> 23) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
                unsigned sh = (insn >> 5) & 3;
                uint32_t off = (insn & (1 << 22)) ? (((insn >> 4) & 0xf0) | (insn & 0xf)) : c->r[rm];
                uint32_t base = c->r[rn], a = p ? (u ? base + off : base - off) : base;
                uint32_t wbv = u ? base + off : base - off;
                int wback = !p || w;
                uint32_t v, v2;
                if (l) {
                    if (sh == 1) v = rd(c, a, 2, is_user(c));
                    else if (sh == 2) v = (uint32_t)(int8_t)rd(c, a, 1, is_user(c));
                    else v = (uint32_t)(int16_t)rd(c, a, 2, is_user(c));
                    if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                    setr_load(c, rdn, v);
                } else if (sh == 1) {
                    wr(c, a, (rdn == 15 ? g_pc + 8 : c->r[rdn]) & 0xffff, 2, is_user(c));
                    if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                } else if (sh == 2) {                               /* LDRD */
                    if (rdn & 1) { undef(c, insn); return; }
                    if (align_fault_f(c, a, 4, 1)) return;
                    v = rd(c, a, 4, is_user(c)); if (c->exc) return;
                    v2 = rd(c, a + 4, 4, is_user(c)); if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                    c->r[rdn] = v;
                    setr_load(c, rdn + 1, v2);
                } else {                                            /* STRD */
                    if (rdn & 1) { undef(c, insn); return; }
                    if (align_fault_f(c, a, 4, 1)) return;
                    wr(c, a, c->r[rdn], 4, is_user(c)); if (c->exc) return;
                    wr(c, a + 4, rdn + 1 == 15 ? g_pc + 8 : c->r[rdn + 1], 4, is_user(c)); if (c->exc) return;
                    if (wback) c->r[rn] = wbv;
                }
                return;
            }
        }
        if ((insn & 0x01900000u) == 0x01000000u) {                /* misc */
            int rdn = (insn >> 12) & 15, rm = insn & 15, rn = (insn >> 16) & 15, rs = (insn >> 8) & 15;
            if ((insn & 0x0fbf0fffu) == 0x010f0000u) {           /* MRS */
                setr(c, rdn, (insn & (1 << 22)) ? (bank_of(c->cpsr) ? c->spsr : 0) : c->cpsr);
                return;
            }
            if ((insn & 0x0fb0fff0u) == 0x0120f000u) { msr(c, insn, c->r[rm]); return; }
            if ((insn & 0x0ffffff0u) == 0x012fff10u) { bx(c, c->r[rm]); return; }
            if ((insn & 0x0ffffff0u) == 0x012fff30u) {
                uint32_t t = c->r[rm];
                c->r[14] = g_pc + 4;
                bx(c, t);
                return;
            }
            if ((insn & 0x0fff0ff0u) == 0x016f0f10u) {
                uint32_t v = c->r[rm];
                setr(c, rdn, v ? __builtin_clz(v) : 32);
                return;
            }
            if ((insn & 0x0f900ff0u) == 0x01000050u) {
                int32_t a = c->r[rm], b = c->r[rn], r;
                switch ((insn >> 21) & 3) {
                case 0: r = sat_add(c, a, b); break;
                case 1: r = sat_sub(c, a, b); break;
                case 2: r = sat_add(c, a, sat_add(c, b, b)); break;
                default: r = sat_sub(c, a, sat_add(c, b, b)); break;
                }
                setr(c, rdn, r);
                return;
            }
            if ((insn & 0x0ff000f0u) == 0x01200070u) {           /* BKPT */
                c->ifsr = 0x2;
                take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
                return;
            }
            if ((insn & 0x0f900090u) == 0x01000080u) {           /* DSP multiplies */
                int x = (insn >> 5) & 1, y = (insn >> 6) & 1;
                int32_t a = (int16_t)(c->r[rm] >> (x * 16));
                int32_t b = (int16_t)(c->r[rs] >> (y * 16));
                switch ((insn >> 21) & 3) {
                case 0: {                                          /* SMLAxy rd=rn field */
                    int32_t p = a * b, acc = c->r[rdn];
                    int64_t r = (int64_t)p + acc;
                    if (r != (int32_t)r) c->cpsr |= CPSR_Q;
                    setr(c, rn, (uint32_t)r);
                    return;
                }
                case 1: {
                    int64_t p = ((int64_t)(int32_t)c->r[rm] * b) >> 16;
                    if (x) { setr(c, rn, (uint32_t)p); return; }       /* SMULWy */
                    {
                        int64_t r = p + (int32_t)c->r[rdn];
                        if (r != (int32_t)r) c->cpsr |= CPSR_Q;
                        setr(c, rn, (uint32_t)r);
                    }
                    return;
                }
                case 2: {                                          /* SMLALxy */
                    uint64_t acc = ((uint64_t)c->r[rn] << 32) | c->r[rdn];
                    acc += (uint64_t)(int64_t)(a * b);
                    c->r[rdn] = (uint32_t)acc;
                    c->r[rn] = (uint32_t)(acc >> 32);
                    return;
                }
                default:
                    setr(c, rn, (uint32_t)(a * b));
                    return;
                }
            }
            undef(c, insn);
            return;
        }
        {   /* data processing, register operand */
            unsigned op = (insn >> 21) & 15, type = (insn >> 5) & 3;
            int s = (insn >> 20) & 1, rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, rm = insn & 15, co;
            uint32_t b = c->r[rm];
            if (insn & 0x10)
                b = shift_reg(c, b, type, c->r[(insn >> 8) & 15], &co);
            else
                b = shift_imm(c, b, type, (insn >> 7) & 31, &co);
            dp(c, op, s, rdn, c->r[rn], b, co);
            return;
        }
    case 1:
        if ((insn & 0x01900000u) == 0x01000000u) {
            if (insn & (1 << 21)) {
                msr(c, insn, ror32(insn & 0xff, ((insn >> 8) & 15) * 2));
                return;
            }
            undef(c, insn);
            return;
        }
        {
            unsigned rot = ((insn >> 8) & 15) * 2;
            uint32_t b = ror32(insn & 0xff, rot);
            int co = rot ? b >> 31 : (c->cpsr >> 29) & 1;
            dp(c, (insn >> 21) & 15, (insn >> 20) & 1, (insn >> 12) & 15, c->r[(insn >> 16) & 15], b, co);
            return;
        }
    case 2:
    case 3: {
        int p = (insn >> 24) & 1, u = (insn >> 23) & 1, bb = (insn >> 22) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
        int rn = (insn >> 16) & 15, rdn = (insn >> 12) & 15, co;
        uint32_t off, base, a, wbv, v;
        int user = (!p && w) || is_user(c);
        if (insn & (1 << 25)) {
            if (insn & 0x10) { undef(c, insn); return; }
            off = shift_imm(c, c->r[insn & 15], (insn >> 5) & 3, (insn >> 7) & 31, &co);
        } else {
            off = insn & 0xfff;
        }
        base = c->r[rn];
        wbv = u ? base + off : base - off;
        a = p ? wbv : base;
        if (l) {
            v = bb ? rd(c, a, 1, user) : ld32(c, a, user);
            if (c->exc) return;
            if (!p || w) c->r[rn] = wbv;
            setr_load(c, rdn, v);
        } else {
            v = rdn == 15 ? g_pc + 8 : c->r[rdn];
            if (bb) wr(c, a, v & 0xff, 1, user); else st32(c, a, v, user);
            if (c->exc) return;
            if (!p || w) c->r[rn] = wbv;
        }
        return;
    }
    case 4:
        ldm_stm(c, insn, 0);
        return;
    case 5: {
        int32_t off = (int32_t)(insn << 8) >> 6;
        if (insn & (1 << 24)) c->r[14] = g_pc + 4;
        g_npc = g_pc + 8 + off;
        return;
    }
    case 6:
        undef(c, insn);
        return;
    default:
        if (insn & (1 << 24)) {
            take_exception(c, ARM_MODE_SVC, 0x08, g_pc + 4, 0);
            return;
        }
        if (((insn >> 8) & 15) == 15 && (insn & 0x10)) {
            if (cp15(c, insn)) return;
        }
        undef(c, insn);
        return;
    }
}

/* ---------------------------------------------------------------- Thumb-2 (32-bit encodings) */

static int g_sf = 1;            /* 16-bit Thumb data processing sets flags (0 inside an IT block) */

static inline int in_it(ArmCpu *c) { return (c->cpsr & CPSR_IT) != 0; }

static inline unsigned it_state(uint32_t cpsr) { return ((cpsr >> 25) & 3) | ((cpsr >> 8) & 0xfc); }

static inline uint32_t it_set(uint32_t cpsr, unsigned it)
{
    return (cpsr & ~CPSR_IT) | ((it & 3) << 25) | ((it & 0xfc) << 8);
}

static void it_advance(ArmCpu *c)
{
    unsigned it = it_state(c->cpsr);
    if ((it & 7) == 0) it = 0;
    else it = (it & 0xe0) | ((it << 1) & 0x1f);
    c->cpsr = it_set(c->cpsr, it);
}

static uint32_t t_expand_imm(ArmCpu *c, uint32_t i12, int *co)
{
    uint32_t b = i12 & 0xff;
    *co = (c->cpsr >> 29) & 1;
    if (!(i12 & 0xc00)) {
        switch ((i12 >> 8) & 3) {
        case 0: return b;
        case 1: return b | (b << 16);
        case 2: return (b << 8) | (b << 24);
        default: return b | (b << 8) | (b << 16) | (b << 24);
        }
    }
    b = ror32(0x80 | (i12 & 0x7f), (i12 >> 7) & 31);
    *co = b >> 31;
    return b;
}

/* Thumb-2 data processing (modified immediate and shifted register) on operand b */
static void t_dp(ArmCpu *c, uint32_t insn, unsigned op, int s, int rn, int rd, uint32_t b, int co)
{
    uint32_t a = rn == 15 ? 0 : c->r[rn];
    switch (op) {
    case 0x0: if (rd == 15 && s) dp(c, 0x8, 1, 0, a, b, co); else dp(c, 0x0, s, rd, a, b, co); return;   /* AND/TST */
    case 0x1: dp(c, 0xE, s, rd, a, b, co); return;                                                        /* BIC */
    case 0x2: if (rn == 15) dp(c, 0xD, s, rd, 0, b, co); else dp(c, 0xC, s, rd, a, b, co); return;      /* ORR/MOV */
    case 0x3: if (rn == 15) dp(c, 0xF, s, rd, 0, b, co); else dp(c, 0xC, s, rd, a, ~b, co); return;     /* ORN/MVN */
    case 0x4: if (rd == 15 && s) dp(c, 0x9, 1, 0, a, b, co); else dp(c, 0x1, s, rd, a, b, co); return;   /* EOR/TEQ */
    case 0x8: if (rd == 15 && s) dp(c, 0xB, 1, 0, a, b, co); else dp(c, 0x4, s, rd, a, b, co); return;   /* ADD/CMN */
    case 0xA: dp(c, 0x5, s, rd, a, b, co); return;
    case 0xB: dp(c, 0x6, s, rd, a, b, co); return;
    case 0xD: if (rd == 15 && s) dp(c, 0xA, 1, 0, a, b, co); else dp(c, 0x2, s, rd, a, b, co); return;   /* SUB/CMP */
    case 0xE: dp(c, 0x3, s, rd, a, b, co); return;                                                        /* RSB */
    default: undef(c, insn); return;
    }
}

static void t_ldst_single(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    int rn = hw1 & 15, rt = hw2 >> 12, size = (hw1 >> 5) & 3, sgn = (hw1 >> 8) & 1, l = (hw1 >> 4) & 1;
    int user = is_user(c), wback = 0, bytes = 1 << size;
    uint32_t a, wbv = 0, base, v;
    if (size == 3 || (sgn && (!l || size == 2))) { undef(c, insn); return; }
    if (rn == 15) {                                           /* literal */
        uint32_t off = hw2 & 0xfff;
        if (!l) { undef(c, insn); return; }
        base = (g_pc + 4) & ~3u;
        a = (hw1 & 0x80) ? base + off : base - off;
    } else if (hw1 & 0x80) {                                  /* imm12 */
        a = c->r[rn] + (hw2 & 0xfff);
    } else if ((hw2 & 0x0fc0) == 0) {                         /* register, LSL #0-3 */
        a = c->r[rn] + (c->r[hw2 & 15] << ((hw2 >> 4) & 3));
    } else if ((hw2 & 0x0f00) == 0x0e00) {                    /* unprivileged */
        a = c->r[rn] + (hw2 & 0xff);
        user = 1;
    } else if (hw2 & 0x0800) {                                /* imm8, P U W */
        uint32_t off = hw2 & 0xff;
        base = c->r[rn];
        wbv = (hw2 & 0x200) ? base + off : base - off;
        a = (hw2 & 0x400) ? wbv : base;
        wback = (hw2 & 0x100) != 0;
        if (!(hw2 & 0x400) && !wback) { undef(c, insn); return; }
    } else {
        undef(c, insn);
        return;
    }
    if (l) {
        if (rt == 15 && size < 2) return;                     /* PLD/PLI */
        if (size == 2) v = ld32(c, a, user);
        else {
            v = rd(c, a, bytes, user);
            if (sgn) v = size ? (uint32_t)(int16_t)v : (uint32_t)(int8_t)v;
        }
        if (c->exc) return;
        if (wback) c->r[rn] = wbv;
        setr_load(c, rt, v);
    } else {
        v = c->r[rt];
        if (size == 2) st32(c, a, v, user);
        else wr(c, a, v & (size ? 0xffff : 0xff), bytes, user);
        if (c->exc) return;
        if (wback) c->r[rn] = wbv;
    }
}

static void t_ldst_dual_excl(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    unsigned op1 = (hw1 >> 7) & 3, op2 = (hw1 >> 4) & 3, op3 = (hw2 >> 4) & 15;
    int rn = hw1 & 15, rt = hw2 >> 12, rt2 = (hw2 >> 8) & 15, rx = hw2 & 15;
    uint32_t a, hi = 0, v;
    if (op1 == 0 && op2 == 0) {                               /* STREX */
        v = strex(c, c->r[rn] + ((hw2 & 0xff) << 2), 4, c->r[rt], 0);
        if (!c->exc) c->r[rt2] = v;
        return;
    }
    if (op1 == 0 && op2 == 1) {                               /* LDREX */
        v = ldrex(c, c->r[rn] + ((hw2 & 0xff) << 2), 4, &hi);
        if (!c->exc) c->r[rt] = v;
        return;
    }
    if (op1 == 1 && op2 == 0) {                               /* STREXB/H/D */
        int size = op3 == 4 ? 1 : op3 == 5 ? 2 : op3 == 7 ? 8 : 0;
        if (!size) { undef(c, insn); return; }
        v = strex(c, c->r[rn], size, c->r[rt], c->r[rt2]);
        if (!c->exc) c->r[rx] = v;
        return;
    }
    if (op1 == 1 && op2 == 1) {
        if (op3 == 0 || op3 == 1) {                           /* TBB / TBH */
            uint32_t base = rn == 15 ? g_pc + 4 : c->r[rn];
            v = op3 ? rd(c, base + (c->r[rx] << 1), 2, is_user(c)) : rd(c, base + c->r[rx], 1, is_user(c));
            if (c->exc) return;
            g_npc = g_pc + 4 + 2 * v;
            return;
        }
        {
            int size = op3 == 4 ? 1 : op3 == 5 ? 2 : op3 == 7 ? 8 : 0;
            if (!size) { undef(c, insn); return; }
            v = ldrex(c, c->r[rn], size, &hi);
            if (c->exc) return;
            c->r[rt] = v;
            if (size == 8) c->r[rt2] = hi;
            return;
        }
    }
    {                                                         /* LDRD / STRD imm */
        int p = (hw1 >> 8) & 1, u = (hw1 >> 7) & 1, w = (hw1 >> 5) & 1, l = (hw1 >> 4) & 1;
        uint32_t off = (hw2 & 0xff) << 2, base = rn == 15 ? (g_pc + 4) & ~3u : c->r[rn];
        uint32_t wbv = u ? base + off : base - off;
        a = p ? wbv : base;
        if (align_fault_f(c, a, 4, 1)) return;
        if (l) {
            v = rd(c, a, 4, is_user(c)); if (c->exc) return;
            hi = rd(c, a + 4, 4, is_user(c)); if (c->exc) return;
            if (w) c->r[rn] = wbv;
            c->r[rt] = v;
            c->r[rt2] = hi;
        } else {
            wr(c, a, c->r[rt], 4, is_user(c)); if (c->exc) return;
            wr(c, a + 4, c->r[rt2], 4, is_user(c)); if (c->exc) return;
            if (w) c->r[rn] = wbv;
        }
    }
}

static void t_branch_misc(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    unsigned op = (hw1 >> 4) & 0x7f, op1 = (hw2 >> 12) & 7;
    uint32_t s = (hw1 >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
    if (op1 & 5) {                                            /* B T4, BL, BLX */
        uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
        int32_t off = (int32_t)(((s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3ff) << 12) | ((hw2 & 0x7ff) << 1)) << 7) >> 7;
        uint32_t pc = g_pc + 4;
        if (!(op1 & 4)) { g_npc = pc + off; return; }         /* B */
        c->r[14] = (g_pc + 4) | 1;
        if (op1 & 1) { g_npc = pc + off; return; }            /* BL */
        if (hw2 & 1) { undef(c, insn); return; }
        c->cpsr &= ~CPSR_T;                                   /* BLX imm */
        g_npc = (pc & ~3u) + off;
        return;
    }
    if ((op & 0x38) != 0x38) {                                /* B<cond> T3 */
        int32_t off = (int32_t)(((s << 20) | (j2 << 19) | (j1 << 18) | ((hw1 & 0x3f) << 12) | ((hw2 & 0x7ff) << 1)) << 11) >> 11;
        if (cond_pass(c->cpsr, (hw1 >> 6) & 15))
            g_npc = g_pc + 4 + off;
        return;
    }
    switch (op) {
    case 0x38: case 0x39:                                     /* MSR */
        msr(c, (((hw1 >> 4) & 1) << 22) | (((hw2 >> 8) & 15) << 16), c->r[hw1 & 15]);
        return;
    case 0x3a:                                                /* CPS / hints */
        if ((hw2 & 0x0700) == 0) { hint(c, hw2 & 0xff); return; }
        cps(c, (hw2 >> 9) & 3, (hw2 >> 8) & 1, (hw2 >> 5) & 7, hw2 & 0x1f);
        return;
    case 0x3b:                                                /* CLREX, DSB, DMB, ISB */
        switch ((hw2 >> 4) & 15) {
        case 2: c->excl_addr = ~0u; return;
        case 4: case 5: return;
        case 6: c->fetch_tag = 0; return;
        default: undef(c, insn); return;
        }
    case 0x3d:                                                /* SUBS PC, LR, #imm8 */
        if (is_user(c) || (hw1 & 15) != 14) { undef(c, insn); return; }
        {
            uint32_t t = c->r[14] - (hw2 & 0xff);
            cpsr_write(c, c->spsr);
            g_npc = t & ((c->cpsr & CPSR_T) ? ~1u : ~3u);
        }
        return;
    case 0x3e: case 0x3f:                                     /* MRS */
        c->r[(hw2 >> 8) & 15] = (hw1 & 0x10) ? (bank_of(c->cpsr) ? c->spsr : 0) : (c->cpsr & ~(CPSR_IT | CPSR_T));
        return;
    default:
        undef(c, insn);
        return;
    }
}

static void t_plain_imm(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    int rn = hw1 & 15, rd = (hw2 >> 8) & 15;
    uint32_t i12 = ((hw1 & 0x400) << 1) | ((hw2 >> 4) & 0x700) | (hw2 & 0xff);
    uint32_t i16 = ((hw1 & 15) << 12) | i12;
    unsigned lsb = ((hw2 >> 10) & 0x1c) | ((hw2 >> 6) & 3), wm = hw2 & 31;
    switch ((hw1 >> 4) & 0x1f) {
    case 0x00: c->r[rd] = (rn == 15 ? (g_pc + 4) & ~3u : c->r[rn]) + i12; return;   /* ADDW / ADR */
    case 0x0a: c->r[rd] = (rn == 15 ? (g_pc + 4) & ~3u : c->r[rn]) - i12; return;   /* SUBW / ADR */
    case 0x04: c->r[rd] = i16; return;                                               /* MOVW */
    case 0x0c: c->r[rd] = (c->r[rd] & 0xffff) | (i16 << 16); return;                 /* MOVT */
    case 0x10: case 0x12: case 0x18: case 0x1a: {                                    /* SSAT / USAT */
        int sh = (hw1 >> 5) & 1;
        int32_t v = (int32_t)c->r[rn];
        if (sh && !lsb) { undef(c, insn); return; }                                  /* SSAT16/USAT16 */
        v = sh ? v >> lsb : (int32_t)((uint32_t)v << lsb);
        if (hw1 & 0x80) c->r[rd] = usat(c, v, wm);
        else c->r[rd] = (uint32_t)ssat(c, v, wm + 1);
        return;
    }
    case 0x14:                                                                       /* SBFX */
        if (lsb + wm + 1 > 32) { undef(c, insn); return; }
        c->r[rd] = (uint32_t)(((int32_t)(c->r[rn] << (31 - lsb - wm))) >> (31 - wm));
        return;
    case 0x1c:                                                                       /* UBFX */
        if (lsb + wm + 1 > 32) { undef(c, insn); return; }
        c->r[rd] = (c->r[rn] >> lsb) & (wm == 31 ? ~0u : ((1u << (wm + 1)) - 1));
        return;
    case 0x16: {                                                                     /* BFI / BFC */
        uint32_t mask;
        if (wm < lsb) { undef(c, insn); return; }
        mask = (wm - lsb == 31 ? ~0u : ((1u << (wm - lsb + 1)) - 1)) << lsb;
        c->r[rd] = (c->r[rd] & ~mask) | ((rn == 15 ? 0 : c->r[rn] << lsb) & mask);
        return;
    }
    default:
        undef(c, insn);
        return;
    }
}

static void t_dp_reg(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    unsigned op1 = (hw1 >> 4) & 15, op2 = (hw2 >> 4) & 15;
    int rn = hw1 & 15, rd = (hw2 >> 8) & 15, rm = hw2 & 15, co;
    if ((hw2 & 0xf000) != 0xf000) { undef(c, insn); return; }
    if (op2 == 0 && op1 < 8) {                                /* LSL/LSR/ASR/ROR reg */
        uint32_t r = shift_reg(c, c->r[rn], op1 >> 1, c->r[rm], &co);
        dp(c, 0xD, op1 & 1, rd, 0, r, co);
        return;
    }
    if (op2 & 8) {
        if (op1 < 6) {                                        /* SXTAH .. UXTAB */
            uint32_t v = ror32(c->r[rm], ((hw2 >> 4) & 3) * 8), a = rn == 15 ? 0 : c->r[rn], r;
            switch (op1) {
            case 0: r = a + (uint32_t)(int16_t)v; break;
            case 1: r = a + (v & 0xffff); break;
            case 2: r = ((a + (uint32_t)(int8_t)v) & 0xffff) | ((a & 0xffff0000u) + ((uint32_t)(int8_t)(v >> 16) << 16)); break;
            case 3: r = ((a + (v & 0xff)) & 0xffff) | ((a & 0xffff0000u) + (v & 0x00ff0000u)); break;
            case 4: r = a + (uint32_t)(int8_t)v; break;
            default: r = a + (v & 0xff); break;
            }
            c->r[rd] = r;
            return;
        }
        if (op1 == 8) {                                       /* QADD QDADD QSUB QDSUB */
            int32_t a = c->r[rm], b = c->r[rn], r;
            switch (op2 & 3) {
            case 0: r = sat_add(c, a, b); break;
            case 1: r = sat_add(c, a, sat_add(c, b, b)); break;
            case 2: r = sat_sub(c, a, b); break;
            default: r = sat_sub(c, a, sat_add(c, b, b)); break;
            }
            c->r[rd] = r;
            return;
        }
        if (op1 == 9) {
            uint32_t v = c->r[rm];
            switch (op2 & 3) {
            case 0: c->r[rd] = __builtin_bswap32(v); return;
            case 1: c->r[rd] = ((v >> 8) & 0x00ff00ffu) | ((v & 0x00ff00ffu) << 8); return;
            case 2: c->r[rd] = bitrev(v); return;
            default: c->r[rd] = (uint32_t)(int16_t)(((v >> 8) & 0xff) | ((v & 0xff) << 8)); return;
            }
        }
        if (op1 == 10 && op2 == 8) {                          /* SEL */
            uint32_t ge = (c->cpsr >> 16) & 15, r = 0, i;
            for (i = 0; i < 4; i++)
                r |= ((ge >> i) & 1 ? c->r[rn] : c->r[rm]) & (0xffu << (8 * i));
            c->r[rd] = r;
            return;
        }
        if (op1 == 11 && op2 == 8) {                          /* CLZ */
            uint32_t v = c->r[rm];
            c->r[rd] = v ? __builtin_clz(v) : 32;
            return;
        }
    }
    undef(c, insn);                                           /* parallel add/sub: not yet */
}

static void t_mul(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    unsigned op1 = (hw1 >> 4) & 7, op2 = (hw2 >> 4) & 3;
    int rn = hw1 & 15, ra = hw2 >> 12, rd = (hw2 >> 8) & 15, rm = hw2 & 15;
    uint32_t a = c->r[rn], b = c->r[rm];
    switch (op1) {
    case 0:
        if (op2 == 0) c->r[rd] = a * b + (ra == 15 ? 0 : c->r[ra]);
        else if (op2 == 1) c->r[rd] = c->r[ra] - a * b;
        else undef(c, insn);
        return;
    case 1: {                                                 /* SMLAxy / SMULxy */
        int32_t x = (int16_t)(a >> (((hw2 >> 5) & 1) * 16)), y = (int16_t)(b >> (((hw2 >> 4) & 1) * 16));
        int64_t r = (int64_t)x * y;
        if (ra != 15) { r += (int32_t)c->r[ra]; if (r != (int32_t)r) c->cpsr |= CPSR_Q; }
        c->r[rd] = (uint32_t)r;
        return;
    }
    case 3: {                                                 /* SMLAWy / SMULWy */
        int64_t p = ((int64_t)(int32_t)a * (int16_t)(b >> (((hw2 >> 4) & 1) * 16))) >> 16;
        if (ra != 15) { p += (int32_t)c->r[ra]; if (p != (int32_t)p) c->cpsr |= CPSR_Q; }
        c->r[rd] = (uint32_t)p;
        return;
    }
    case 2: case 4: {                                         /* SMLAD/SMUAD, SMLSD/SMUSD */
        uint32_t m = (hw2 & 0x10) ? ror32(b, 16) : b;
        int64_t p1 = (int64_t)(int16_t)a * (int16_t)m, p2 = (int64_t)(int16_t)(a >> 16) * (int16_t)(m >> 16);
        int64_t r = (op1 == 4 ? p1 - p2 : p1 + p2) + (ra == 15 ? 0 : (int64_t)(int32_t)c->r[ra]);
        if (r != (int32_t)r) c->cpsr |= CPSR_Q;
        c->r[rd] = (uint32_t)r;
        return;
    }
    case 5: case 6: {                                         /* SMMLA/SMMUL, SMMLS */
        int64_t p = (int64_t)(int32_t)a * (int32_t)b;
        if (op1 == 6) p = ((int64_t)c->r[ra] << 32) - p;
        else if (ra != 15) p += (int64_t)c->r[ra] << 32;
        if (hw2 & 0x10) p += 0x80000000ll;
        c->r[rd] = (uint32_t)(p >> 32);
        return;
    }
    default: {                                                /* USAD8 / USADA8 */
        uint32_t r = ra == 15 ? 0 : c->r[ra], i;
        for (i = 0; i < 32; i += 8) {
            int d = (int)((a >> i) & 0xff) - (int)((b >> i) & 0xff);
            r += d < 0 ? -d : d;
        }
        c->r[rd] = r;
        return;
    }
    }
}

static void t_long_mul(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    unsigned op1 = (hw1 >> 4) & 7, op2 = (hw2 >> 4) & 15;
    int rn = hw1 & 15, rlo = hw2 >> 12, rhi = (hw2 >> 8) & 15, rm = hw2 & 15;
    uint32_t a = c->r[rn], b = c->r[rm];
    uint64_t acc = ((uint64_t)c->r[rhi] << 32) | c->r[rlo], r;
    switch (op1) {
    case 0: if (op2) goto und; r = (uint64_t)((int64_t)(int32_t)a * (int32_t)b); break;                 /* SMULL */
    case 2: if (op2) goto und; r = (uint64_t)a * b; break;                                               /* UMULL */
    case 4:
        if (op2 == 0) r = acc + (uint64_t)((int64_t)(int32_t)a * (int32_t)b);                            /* SMLAL */
        else if ((op2 & 0xc) == 8) r = acc + (uint64_t)(int64_t)((int32_t)(int16_t)(a >> ((op2 >> 1 & 1) * 16)) * (int16_t)(b >> ((op2 & 1) * 16)));
        else if ((op2 & 0xe) == 0xc) {                                                                    /* SMLALD */
            uint32_t m = (op2 & 1) ? ror32(b, 16) : b;
            r = acc + (uint64_t)((int64_t)(int16_t)a * (int16_t)m + (int64_t)(int16_t)(a >> 16) * (int16_t)(m >> 16));
        } else goto und;
        break;
    case 5:
        if ((op2 & 0xe) == 0xc) {                                                                         /* SMLSLD */
            uint32_t m = (op2 & 1) ? ror32(b, 16) : b;
            r = acc + (uint64_t)((int64_t)(int16_t)a * (int16_t)m - (int64_t)(int16_t)(a >> 16) * (int16_t)(m >> 16));
        } else goto und;
        break;
    case 6:
        if (op2 == 0) r = acc + (uint64_t)a * b;                                                         /* UMLAL */
        else if (op2 == 6) r = (uint64_t)a * b + c->r[rlo] + c->r[rhi];                                  /* UMAAL */
        else goto und;
        break;
    default:
        goto und;                                                                                        /* SDIV/UDIV: not on the A9 */
    }
    c->r[rlo] = (uint32_t)r;
    c->r[rhi] = (uint32_t)(r >> 32);
    return;
und:
    undef(c, insn);
}

static void exec_thumb32(ArmCpu *c, uint32_t insn)
{
    unsigned hw1 = insn >> 16, hw2 = insn & 0xffff;
    c->r[15] = g_pc + 4;
    switch ((hw1 >> 11) & 3) {
    case 1:                                                   /* 11101 */
        if (hw1 & 0x400) break;                               /* coprocessor */
        if ((hw1 & 0x600) == 0) {
            if (hw1 & 0x40) { t_ldst_dual_excl(c, insn); return; }
            switch ((hw1 >> 7) & 3) {
            case 1: case 2: {                                 /* LDM/STM IA/DB */
                int rn = hw1 & 15, l = (hw1 >> 4) & 1, w = (hw1 >> 5) & 1;
                int db = ((hw1 >> 7) & 3) == 2;
                if (l && (hw2 & (1u << rn))) w = 0;
                ldm_stm(c, 0x08000000u | (db << 24) | (!db << 23) | (w << 21) | (l << 20) | (rn << 16) | hw2, 1);
                return;
            }
            default:                                          /* SRS / RFE */
                if (is_user(c)) { undef(c, insn); return; }
                if (hw1 & 0x10) rfe(c, ((hw1 >> 7) & 3) == 0, ((hw1 >> 7) & 3) == 3, (hw1 >> 5) & 1, hw1 & 15);
                else srs(c, ((hw1 >> 7) & 3) == 0, ((hw1 >> 7) & 3) == 3, (hw1 >> 5) & 1, hw2 & 0x1f);
                return;
            }
        }
        {                                                     /* data processing, shifted register */
            unsigned op = (hw1 >> 5) & 15, type = (hw2 >> 4) & 3, amt = ((hw2 >> 10) & 0x1c) | ((hw2 >> 6) & 3);
            int s = (hw1 >> 4) & 1, rn = hw1 & 15, rd = (hw2 >> 8) & 15, co;
            uint32_t b = shift_imm(c, c->r[hw2 & 15], type, amt, &co);
            if (op == 6) {                                    /* PKHBT / PKHTB */
                if (type & 2) c->r[rd] = (c->r[rn] & 0xffff0000u) | (b & 0xffff);
                else c->r[rd] = (c->r[rn] & 0xffff) | (b & 0xffff0000u);
                return;
            }
            t_dp(c, insn, op, s, rn, rd, b, co);
            return;
        }
    case 2:                                                   /* 11110 */
        if (hw2 & 0x8000) { t_branch_misc(c, insn); return; }
        if (hw1 & 0x200) { t_plain_imm(c, insn); return; }
        {
            int co;
            uint32_t i12 = ((hw1 & 0x400) << 1) | ((hw2 >> 4) & 0x700) | (hw2 & 0xff);
            uint32_t b = t_expand_imm(c, i12, &co);
            t_dp(c, insn, (hw1 >> 5) & 15, (hw1 >> 4) & 1, hw1 & 15, (hw2 >> 8) & 15, b, co);
            return;
        }
    case 3:                                                   /* 11111 */
        if (hw1 & 0x400) break;                               /* coprocessor */
        if ((hw1 & 0x600) == 0x000) {
            if ((hw1 & 0x100) && !(hw1 & 0x10)) break;        /* (Advanced SIMD element ld/st: 11111001xxx0) */
            t_ldst_single(c, insn);
            return;
        }
        if ((hw1 & 0x700) == 0x200) { t_dp_reg(c, insn); return; }
        if ((hw1 & 0x780) == 0x300) { t_mul(c, insn); return; }
        if ((hw1 & 0x780) == 0x380) { t_long_mul(c, insn); return; }
        break;
    default:
        break;
    }
    /* coprocessor space: same bits 27:0 as in ARM state */
    if ((hw1 & 0xec00) == 0xec00) {
        uint32_t a = 0xe0000000u | (insn & 0x0fffffffu);
        if (hw1 & 0x1000) { undef(c, insn); return; }        /* 2-variants / NEON data */
        if (((a >> 9) & 7) == 5) { vfp_arm(c, a); return; }
        if (((a >> 8) & 15) == 15 && (a & 0x0f000010u) == 0x0e000010u) {
            /* MRC/MCR p15: cp15() reads Rt=PC as insn+8; Thumb PC is never used here */
            if (cp15(c, a)) return;
        }
    }
    undef(c, insn);
}

/* ---------------------------------------------------------------- Thumb */

static void exec_thumb(ArmCpu *c, uint32_t insn)
{
    uint32_t pc4 = g_pc + 4;
    c->r[15] = pc4;
    switch (insn >> 11) {
    case 0: case 1: case 2: {                                  /* shift imm */
        int co, rdn = insn & 7;
        uint32_t r = shift_imm(c, c->r[(insn >> 3) & 7], insn >> 11, (insn >> 6) & 31, &co);
        c->r[rdn] = r;
        if (g_sf) c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (co ? CPSR_C : 0);
        return;
    }
    case 3: {                                                  /* add/sub */
        uint32_t a = c->r[(insn >> 3) & 7];
        uint32_t b = (insn & (1 << 10)) ? (insn >> 6) & 7 : c->r[(insn >> 6) & 7];
        c->r[insn & 7] = (insn & (1 << 9)) ? add_flags(c, a, ~b, 1, g_sf) : add_flags(c, a, b, 0, g_sf);
        return;
    }
    case 4: { uint32_t r = insn & 0xff; c->r[(insn >> 8) & 7] = r; if (g_sf) set_nz(c, r); return; }
    case 5: add_flags(c, c->r[(insn >> 8) & 7], ~(insn & 0xff), 1, 1); return;
    case 6: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], insn & 0xff, 0, g_sf); return; }
    case 7: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], ~(insn & 0xff), 1, g_sf); return; }
    case 8:
        if (!(insn & 0x400)) {                                 /* ALU */
            int rdn = insn & 7, rm = (insn >> 3) & 7, co;
            uint32_t a = c->r[rdn], b = c->r[rm], r;
            switch ((insn >> 6) & 15) {
            case 0: dp(c, 0x0, g_sf, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 1: dp(c, 0x1, g_sf, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 2: case 3: case 4: case 7:
                r = shift_reg(c, a, ((insn >> 6) & 15) == 7 ? 3 : ((insn >> 6) & 15) - 2, b, &co);
                dp(c, 0xD, g_sf, rdn, 0, r, co);
                return;
            case 5: dp(c, 0x5, g_sf, rdn, a, b, 0); return;
            case 6: dp(c, 0x6, g_sf, rdn, a, b, 0); return;
            case 8: dp(c, 0x8, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 9: dp(c, 0x3, g_sf, rdn, b, 0, 0); return;       /* NEG = RSB #0 */
            case 10: dp(c, 0xA, 1, rdn, a, b, 0); return;
            case 11: dp(c, 0xB, 1, rdn, a, b, 0); return;
            case 12: dp(c, 0xC, g_sf, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 13: r = a * b; c->r[rdn] = r; if (g_sf) set_nz(c, r); return;
            case 14: dp(c, 0xE, g_sf, rdn, a, b, (c->cpsr >> 29) & 1); return;
            default: dp(c, 0xF, g_sf, rdn, a, b, (c->cpsr >> 29) & 1); return;
            }
        } else {                                               /* hi register ops / BX */
            int rdn = (insn & 7) | ((insn >> 4) & 8), rm = (insn >> 3) & 15;
            uint32_t b = c->r[rm];
            switch ((insn >> 8) & 3) {
            case 0: setr(c, rdn, c->r[rdn] + b); return;
            case 1: add_flags(c, c->r[rdn], ~b, 1, 1); return;
            case 2: setr(c, rdn, b); return;
            default:
                if (insn & 0x80) { c->r[14] = (g_pc + 2) | 1; }
                bx(c, b);
                return;
            }
        }
    case 9: {                                                  /* LDR pc-rel */
        uint32_t v = ld32(c, (pc4 & ~3u) + (insn & 0xff) * 4, is_user(c));
        if (!c->exc) c->r[(insn >> 8) & 7] = v;
        return;
    }
    case 10: case 11: {                                        /* load/store reg offset */
        uint32_t a = c->r[(insn >> 3) & 7] + c->r[(insn >> 6) & 7], v = 0;
        int rdn = insn & 7, u = is_user(c);
        switch ((insn >> 9) & 7) {
        case 0: st32(c, a, c->r[rdn], u); return;
        case 1: wr(c, a, c->r[rdn] & 0xffff, 2, u); return;
        case 2: wr(c, a, c->r[rdn] & 0xff, 1, u); return;
        case 3: v = (uint32_t)(int8_t)rd(c, a, 1, u); break;
        case 4: v = ld32(c, a, u); break;
        case 5: v = rd(c, a, 2, u); break;
        case 6: v = rd(c, a, 1, u); break;
        default: v = (uint32_t)(int16_t)rd(c, a, 2, u); break;
        }
        if (!c->exc) c->r[rdn] = v;
        return;
    }
    case 12: st32(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 4, c->r[insn & 7], is_user(c)); return;
    case 13: { uint32_t v = ld32(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 4, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 14: wr(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31), c->r[insn & 7] & 0xff, 1, is_user(c)); return;
    case 15: { uint32_t v = rd(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31), 1, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 16: wr(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 2, c->r[insn & 7] & 0xffff, 2, is_user(c)); return;
    case 17: { uint32_t v = rd(c, c->r[(insn >> 3) & 7] + ((insn >> 6) & 31) * 2, 2, is_user(c)); if (!c->exc) c->r[insn & 7] = v; return; }
    case 18: st32(c, c->r[13] + (insn & 0xff) * 4, c->r[(insn >> 8) & 7], is_user(c)); return;
    case 19: { uint32_t v = ld32(c, c->r[13] + (insn & 0xff) * 4, is_user(c)); if (!c->exc) c->r[(insn >> 8) & 7] = v; return; }
    case 20: c->r[(insn >> 8) & 7] = (pc4 & ~3u) + (insn & 0xff) * 4; return;
    case 21: c->r[(insn >> 8) & 7] = c->r[13] + (insn & 0xff) * 4; return;
    case 22: case 23:
        if ((insn & 0xf500) == 0xb100) {                       /* CBZ / CBNZ */
            if ((c->r[insn & 7] != 0) == ((insn >> 11) & 1))
                g_npc = pc4 + (((insn >> 3) & 0x1f) << 1) + ((insn & 0x200) >> 3);
            return;
        }
        if ((insn & 0xff00) == 0xb200) {                       /* SXTH SXTB UXTH UXTB */
            uint32_t v = c->r[(insn >> 3) & 7];
            switch ((insn >> 6) & 3) {
            case 0: v = (uint32_t)(int16_t)v; break;
            case 1: v = (uint32_t)(int8_t)v; break;
            case 2: v &= 0xffff; break;
            default: v &= 0xff; break;
            }
            c->r[insn & 7] = v;
            return;
        }
        if ((insn & 0xff00) == 0xba00 && ((insn >> 6) & 3) != 2) {   /* REV REV16 REVSH */
            uint32_t v = c->r[(insn >> 3) & 7];
            switch ((insn >> 6) & 3) {
            case 0: v = __builtin_bswap32(v); break;
            case 1: v = ((v >> 8) & 0x00ff00ffu) | ((v & 0x00ff00ffu) << 8); break;
            default: v = (uint32_t)(int16_t)(((v >> 8) & 0xff) | ((v & 0xff) << 8)); break;
            }
            c->r[insn & 7] = v;
            return;
        }
        if ((insn & 0xffe8) == 0xb660) {                       /* CPS */
            cps(c, (insn & 0x10) ? 3 : 2, 0, insn & 7, 0);
            return;
        }
        if ((insn & 0xfff7) == 0xb650) {                       /* SETEND */
            if (insn & 8) c->cpsr |= CPSR_E; else c->cpsr &= ~CPSR_E;
            return;
        }
        if ((insn & 0xff00) == 0xbf00) {                       /* IT / hints */
            if (insn & 0xf) c->cpsr = it_set(c->cpsr, insn & 0xff);
            else hint(c, (insn >> 4) & 0xf);
            return;
        }
        if ((insn & 0xff00) == 0xb000) {
            uint32_t off = (insn & 0x7f) * 4;
            c->r[13] = (insn & 0x80) ? c->r[13] - off : c->r[13] + off;
            return;
        }
        if ((insn & 0x0600) == 0x0400) {                       /* PUSH/POP */
            uint32_t list = insn & 0xff;
            if (insn & 0x800) {                                /* POP: LDMIA sp! {list, pc?} */
                if (insn & 0x100) list |= 0x8000;
                ldm_stm(c, 0x08bd0000u | list, 1);
            } else {                                           /* PUSH: STMDB sp! {list, lr?} */
                if (insn & 0x100) list |= 0x4000;
                ldm_stm(c, 0x092d0000u | list, 1);
            }
            return;
        }
        if ((insn & 0xff00) == 0xbe00) {
            c->ifsr = 0x2;
            take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
            return;
        }
        undef(c, insn);
        return;
    case 24: case 25: {                                        /* STMIA/LDMIA rn! */
        int rn = (insn >> 8) & 7;
        uint32_t list = insn & 0xff;
        if (insn & 0x800) {
            /* writeback suppressed when rn in list (loaded value wins) */
            ldm_stm(c, 0x08900000u | (rn << 16) | ((list & (1u << rn)) ? 0 : (1u << 21)) | list, 1);
        } else {
            ldm_stm(c, 0x08a00000u | (rn << 16) | list, 1);
        }
        return;
    }
    case 26: case 27: {
        unsigned cond = (insn >> 8) & 15;
        if (cond == 15) { take_exception(c, ARM_MODE_SVC, 0x08, g_pc + 2, 0); return; }
        if (cond == 14) { undef(c, insn); return; }
        if (cond_pass(c->cpsr, cond))
            g_npc = pc4 + ((int32_t)(int8_t)(insn & 0xff) << 1);
        return;
    }
    case 28:
        g_npc = pc4 + ((int32_t)(insn << 21) >> 20);
        return;
    case 29: {                                                 /* BLX suffix */
        uint32_t t;
        if (insn & 1) { undef(c, insn); return; }
        t = (c->r[14] + ((insn & 0x7ff) << 1)) & ~3u;
        c->r[14] = (g_pc + 2) | 1;
        c->cpsr &= ~CPSR_T;
        g_npc = t;
        return;
    }
    case 30: {
        /* like QEMU: a BL/BLX prefix followed by its suffix runs as one instruction */
        uint32_t nx;
        c->r[14] = pc4 + ((int32_t)(insn << 21) >> 9);
        if (((g_pc + 2) & 0xfff) && fetch(c, g_pc + 2, &nx, 2) && ((nx >> 11) == 31 || ((nx >> 11) == 29 && !(nx & 1)))) {
            g_pc += 2;
            exec_thumb(c, nx);
        }
        return;
    }
    default: {
        uint32_t t = c->r[14] + ((insn & 0x7ff) << 1);
        c->r[14] = (g_pc + 2) | 1;
        g_npc = t & ~1u;
        return;
    }
    }
}

/* ---------------------------------------------------------------- VFPv3 (scalar; no NEON data processing) */

#include <math.h>

#define FPSCR_N (1u << 31)
#define FPSCR_DN (1u << 25)
#define FPSCR_FZ (1u << 24)

static inline uint32_t sreg(ArmCpu *c, unsigned n) { return (uint32_t)(c->d[n >> 1] >> ((n & 1) * 32)); }
static inline void set_sreg(ArmCpu *c, unsigned n, uint32_t v)
{
    unsigned sh = (n & 1) * 32;
    c->d[n >> 1] = (c->d[n >> 1] & ~(0xffffffffull << sh)) | ((uint64_t)v << sh);
}
static inline float f32_of(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline uint32_t bits_f32(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static inline double f64_of(uint64_t v) { double f; memcpy(&f, &v, 8); return f; }
static inline uint64_t bits_f64(double f) { uint64_t v; memcpy(&v, &f, 8); return v; }

static float fz32(ArmCpu *c, float f)
{
    if ((c->fpscr & FPSCR_FZ) && fpclassify(f) == FP_SUBNORMAL) { c->fpscr |= 0x80; return copysignf(0.0f, f); }
    return f;
}
static double fz64(ArmCpu *c, double f)
{
    if ((c->fpscr & FPSCR_FZ) && fpclassify(f) == FP_SUBNORMAL) { c->fpscr |= 0x80; return copysign(0.0, f); }
    return f;
}
static uint32_t res32(ArmCpu *c, float f)
{
    if (isnan(f)) return (c->fpscr & FPSCR_DN) ? 0x7fc00000u : bits_f32(f) | 0x00400000u;
    return bits_f32(fz32(c, f));
}
static uint64_t res64(ArmCpu *c, double f)
{
    if (isnan(f)) return (c->fpscr & FPSCR_DN) ? 0x7ff8000000000000ull : bits_f64(f) | 0x0008000000000000ull;
    return bits_f64(fz64(c, f));
}

/* float -> integer with the rounding mode rm (0 nearest even, 1 +inf, 2 -inf, 3 zero); saturating, IOC on NaN/overflow */
static uint32_t f2i(ArmCpu *c, double v, int uns, int rm)
{
    double r;
    if (isnan(v)) { c->fpscr |= 1; return 0; }
    switch (rm) {
    case 0: r = nearbyint(v); if (fabs(v - trunc(v)) == 0.5) r = 2.0 * nearbyint(v / 2.0); break;
    case 1: r = ceil(v); break;
    case 2: r = floor(v); break;
    default: r = trunc(v); break;
    }
    if (uns) {
        if (r < 0) { c->fpscr |= 1; return 0; }
        if (r > 4294967295.0) { c->fpscr |= 1; return 0xffffffffu; }
        if (r != v) c->fpscr |= 0x10;
        return (uint32_t)r;
    }
    if (r < -2147483648.0) { c->fpscr |= 1; return 0x80000000u; }
    if (r > 2147483647.0) { c->fpscr |= 1; return 0x7fffffffu; }
    if (r != v) c->fpscr |= 0x10;
    return (uint32_t)(int32_t)r;
}

static void vfp_cmp(ArmCpu *c, double a, double b, int e)
{
    uint32_t f;
    if (isnan(a) || isnan(b)) { f = 0x30000000u; if (e) c->fpscr |= 1; }
    else if (a == b) f = 0x60000000u;
    else if (a < b) f = 0x80000000u;
    else f = 0x20000000u;
    c->fpscr = (c->fpscr & 0x0fffffffu) | f;
}

static double vfp_expand_imm(uint32_t insn, int dbl)
{
    uint32_t i8 = ((insn >> 12) & 0xf0) | (insn & 0xf);
    int sgn = i8 >> 7, b6 = (i8 >> 6) & 1;
    if (dbl) {
        uint64_t v = ((uint64_t)sgn << 63) | ((uint64_t)(b6 ? 0xff : 0x100) << 54) | ((uint64_t)(i8 & 0x3f) << 48);
        if (!b6) v = ((uint64_t)sgn << 63) | (1ull << 62) | ((uint64_t)(i8 & 0x3f) << 48);
        else v = ((uint64_t)sgn << 63) | (0xffull << 54) | ((uint64_t)(i8 & 0x3f) << 48);
        return f64_of(v);
    } else {
        uint32_t v = (sgn << 31) | (b6 ? (0x1fu << 25) : (1u << 30)) | ((i8 & 0x3f) << 19);
        return f32_of(v);
    }
}

static int vfp_enabled(ArmCpu *c)
{
    return (c->fpexc & (1u << 30)) && (is_user(c) ? (c->cpacr & 0x00f00000u) == 0x00f00000u : (c->cpacr & 0x00500000u) != 0);
}

static uint16_t f32_to_f16(float f);
static float f16_to_f32(uint16_t h);

static void vfp_arm(ArmCpu *c, uint32_t insn)
{
    int dbl = (insn >> 8) & 1;
    unsigned top = (insn >> 24) & 0xf;
    /* VMRS/VMSR are allowed for FPEXC/FPSID even with the VFP off (privileged) */
    if (top == 0xe && (insn & 0x0fe00f10u) == 0x0ee00a10u) {
        unsigned reg = (insn >> 16) & 15, rt = (insn >> 12) & 15;
        int l = (insn >> 20) & 1;
        if (reg != 8 && reg != 0 && !vfp_enabled(c)) { undef(c, insn); return; }
        if (reg == 8 && is_user(c)) { undef(c, insn); return; }
        if (l) {
            uint32_t v;
            switch (reg) {
            case 0: v = 0x41033090u; break;                   /* FPSID */
            case 1: v = c->fpscr; break;
            case 6: v = 0x01111111u; break;                   /* MVFR1 */
            case 7: v = 0x11110222u; break;                   /* MVFR0 */
            case 8: v = c->fpexc; break;
            default: undef(c, insn); return;
            }
            if (rt == 15) c->cpsr = (c->cpsr & 0x0fffffffu) | (v & 0xf0000000u);
            else c->r[rt] = v;
        } else {
            uint32_t v = c->r[rt];
            switch (reg) {
            case 0: break;
            case 1: c->fpscr = v & 0xffc89f9fu; break;
            case 8: c->fpexc = v & 0x60000000u; break;
            default: undef(c, insn); return;
            }
        }
        return;
    }
    if (!vfp_enabled(c)) { undef(c, insn); return; }
    if (top == 0xc || top == 0xd) {                           /* extension register load/store, 64-bit moves */
        unsigned op = (insn >> 20) & 0x1f, rn = (insn >> 16) & 15;
        unsigned vd = dbl ? (((insn >> 18) & 16) | ((insn >> 12) & 15)) : (((insn >> 11) & 0x1e) | ((insn >> 22) & 1));
        if ((op & 0x1e) == 0x04) {                            /* VMOV two core regs <-> D or two S */
            unsigned rt = (insn >> 12) & 15, rt2 = (insn >> 16) & 15;
            unsigned vm = dbl ? (((insn >> 1) & 16) | (insn & 15)) : (((insn & 15) << 1) | ((insn >> 5) & 1));
            if (op & 1) {
                if (dbl) { c->r[rt] = (uint32_t)c->d[vm]; c->r[rt2] = (uint32_t)(c->d[vm] >> 32); }
                else { c->r[rt] = sreg(c, vm); c->r[rt2] = sreg(c, vm + 1); }
            } else {
                if (dbl) c->d[vm] = ((uint64_t)c->r[rt2] << 32) | c->r[rt];
                else { set_sreg(c, vm, c->r[rt]); set_sreg(c, vm + 1, c->r[rt2]); }
            }
            return;
        }
        if ((op & 0x12) == 0x10) {                            /* VLDR / VSTR */
            uint32_t off = (insn & 0xff) << 2;
            uint32_t base = rn == 15 ? ((c->cpsr & CPSR_T) ? (g_pc + 4) & ~3u : g_pc + 8) : c->r[rn];
            uint32_t a = (insn & (1 << 23)) ? base + off : base - off;
            if (align_fault_f(c, a, 4, 1)) return;
            if (op & 1) {
                uint32_t lo = rd(c, a, 4, is_user(c)); if (c->exc) return;
                if (dbl) {
                    uint32_t hi = rd(c, a + 4, 4, is_user(c)); if (c->exc) return;
                    c->d[vd] = ((uint64_t)hi << 32) | lo;
                } else {
                    set_sreg(c, vd, lo);
                }
            } else {
                if (dbl) {
                    wr(c, a, (uint32_t)c->d[vd], 4, is_user(c)); if (c->exc) return;
                    wr(c, a + 4, (uint32_t)(c->d[vd] >> 32), 4, is_user(c));
                } else {
                    wr(c, a, sreg(c, vd), 4, is_user(c));
                }
            }
            return;
        }
        {                                                     /* VLDM / VSTM (VPUSH / VPOP) */
            int p = (insn >> 24) & 1, u = (insn >> 23) & 1, w = (insn >> 21) & 1, l = (insn >> 20) & 1;
            unsigned imm = insn & 0xff, n = dbl ? imm / 2 : imm, i;
            uint32_t base = c->r[rn], a = u ? base : base - imm * 4;
            if (p == u || n == 0) { undef(c, insn); return; }
            if (align_fault_f(c, a, 4, 1)) return;
            for (i = 0; i < n; i++) {
                if (dbl) {
                    if (l) {
                        uint32_t lo = rd(c, a, 4, is_user(c)), hi;
                        if (c->exc) return;
                        hi = rd(c, a + 4, 4, is_user(c)); if (c->exc) return;
                        c->d[(vd + i) & 31] = ((uint64_t)hi << 32) | lo;
                    } else {
                        wr(c, a, (uint32_t)c->d[(vd + i) & 31], 4, is_user(c)); if (c->exc) return;
                        wr(c, a + 4, (uint32_t)(c->d[(vd + i) & 31] >> 32), 4, is_user(c)); if (c->exc) return;
                    }
                    a += 8;
                } else {
                    if (l) { uint32_t v = rd(c, a, 4, is_user(c)); if (c->exc) return; set_sreg(c, (vd + i) & 31, v); }
                    else { wr(c, a, sreg(c, (vd + i) & 31), 4, is_user(c)); if (c->exc) return; }
                    a += 4;
                }
            }
            if (w) c->r[rn] = u ? base + imm * 4 : base - imm * 4;
            return;
        }
    }
    if (top == 0xe && (insn & 0x10)) {                        /* 8/16/32-bit transfers */
        unsigned rt = (insn >> 12) & 15, l = (insn >> 20) & 1;
        if ((insn & 0x0fe00f10u) == 0x0e000a10u) {            /* VMOV core <-> S */
            unsigned vn = ((insn >> 15) & 0x1e) | ((insn >> 7) & 1);
            if (l) c->r[rt] = sreg(c, vn); else set_sreg(c, vn, c->r[rt]);
            return;
        }
        if ((insn & 0x0fd00f1fu) == 0x0e000b10u && !(insn & 0x60)) {   /* VMOV D[x] <- core (32-bit) */
            unsigned vd = ((insn >> 3) & 16) | ((insn >> 16) & 15), x = (insn >> 21) & 1;
            c->d[vd] = (c->d[vd] & ~(0xffffffffull << (32 * x))) | ((uint64_t)c->r[rt] << (32 * x));
            return;
        }
        if ((insn & 0x0fd00f1fu) == 0x0e100b10u && !(insn & 0x60)) {   /* VMOV core <- D[x] (32-bit) */
            unsigned vn = ((insn >> 3) & 16) | ((insn >> 16) & 15), x = (insn >> 21) & 1;
            c->r[rt] = (uint32_t)(c->d[vn] >> (32 * x));
            return;
        }
        undef(c, insn);                                       /* 8/16-bit scalar moves, VDUP: not yet */
        return;
    }
    if (top != 0xe) { undef(c, insn); return; }
    {                                                         /* data processing */
        unsigned opc1 = ((insn >> 20) & 0xb), opc2 = (insn >> 16) & 15, opc3 = (insn >> 6) & 3;
        unsigned vd = dbl ? (((insn >> 18) & 16) | ((insn >> 12) & 15)) : (((insn >> 11) & 0x1e) | ((insn >> 22) & 1));
        unsigned vn = dbl ? (((insn >> 3) & 16) | ((insn >> 16) & 15)) : (((insn >> 15) & 0x1e) | ((insn >> 7) & 1));
        unsigned vm = dbl ? (((insn >> 1) & 16) | (insn & 15)) : (((insn & 15) << 1) | ((insn >> 5) & 1));
        double a, b, d, r;
#define LD(n) (dbl ? fz64(c, f64_of(c->d[n])) : (double)fz32(c, f32_of(sreg(c, n))))
#define ST(n, v) do { if (dbl) c->d[n] = res64(c, (v)); else set_sreg(c, n, res32(c, (float)(v))); } while (0)
        if (opc1 != 0xb) {
            a = LD(vn); b = LD(vm);
            if (dbl) {
                switch (opc1) {
                case 0: case 1: { double p = a * b; if (opc3 & 1) p = -p; d = LD(vd); if (opc1 == 1) d = -d; r = d + p; break; }
                case 2: r = a * b; if (opc3 & 1) r = -r; break;
                case 3: r = (opc3 & 1) ? a - b : a + b; break;
                case 8: r = a / b; break;
                default: undef(c, insn); return;
                }
                ST(vd, r);
            } else {
                float fa = (float)a, fb = (float)b, fr, fd;
                switch (opc1) {
                case 0: case 1: { float p = fa * fb; if (opc3 & 1) p = -p; fd = (float)LD(vd); if (opc1 == 1) fd = -fd; fr = fd + p; break; }
                case 2: fr = fa * fb; if (opc3 & 1) fr = -fr; break;
                case 3: fr = (opc3 & 1) ? fa - fb : fa + fb; break;
                case 8: fr = fa / fb; break;
                default: undef(c, insn); return;
                }
                set_sreg(c, vd, res32(c, fr));
            }
            return;
        }
        if (!(opc3 & 1)) {                                    /* VMOV immediate */
            double v = vfp_expand_imm(insn, dbl);
            if (dbl) c->d[vd] = bits_f64(v); else set_sreg(c, vd, bits_f32((float)v));
            return;
        }
        switch (opc2) {
        case 0:
            if (opc3 == 1) {                                  /* VMOV reg */
                if (dbl) c->d[vd] = c->d[vm]; else set_sreg(c, vd, sreg(c, vm));
            } else {                                          /* VABS */
                if (dbl) c->d[vd] = c->d[vm] & ~(1ull << 63); else set_sreg(c, vd, sreg(c, vm) & 0x7fffffffu);
            }
            return;
        case 1:
            if (opc3 == 1) {                                  /* VNEG */
                if (dbl) c->d[vd] = c->d[vm] ^ (1ull << 63); else set_sreg(c, vd, sreg(c, vm) ^ 0x80000000u);
            } else {                                          /* VSQRT */
                if (dbl) c->d[vd] = res64(c, sqrt(LD(vm)));
                else set_sreg(c, vd, res32(c, sqrtf((float)LD(vm))));
            }
            return;
        case 2: case 3: {                                     /* VCVTB/VCVTT half <-> single */
            int top16 = (insn >> 7) & 1;
            if (dbl) { undef(c, insn); return; }
            if (opc2 == 2) set_sreg(c, vd, bits_f32(f16_to_f32((uint16_t)(sreg(c, vm) >> (top16 * 16)))));
            else {
                uint32_t h = f32_to_f16(f32_of(sreg(c, vm)));
                set_sreg(c, vd, (sreg(c, vd) & ~(0xffffu << (top16 * 16))) | (h << (top16 * 16)));
            }
            return;
        }
        case 4: case 5:                                       /* VCMP / VCMPE */
            vfp_cmp(c, LD(vd), opc2 == 5 ? 0.0 : LD(vm), (opc3 & 2) != 0);
            return;
        case 7:                                               /* VCVT double <-> single */
            if (opc3 != 3) { undef(c, insn); return; }
            if (dbl) set_sreg(c, (((insn >> 11) & 0x1e) | ((insn >> 22) & 1)), res32(c, (float)fz64(c, f64_of(c->d[vm]))));
            else c->d[((insn >> 18) & 16) | ((insn >> 12) & 15)] = res64(c, (double)fz32(c, f32_of(sreg(c, vm))));
            return;
        case 8: {                                             /* VCVT int -> float (Sm holds the integer) */
            unsigned sm = ((insn & 15) << 1) | ((insn >> 5) & 1);
            uint32_t iv = sreg(c, sm);
            double v = (opc3 & 2) ? (double)(int32_t)iv : (double)iv;
            if (dbl) c->d[vd] = res64(c, v); else set_sreg(c, vd, res32(c, (float)v));
            return;
        }
        case 12: case 13: {                                   /* VCVT(R) float -> int, result in Sd */
            unsigned sd = ((insn >> 11) & 0x1e) | ((insn >> 22) & 1);
            int rm = (opc3 & 2) ? 3 : (int)((c->fpscr >> 22) & 3);
            set_sreg(c, sd, f2i(c, LD(vm), opc2 == 12, rm));
            return;
        }
        case 10: case 11: case 14: case 15: {                 /* VCVT fixed point <-> float (in place) */
            int sx = (insn >> 7) & 1, uns = opc2 & 1, tofix = opc2 >= 14;
            unsigned fbits = (sx ? 32 : 16) - (((insn & 15) << 1) | ((insn >> 5) & 1));
            double scale = ldexp(1.0, (int)fbits);
            if (tofix) {
                uint32_t v = f2i(c, LD(vd) * scale, uns, 3);
                if (!sx) {
                    /* 16-bit: saturate to 16 bits */
                    if (uns) v = v > 0xffff ? 0xffff : v;
                    else { int32_t s = (int32_t)v; v = (uint32_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s) & 0xffff; }
                    if (!uns) v = (uint32_t)(int32_t)(int16_t)v;
                }
                if (dbl) c->d[vd] = (uint64_t)v | ((!uns && (v >> 31)) ? 0xffffffff00000000ull : 0);
                else set_sreg(c, vd, v);
            } else {
                uint32_t raw = dbl ? (uint32_t)c->d[vd] : sreg(c, vd);
                double v;
                if (!sx) v = uns ? (double)(raw & 0xffff) : (double)(int16_t)raw;
                else v = uns ? (double)raw : (double)(int32_t)raw;
                v /= scale;
                if (dbl) c->d[vd] = res64(c, v); else set_sreg(c, vd, res32(c, (float)v));
            }
            return;
        }
        default:
            undef(c, insn);
            return;
        }
#undef LD
#undef ST
    }
}

static uint16_t f32_to_f16(float f)
{
    uint32_t x = bits_f32(f), s = (x >> 16) & 0x8000, e = (x >> 23) & 0xff, m = x & 0x7fffff;
    int ne;
    if (e == 0xff) return s | 0x7c00 | (m ? 0x200 | (m >> 13) : 0);
    ne = (int)e - 127 + 15;
    if (ne >= 31) return s | 0x7c00;
    if (ne <= 0) {
        uint32_t mm, r;
        if (ne < -10) return s;
        mm = m | 0x800000;
        r = mm >> (14 - ne);
        if ((mm >> (13 - ne)) & 1 && (((mm & ((1u << (13 - ne)) - 1)) != 0) || (r & 1))) r++;
        return s | r;
    }
    {
        uint32_t r = (ne << 10) | (m >> 13);
        if ((m & 0x1000) && ((m & 0xfff) || (r & 1))) r++;
        return s | r;
    }
}

static float f16_to_f32(uint16_t h)
{
    uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 0x3ff;
    if (e == 31) return f32_of(s | 0x7f800000u | (m << 13));
    if (e == 0) {
        float v = ldexpf((float)m, -24);
        return s ? -v : v;
    }
    return f32_of(s | ((e - 15 + 127) << 23) | (m << 13));
}

/* ---------------------------------------------------------------- run */

void arm_init(ArmCpu *c, uint8_t **pmap_r, uint8_t **pmap_w, ArmBus bus)
{
    memset(c, 0, sizeof(*c));
    c->pmap_r = pmap_r;
    c->pmap_w = pmap_w;
    c->bus = bus;
    arm_reset(c);
}

void arm_reset(ArmCpu *c)
{
    memset(c->r, 0, sizeof(c->r));
    memset(c->bank_r13, 0, sizeof(c->bank_r13));
    memset(c->bank_r14, 0, sizeof(c->bank_r14));
    memset(c->bank_spsr, 0, sizeof(c->bank_spsr));
    memset(c->usr_r8_12, 0, sizeof(c->usr_r8_12));
    memset(c->fiq_r8_12, 0, sizeof(c->fiq_r8_12));
    c->cpsr = ARM_MODE_SVC | CPSR_A | CPSR_I | CPSR_F | CPSR_Z;   /* as QEMU */
    c->spsr = 0;
    c->sctlr = ARM_RESET_SCTLR;
    c->actlr = c->cpacr = c->ttbr0 = c->ttbr1 = c->ttbcr = c->dacr = 0;
    c->dfsr = c->ifsr = c->dfar = c->ifar = c->par = c->prrr = c->nmrr = 0;
    c->vbar = c->contextid = c->tpidr[0] = c->tpidr[1] = c->tpidr[2] = c->csselr = 0;
    memset(c->d, 0, sizeof(c->d));
    c->fpscr = c->fpexc = 0;
    c->excl_addr = ~0u;
    c->event = 0;
    c->halted = 0;
    c->pending = 1;
    arm_tlb_flush(c);
}

static void trace_state(ArmCpu *c)
{
    FILE *f = c->trace_fp;
    int i;
    if (c->trace == 2) { fprintf(f, "%08x\n", c->r[15]); return; }
    fprintf(f, "%08x", c->r[15]);
    for (i = 0; i < 15; i++)
        fprintf(f, " %08x", c->r[i]);
    fprintf(f, " %08x\n", c->cpsr);
}

uint64_t arm_run(ArmCpu *c, uint64_t n)
{
    uint64_t done = 0;
    while (done < n) {
        uint32_t insn;
        if (c->pending) {
            c->pending = 0;
            if (c->fiq_line || c->irq_line) {
                c->halted = 0;
                if (c->fiq_line && !(c->cpsr & CPSR_F)) {
                    g_npc = c->r[15];
                    take_exception(c, ARM_MODE_FIQ, 0x1c, c->r[15] + 4, 1);
                    c->r[15] = g_npc;
                } else if (c->irq_line && !(c->cpsr & CPSR_I)) {
                    g_npc = c->r[15];
                    take_exception(c, ARM_MODE_IRQ, 0x18, c->r[15] + 4, 0);
                    c->r[15] = g_npc;
                }
            }
        }
        if (c->halted) {
            if (!c->irq_line && !c->fiq_line)
                break;
            c->halted = 0;
            c->pending = 1;
            continue;
        }
        g_pc = c->r[15];
        if (c->trace)
            trace_state(c);
        c->exc = 0;
        if (c->cpsr & CPSR_T) {
            uint32_t before = c->cpsr;
            if (!fetch(c, g_pc, &insn, 2)) goto pabt;
            if (insn >= 0xe800) {
                uint32_t hw2;
                if (!fetch(c, g_pc + 2, &hw2, 2)) goto pabt;
                insn = (insn << 16) | hw2;
                g_npc = g_pc + 4;
            } else {
                g_npc = g_pc + 2;
            }
            if (before & CPSR_IT) {
                unsigned it = it_state(before);
                g_sf = 0;
                if (cond_pass(before, it >> 4))
                    goto t_exec;
                c->r[15] = g_pc + 4;
            } else {
                g_sf = 1;
            t_exec:
                if (insn >= 0xe8000000u) exec_thumb32(c, insn);
                else exec_thumb(c, insn);
            }
            if ((before & CPSR_IT) && !c->exc && !((c->cpsr ^ before) & CPSR_IT))
                it_advance(c);
        } else {
            if (!fetch(c, g_pc, &insn, 4)) goto pabt;
            g_npc = g_pc + 4;
            exec_arm(c, insn);
        }
        if (c->exc) {          /* data abort */
            c->exc = 0;
            take_exception(c, ARM_MODE_ABT, 0x10, g_pc + 8, 0);
        }
        if (g_npc == c->idle_target && c->idle_branch && (g_pc == c->idle_branch || g_pc == c->idle_branch2 || g_pc == c->idle_branch3)) {
            c->halted = 1;
            c->idle_hits++;
        }
        c->r[15] = g_npc;
        c->insns++;
        done++;
        if (c->stop_req) { c->stop_req = 0; break; }
        continue;
    pabt:
        c->exc = 0;
        take_exception(c, ARM_MODE_ABT, 0x0c, g_pc + 4, 0);
        c->r[15] = g_npc;
        c->insns++;
        done++;
    }
    return done;
}
