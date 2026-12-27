/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * WebAssembly front end of the IC-705 lite machine (wasm32-wasi reactor), grown from the TH-D7x engine's.
 * The worker (web/engine/worker.js) copies the flash image and the settings in, runs slices of virtual time,
 * reads back the LCD and the settings EEPROM. No files, no sockets: everything goes through these exports.
 *
 * Settings = the four 64 KiB blocks of the 2 Mbit settings EEPROM (RIIC0, I2C 0x50..0x53), 256 KiB in a row.
 */
#include "../shim/qemu-shim-hw.h"
#include "../core/armv7.h"

#define X(name) __attribute__((export_name(#name))) name

static char logbuf[4096];
static int loglen;
#define PW_LOG(...) (loglen += snprintf(logbuf + loglen, loglen < (int)sizeof(logbuf) ? sizeof(logbuf) - loglen : 0, __VA_ARGS__), \
                     loglen = loglen >= (int)sizeof(logbuf) ? (int)sizeof(logbuf) - 1 : loglen)
#include "power_on.h"

extern const void *shim_kernel_blob;
extern size_t shim_kernel_len;
extern const char *shim_kernel_filename;
uint8_t *shim_at24c_mem(int n, uint8_t *address, uint32_t *size, bool *changed);

#define EE_BLK 0x10000
static ArmCpu *cpu;
static int64_t idle_ns;
static char strbuf[4096];
static uint8_t *ee[4];
static int ee_idx[4];

static void serial_out(void *opaque, const uint8_t *buf, int len) { (void)opaque; (void)buf; (void)len; }

void *X(e_alloc)(uint32_t n) { return g_malloc0(n); }
char *X(e_str)(void) { return strbuf; }
uint32_t X(e_strmax)(void) { return sizeof(strbuf); }

/* the engine's log since the last call (power-on steps), NUL-terminated */
char *X(e_log)(void) { static char out[sizeof(logbuf)]; memcpy(out, logbuf, loglen); out[loglen] = 0; loglen = 0; return out; }

/*
 * image: the 64 MiB flash image (importer), size its length; settings: 256 KiB (or NULL = a factory radio, blank).
 * power: 1 = power the radio on as the panel does (POWER key, USB enumeration, CI-V 18 01). Returns 0 ok.
 */
int X(e_load)(uint8_t *image, uint32_t size, uint8_t *settings, uint32_t settings_len, int power)
{
    if (cpu) return -1;
    shim_kernel_blob = image;
    shim_kernel_len = size;
    shim_kernel_filename = "blob:";
    for (int i = 0; i < 4; i++) shim_serial[i] = shim_chardev_host("serial", serial_out, NULL);
    if (!shim_machine_create("rz-a1h")) return -2;
    cpu = shim_cpu->core;
    int found = 0;
    for (int n = 0; n < 16 && found < 4; n++) {
        uint8_t a; uint32_t sz;
        uint8_t *m = shim_at24c_mem(n, &a, &sz, NULL);
        if (!m) break;
        if (sz == EE_BLK && a >= 0x50 && a <= 0x53 && !ee[a - 0x50]) { ee[a - 0x50] = m; ee_idx[a - 0x50] = n; found++; }
    }
    if (found != 4) return -3;
    g_free(image);                       /* the machine keeps its own copy (ROM for resets, flash) */
    shim_kernel_blob = NULL;
    if (settings && settings_len == 4 * EE_BLK)
        for (int b = 0; b < 4; b++) memcpy(ee[b], settings + b * EE_BLK, EE_BLK);
    if (power) { char *err = NULL; shim_qom_set("/machine/gpio", "pin", "3.9=1", &err); }
    else pw_i = -3;
    return 0;
}

void X(e_set_rtc)(double unix_seconds) { shim_rtc_base = (time_t)unix_seconds - shim_virtual_ns / 1000000000LL; }
void X(e_set_ns_per_insn)(int ns) { if (ns > 0) shim_ns_per_insn = ns; }

