/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ic705-lite: the rz-a1h machine (qemu-machine/src, unchanged) on web/core + web/shim, native.
 *   ic705-lite FLASH [-t SECONDS] [-o lcd.ppm] [-n NS_PER_INSN] [-e T:PATH:PROP:VALUE]... [-v]
 * Runs SECONDS of virtual time, then writes the LCD as a PPM. The flash image is only read.
 * Grown from the TH-D7x engine's lite runner.
 */
#include "../shim/qemu-shim-hw.h"
#include "../core/armv7.h"

extern const char *shim_kernel_filename;

static void serial_out(void *opaque, const uint8_t *buf, int len)
{
    fprintf(stderr, "[uart%d] ", (int)(intptr_t)opaque);
    fwrite(buf, 1, len, stderr);
    fputc('\n', stderr);
}

static double wall(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int dump_lcd(const char *path)
{
    QemuConsole *c = shim_console;
    FILE *f;
    int lit = 0;
    if (!c) { fprintf(stderr, "no console\n"); return 0; }
    if (c->ops && c->ops->gfx_update) c->ops->gfx_update(c->opaque);
    if (!c->surface.data) { fprintf(stderr, "no surface\n"); return 0; }
    f = fopen(path, "wb");
    if (!f) { perror(path); return 0; }
    fprintf(f, "P6\n%d %d\n255\n", c->surface.width, c->surface.height);
    for (int y = 0; y < c->surface.height; y++)
        for (int x = 0; x < c->surface.width; x++) {
            uint32_t p = ((uint32_t *)(c->surface.data + y * c->surface.stride))[x];
            fputc((p >> 16) & 0xff, f); fputc((p >> 8) & 0xff, f); fputc(p & 0xff, f);
            lit += ((p >> 16) & 0xff) + ((p >> 8) & 0xff) + (p & 0xff) > 120;
        }
    fclose(f);
    return lit;
}

typedef struct { double t; char *path, *prop, *val; } Ev;
static Ev evs[256];
static int n_ev;
static void add_ev(const char *spec)
{
    char **f = g_strsplit(spec, ":", 4);
    if (g_strv_length(f) == 4 && n_ev < 256)
        evs[n_ev++] = (Ev){ atof(f[0]), g_strdup(f[1]), g_strdup(f[2]), g_strdup(f[3]) };
    else fprintf(stderr, "bad event %s\n", spec);
    g_strfreev(f);
}

/* The radio's power-up as the panel does it (host/panel/panel.py _power_on), paced on emulated time:
 * POWER key held 0..2 s; when the firmware's USB driver is up (0xE8010030 != 0) a USB host enumerates the device
 * through /machine/usb0's "host" property, opens the CI-V port and sends CI-V 18 01 until the radio answers FB. */
static const char *pw_steps[] = {
    "attach", "reset", "setup 80 06 0100 0000 0040", "in 0", "status", "setup 00 05 0007 0000 0000",
    "setup 80 06 0200 0000 00ff", "in 0", "in 0", "in 0", "status", "setup 00 09 0001 0000 0000", "=ctl 3",
    "setup 21 20 0000 0000 0007", "out 0 00c20100000008", "status", "=ctl 2", "setup 21 22 0003 0000 0000", "=ctl 2",
    "setup 21 20 0000 0002 0007", "out 0 00c20100000008", "status", "=ctl 2", "setup 21 22 0003 0002 0000", "=ctl 2",
    "=civ", NULL };
static int pw_i = -2, pw_tries;
static int64_t pw_at, pw_wait_until;

static void power_on_step(void)
{
    int64_t now = shim_virtual_ns;
    char *err = NULL, *st;
    if (pw_i == -3 || now < pw_at) return;
    if (pw_i == -2) {                                   /* release POWER at 2 s */
        if (now < 2000000000LL) return;
        shim_qom_set("/machine/gpio", "pin", "3.9=0", &err);
        pw_i = -1;
        return;
    }
    if (pw_i == -1) {                                   /* wait for the USB driver */
        uint16_t v = 0;
        address_space_read(&address_space_memory, 0xE8010030u, MEMTXATTRS_UNSPECIFIED, &v, 2);
        if (!v) { pw_at = now + 50000000LL; return; }
        fprintf(stderr, "USB driver up at vt %.2f s\n", now * 1e-9);
        pw_i = 0;
    }
    const char *c = pw_steps[pw_i];
    if (!c) { pw_i = -3; return; }
    if (!strncmp(c, "=ctl", 4)) {
        if (!pw_wait_until) pw_wait_until = now + (int64_t)(atof(c + 5) * 1e9);
        st = shim_qom_get("/machine/usb0", "host");
        int done = st && strstr(st, "ctsq=0");
        if (!done && now < pw_wait_until) { g_free(st); pw_at = now + 20000000LL; return; }
        if (!done) fprintf(stderr, "USB: control transfer open at vt %.2f s: %.120s\n", now * 1e-9, st ? st : "");
        g_free(st);
        pw_wait_until = 0;
        pw_i++;
        return;
    }
    if (!strcmp(c, "=civ")) {
        if (pw_tries % 2 == 0) {
            shim_qom_set("/machine/usb0", "host", "out 1 fefea4e01801fd", &err);
            pw_tries++;
            pw_at = now + 500000000LL;
            return;
        }
        shim_qom_set("/machine/usb0", "host", "in 2", &err);
        st = shim_qom_get("/machine/usb0", "host");
        if (st && strstr(st, "fbfd")) { fprintf(stderr, "power on confirmed at vt %.2f s\n", now * 1e-9); pw_i = -3; }
        else if (++pw_tries >= 8) { fprintf(stderr, "power on: no answer\n"); pw_i = -3; }
        g_free(st);
        pw_at = now + 100000000LL;
        return;
    }
    if (!shim_qom_set("/machine/usb0", "host", c, &err)) fprintf(stderr, "usb0 host %s: %s\n", c, err);
    pw_i++;
    pw_at = now + 150000000LL;
}

static void undef_log(ArmCpu *c, uint32_t insn, uint32_t pc)
{
    static int n;
    if (n++ < 20) fprintf(stderr, "UND %08x at %08x (cpsr %08x)\n", insn, pc, c->cpsr);
}

/* IC705_CHECK=REC.bin: compare every executed PC with a recording of tests/replay/rec_plugin.c (QEMU) and stop at
 * the first difference; the I/O load values of the recording are checked against the device models too. */
static uint32_t *chk;
static size_t chk_n, chk_i;
static int check_step(ArmCpu *cpu)
{
    static long long trace_at = -2;
    if (trace_at == -2) trace_at = getenv("IC705_TRACE_AT") ? atoll(getenv("IC705_TRACE_AT")) : -1;
    if (trace_at >= 0 && (long long)cpu->insns >= trace_at && !cpu->trace) { cpu->trace = 1; cpu->trace_fp = stderr; }
    while (chk_i < chk_n && (chk[chk_i] & 1)) chk_i += 3;
    if (chk_i >= chk_n) return 0;
    if (cpu->r[15] != chk[chk_i] && !cpu->halted) {
        fprintf(stderr, "CHECK: differs at instruction %llu: lite pc %08x, QEMU pc %08x (cpsr %08x, lr %08x)\n",
                (unsigned long long)cpu->insns, cpu->r[15], chk[chk_i], cpu->cpsr, cpu->r[14]);
        fprintf(stderr, "  previous PCs (both):");
        for (size_t k = chk_i, m = 0; k > 0 && m < 12; k--) if (!(chk[k - 1] & 1) && (k < 3 || !(chk[k - 3] & 1) || 1)) { fprintf(stderr, " %08x", chk[k - 1]); m++; }
        fprintf(stderr, "\n  code:");
        for (uint32_t a = cpu->r[15] - 16; a != cpu->r[15] + 4; a += 4) {
            uint32_t pa, w = 0;
            if (arm_virt_to_phys(cpu, a, &pa) && shim_pmap_r[pa >> 12]) memcpy(&w, shim_pmap_r[pa >> 12] + (pa & 0xfff), 4);
            fprintf(stderr, " %08x:%08x", a, w);
        }
        fprintf(stderr, "\n  fpscr %08x fpexc %08x s0 %08x s1 %08x d0 %016llx", cpu->fpscr, cpu->fpexc, (uint32_t)cpu->d[0], (uint32_t)(cpu->d[0] >> 32), (unsigned long long)cpu->d[0]);
        fprintf(stderr, "\n  regs:");
        for (int r = 0; r < 15; r++) fprintf(stderr, " %08x", cpu->r[r]);
        fprintf(stderr, "\n");
        /* the I/O loads QEMU saw just before */
        for (size_t k = chk_i > 600 ? chk_i - 600 : 0; k < chk_i; k++)
            if (chk[k] & 1) { fprintf(stderr, "  QEMU io %08x = %08x\n", chk[k + 1], chk[k + 2]); k += 2; }
        return -1;
    }
    if (!cpu->halted) chk_i++;
    return 1;
}

static uint32_t (*orig_read)(void *, uint32_t, int);
static void (*orig_write)(void *, uint32_t, uint32_t, int);
static FILE *iolog;      /* IC705_IOLOG=FILE: every I/O load and store in the recorder plugin's REC_IO_ONLY format */
static int cpg(uint32_t pa) { return (pa >= 0xfcfe0000u && pa < 0xfcfe0500u) || (pa >= 0xfcff1800u && pa < 0xfcff1820u); }
static void iolog_put(uint32_t pa, uint32_t v, int size, int store)
{
    uint32_t w[3] = { 1u | ((size == 4 ? 2u : size == 2 ? 1u : 0u) << 1) | (store ? 8u : 0u), pa, v };
    if (!cpg(pa)) fwrite(w, 4, 3, iolog);
}
static uint32_t log_read(void *o, uint32_t pa, int size) { uint32_t v = orig_read(o, pa, size); iolog_put(pa, v, size, 0); return v; }
static void log_write(void *o, uint32_t pa, uint32_t v, int size) { iolog_put(pa, v, size, 1); orig_write(o, pa, v, size); }
static int io_bad;
static uint32_t check_read(void *o, uint32_t pa, int size)
{
    uint32_t v = orig_read(o, pa, size);
    if ((pa >= 0xfcfe0000u && pa < 0xfcfe0500u) || (pa >= 0xfcff1800u && pa < 0xfcff1820u))
        return v;                       /* the CPG is plain RAM in QEMU: not in the recording */
    if (chk_n && chk_i + 2 < chk_n && (chk[chk_i] & 1)) {
        if (chk[chk_i + 1] != pa || chk[chk_i + 2] != v) {
            if (io_bad++ < 10)
                fprintf(stderr, "CHECK: I/O load at insn %llu: lite %08x = %08x, QEMU %08x = %08x\n",
                        (unsigned long long)shim_cpu->core->insns, pa, v, chk[chk_i + 1], chk[chk_i + 2]);
        }
        chk_i += 3;
    } else if (chk_n && io_bad++ < 10) {
        fprintf(stderr, "CHECK: I/O load %08x = %08x at insn %llu that QEMU did not make\n", pa, v,
                (unsigned long long)shim_cpu->core->insns);
    }
    return v;
}

int main(int argc, char **argv)
{
    const char *flash = NULL, *out = "lcd.ppm";
    double secs = 10;
    int64_t ns_per_insn = 4;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) ns_per_insn = atoll(argv[++i]);
        else if (!strcmp(argv[i], "-e") && i + 1 < argc) add_ev(argv[++i]);
        else if (!strcmp(argv[i], "-v")) qemu_loglevel = LOG_UNIMP | LOG_GUEST_ERROR;
        else flash = argv[i];
    }
    if (!flash) { fprintf(stderr, "usage: ic705-lite FLASH [-t s] [-o lcd.ppm]\n"); return 2; }
    shim_kernel_filename = flash;
    for (int i = 0; i < 4; i++) shim_serial[i] = shim_chardev_host("serial", serial_out, (void *)(intptr_t)i);
    shim_rtc_base = time(NULL);

    MachineState *ms = shim_machine_create("rz-a1h");
    if (!ms) { fprintf(stderr, "no machine rz-a1h\n"); return 1; }
    ArmCpu *cpu = shim_cpu->core;
    cpu->undef_hook = undef_log;
    cpu->wfe_is_nop = getenv("IC705_WFE_NOP") != NULL;
    shim_ns_per_insn = ns_per_insn;

    if (getenv("IC705_CHECK")) {
        FILE *cf = fopen(getenv("IC705_CHECK"), "rb");
        if (cf) {
            fseek(cf, 0, SEEK_END); chk_n = ftell(cf) / 4; fseek(cf, 0, SEEK_SET);
            chk = g_malloc(chk_n * 4);
            if (fread(chk, 4, chk_n, cf) != chk_n) chk_n = 0;
            fclose(cf);
            orig_read = cpu->bus.read;
            cpu->bus.read = check_read;
        }
    }
    if (getenv("IC705_IOLOG") && (iolog = fopen(getenv("IC705_IOLOG"), "wb"))) {
        orig_read = cpu->bus.read; orig_write = cpu->bus.write;
        cpu->bus.read = log_read; cpu->bus.write = log_write;
    }
    int power = !getenv("IC705_NO_POWER");
    if (power) { char *err = NULL; shim_qom_set("/machine/gpio", "pin", "3.9=1", &err); }
    else pw_i = -3;
    int64_t end = (int64_t)(secs * 1e9), idle_ns = 0;
    double t0 = wall(), next_report = 1.0;
    while (shim_virtual_ns < end) {
        int64_t dl = shim_next_deadline();
        for (int i = 0; i < n_ev; i++) {
            int64_t et = (int64_t)(evs[i].t * 1e9);
            if (evs[i].path && et <= shim_virtual_ns) {
                char *err = NULL;
                if (!shim_qom_set(evs[i].path, evs[i].prop, evs[i].val, &err)) fprintf(stderr, "qom-set: %s\n", err);
                g_free(evs[i].path); evs[i].path = NULL;
            } else if (evs[i].path && et < dl) {
                dl = et;
            }
        }
        if (pw_i != -3 && pw_at > shim_virtual_ns && pw_at < dl) dl = pw_at;
        int64_t lim = MIN(dl, end);
        int64_t budget = (lim - shim_virtual_ns) / ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        shim_insn_base = cpu->insns;
        uint64_t n;
        if (chk_n) {
            int r = 0;
            for (n = 0; (int64_t)n < budget; ) {
                r = check_step(cpu);
                if (r <= 0) break;
                uint64_t k = arm_run(cpu, 1);
                n += k;
                if (!k || cpu->stop_req) break;
            }
            if (r < 0) break;
            if (r == 0) { fprintf(stderr, "CHECK: end of recording, %llu instructions the same\n", (unsigned long long)cpu->insns); chk_n = 0; }
        } else {
            n = arm_run(cpu, budget);
        }
        shim_virtual_ns += n * ns_per_insn;
        shim_insn_base = cpu->insns;
        if (cpu->halted && (int64_t)n < budget) {
            int64_t to = MIN(dl, end);
            if (to > shim_virtual_ns) { idle_ns += to - shim_virtual_ns; shim_virtual_ns = to; }
        }
        shim_poll();
        shim_run_timers();
        power_on_step();
        if (shim_virtual_ns * 1e-9 >= next_report) {
            fprintf(stderr, "vt %.1f s, %llu insns, pc %08x, wall %.1f s\n", shim_virtual_ns * 1e-9,
                    (unsigned long long)cpu->insns, cpu->r[15], wall() - t0);
            next_report += 1.0;
        }
        if (shim_reset_requested == 1) { fprintf(stderr, "system reset at %.3f s\n", shim_virtual_ns * 1e-9); shim_system_reset(); }
        else if (shim_reset_requested == 2) break;
    }
    if (iolog) fclose(iolog);
    double w = wall() - t0;
    fprintf(stderr, "virtual %.3f s (idle %.3f s) in %.3f s wall = %.2fx real time; %llu insns, %.1f MIPS; pc %08x\n",
            shim_virtual_ns * 1e-9, idle_ns * 1e-9, w, shim_virtual_ns * 1e-9 / w,
            (unsigned long long)cpu->insns, cpu->insns / w / 1e6, cpu->r[15]);
    if (getenv("IC705_VDC")) {
        static const uint32_t planes[] = { 0x200, 0x900, 0x300, 0x380 };
        for (int i = 0; i < 4; i++) {
            uint32_t r[11];
            for (int k = 0; k < 11; k++)
                address_space_read(&address_space_memory, 0xFCFF7400u + planes[i] + 4 * k, MEMTXATTRS_UNSPECIFIED, &r[k], 4);
            fprintf(stderr, "plane %03x: upd %08x rd %08x flm2 %08x flm3 %08x flm5 %08x flm6 %08x ab1 %08x\n", planes[i],
                    r[0], r[1], r[3], r[4], r[6], r[7], r[8]);
        }
    }
    fprintf(stderr, "LCD: %d lit pixels -> %s\n", dump_lcd(out), out);
    return 0;
}
