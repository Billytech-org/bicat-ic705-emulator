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

static void undef_log(ArmCpu *c, uint32_t insn, uint32_t pc)
{
    static int n;
    if (n++ < 20) fprintf(stderr, "UND %08x at %08x (cpsr %08x)\n", insn, pc, c->cpsr);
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
    shim_ns_per_insn = ns_per_insn;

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
        int64_t lim = MIN(dl, end);
        int64_t budget = (lim - shim_virtual_ns) / ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        shim_insn_base = cpu->insns;
        uint64_t n = arm_run(cpu, budget);
        shim_virtual_ns += n * ns_per_insn;
        shim_insn_base = cpu->insns;
        if (cpu->halted && (int64_t)n < budget) {
            int64_t to = MIN(dl, end);
            if (to > shim_virtual_ns) { idle_ns += to - shim_virtual_ns; shim_virtual_ns = to; }
        }
        shim_poll();
        shim_run_timers();
        if (shim_virtual_ns * 1e-9 >= next_report) {
            fprintf(stderr, "vt %.1f s, %llu insns, pc %08x, wall %.1f s\n", shim_virtual_ns * 1e-9,
                    (unsigned long long)cpu->insns, cpu->r[15], wall() - t0);
            next_report += 1.0;
        }
        if (shim_reset_requested == 1) { fprintf(stderr, "system reset at %.3f s\n", shim_virtual_ns * 1e-9); shim_system_reset(); }
        else if (shim_reset_requested == 2) break;
    }
    double w = wall() - t0;
    fprintf(stderr, "virtual %.3f s (idle %.3f s) in %.3f s wall = %.2fx real time; %llu insns, %.1f MIPS; pc %08x\n",
            shim_virtual_ns * 1e-9, idle_ns * 1e-9, w, shim_virtual_ns * 1e-9 / w,
            (unsigned long long)cpu->insns, cpu->insns / w / 1e6, cpu->r[15]);
    fprintf(stderr, "LCD: %d lit pixels -> %s\n", dump_lcd(out), out);
    return 0;
}