/* run `us` microseconds of virtual time; returns the number of instructions executed */
double X(e_run)(double us)
{
    int64_t end = shim_virtual_ns + (int64_t)(us * 1000);
    uint64_t i0;
    if (!cpu) return 0;
    i0 = cpu->insns;
    while (shim_virtual_ns < end) {
        int64_t dl = MIN(shim_next_deadline(), end);
        if (pw_i != -3 && pw_at > shim_virtual_ns && pw_at < dl) dl = pw_at;
        int64_t budget = (dl - shim_virtual_ns) / shim_ns_per_insn;
        if (budget < 1) budget = 1;
        if (budget > 200000) budget = 200000;
        shim_insn_base = cpu->insns;
        uint64_t n = arm_run(cpu, budget);
        shim_virtual_ns += n * shim_ns_per_insn;
        shim_insn_base = cpu->insns;
        if (cpu->halted && (int64_t)n < budget && dl > shim_virtual_ns) {
            idle_ns += dl - shim_virtual_ns;
            shim_virtual_ns = dl;
        }
        shim_poll();
        shim_run_timers();
        power_on_step();
        if (shim_reset_requested == 1) shim_system_reset();
        else if (shim_reset_requested == 2) break;
    }
    return (double)(cpu->insns - i0);
}

double X(e_virtual_us)(void) { return shim_virtual_ns / 1000.0; }
double X(e_idle_us)(void) { return idle_ns / 1000.0; }
double X(e_insns)(void) { return cpu ? (double)cpu->insns : 0; }
/* 0 powering on, 1 the radio answered CI-V 18 01, -1 it did not */
int X(e_power_state)(void) { return pw_result; }

/* qom-set: strbuf holds "PATH\0PROP\0VALUE\0"; returns 0 ok, else the error text is in strbuf */
int X(e_qom_set)(void)
{
    const char *path = strbuf, *prop = path + strlen(path) + 1, *val = prop + strlen(prop) + 1;
    char *err = NULL;
    if (shim_qom_set(path, prop, val, &err)) return 0;
    snprintf(strbuf, sizeof(strbuf), "%s", err ? err : "failed");
    g_free(err);
    return -1;
}
/* qom-get: strbuf holds "PATH\0PROP\0"; the value comes back in strbuf (returns 0), -1 = none */
int X(e_qom_get)(void)
{
    const char *path = strbuf, *prop = path + strlen(path) + 1;
    char *v = shim_qom_get(path, prop);
    if (!v) return -1;
    snprintf(strbuf, sizeof(strbuf), "%s", v);
    g_free(v);
    return 0;
}

/* LCD: refresh the surface, return its pixels (0x00RRGGBB words) */
uint32_t *X(e_lcd)(void)
{
    QemuConsole *c = shim_console;
    if (!c) return NULL;
    if (c->ops && c->ops->gfx_update) c->ops->gfx_update(c->opaque);
    return (uint32_t *)c->surface.data;
}
int X(e_lcd_w)(void) { return shim_console ? shim_console->surface.width : 0; }
int X(e_lcd_h)(void) { return shim_console ? shim_console->surface.height : 0; }

/* settings: copies the four blocks into a 256 KiB buffer (e_settings_buf) and returns it */
static uint8_t *sbuf;
uint8_t *X(e_settings)(void)
{
    if (!ee[0]) return NULL;
    if (!sbuf) sbuf = g_malloc(4 * EE_BLK);
    for (int b = 0; b < 4; b++) memcpy(sbuf + b * EE_BLK, ee[b], EE_BLK);
    return sbuf;
}
uint32_t X(e_settings_len)(void) { return 4 * EE_BLK; }
/* 1 if the firmware wrote the settings since the last call */
int X(e_settings_dirty)(void)
{
    int d = 0;
    for (int b = 0; b < 4; b++) { bool ch = false; if (ee[b]) shim_at24c_mem(ee_idx[b], NULL, NULL, &ch); d |= ch; }
    return d;
}
