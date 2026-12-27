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

static uint32_t rd(ArmCpu *c, uint32_t va, int size, int user)
{
    ArmTlbEntry tmp, *e;
    uint32_t v;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return 0;
    if ((va & 0xfff) + size > 0x1000) {      /* page-crossing: byte-wise */
        int i;
        for (v = 0, i = 0; i < size && !c->exc; i++)
            v |= rd(c, va + i, 1, user) << (8 * i);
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

static void wr(ArmCpu *c, uint32_t va, uint32_t v, int size, int user)
{
    ArmTlbEntry tmp, *e;
    va = fcse(c, va);
    if (align_fault(c, va, size))
        return;
    if ((va & 0xfff) + size > 0x1000) {
        int i;
        for (i = 0; i < size && !c->exc; i++)
            wr(c, va + i, (v >> (8 * i)) & 0xff, 1, user);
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

/* QEMU does not rotate unaligned LDR on v5: a plain unaligned access (or an alignment fault) */
static inline uint32_t ld32(ArmCpu *c, uint32_t a, int u) { return rd(c, a, 4, u); }
static inline void st32(ArmCpu *c, uint32_t a, uint32_t v, int u) { wr(c, a, v, 4, u); }

/* instruction fetch; returns 0 on prefetch abort */
static int fetch(ArmCpu *c, uint32_t pc, uint32_t *insn, int size)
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
    int t = (c->cpsr & CPSR_T) != 0;
    if (c->undef_hook)
        c->undef_hook(c, insn, g_pc);
    take_exception(c, ARM_MODE_UND, 0x04, g_pc + (t ? 2 : 4), 0);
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
        else c->halted = 2;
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
    if (exec_arm_v7(c, insn))
        return;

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
        c->cpsr = (c->cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (r & CPSR_N) | (r ? 0 : CPSR_Z) | (co ? CPSR_C : 0);
        return;
    }
    case 3: {                                                  /* add/sub */
        uint32_t a = c->r[(insn >> 3) & 7];
        uint32_t b = (insn & (1 << 10)) ? (insn >> 6) & 7 : c->r[(insn >> 6) & 7];
        c->r[insn & 7] = (insn & (1 << 9)) ? add_flags(c, a, ~b, 1, 1) : add_flags(c, a, b, 0, 1);
        return;
    }
    case 4: { uint32_t r = insn & 0xff; c->r[(insn >> 8) & 7] = r; set_nz(c, r); return; }
    case 5: add_flags(c, c->r[(insn >> 8) & 7], ~(insn & 0xff), 1, 1); return;
    case 6: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], insn & 0xff, 0, 1); return; }
    case 7: { int n = (insn >> 8) & 7; c->r[n] = add_flags(c, c->r[n], ~(insn & 0xff), 1, 1); return; }
    case 8:
        if (!(insn & 0x400)) {                                 /* ALU */
            int rdn = insn & 7, rm = (insn >> 3) & 7, co;
            uint32_t a = c->r[rdn], b = c->r[rm], r;
            switch ((insn >> 6) & 15) {
            case 0: dp(c, 0x0, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 1: dp(c, 0x1, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 2: case 3: case 4: case 7:
                r = shift_reg(c, a, ((insn >> 6) & 15) == 7 ? 3 : ((insn >> 6) & 15) - 2, b, &co);
                dp(c, 0xD, 1, rdn, 0, r, co);
                return;
            case 5: dp(c, 0x5, 1, rdn, a, b, 0); return;
            case 6: dp(c, 0x6, 1, rdn, a, b, 0); return;
            case 8: dp(c, 0x8, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 9: dp(c, 0x3, 1, rdn, b, 0, 0); return;       /* NEG = RSB #0 */
            case 10: dp(c, 0xA, 1, rdn, a, b, 0); return;
            case 11: dp(c, 0xB, 1, rdn, a, b, 0); return;
            case 12: dp(c, 0xC, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            case 13: r = a * b; c->r[rdn] = r; set_nz(c, r); return;
            case 14: dp(c, 0xE, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
            default: dp(c, 0xF, 1, rdn, a, b, (c->cpsr >> 29) & 1); return;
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

/* ---------------------------------------------------------------- VFP (placeholder) */

/* VFP is not implemented yet: UNDEFINED, as with the FPU disabled. */
static void vfp_arm(ArmCpu *c, uint32_t insn)
{
    undef(c, insn);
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
            if (!fetch(c, g_pc, &insn, 2)) goto pabt;
            g_npc = g_pc + 2;
            exec_thumb(c, insn);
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
