/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ic705-lite: the power-on of the radio as the panel does it, shared by main.c (native) and engine.c (wasm). */
#ifndef IC705_POWER_ON_H
#define IC705_POWER_ON_H
#ifndef PW_LOG
#define PW_LOG(...) fprintf(stderr, __VA_ARGS__)
#endif
/* The radio's power-up as the panel does it (host/panel/panel.py _power_on), paced on emulated time:
 * POWER key held 0..2 s; when the firmware's USB driver is up (0xE8010030 != 0) a USB host enumerates the device
 * through /machine/usb0's "host" property, opens the CI-V port and sends CI-V 18 01 until the radio answers FB. */
static const char *pw_steps[] = {
    "attach", "reset", "setup 80 06 0100 0000 0040", "in 0", "status", "setup 00 05 0007 0000 0000",
    "setup 80 06 0200 0000 00ff", "in 0", "in 0", "in 0", "status", "setup 00 09 0001 0000 0000", "=ctl 3",
    "setup 21 20 0000 0000 0007", "out 0 00c20100000008", "status", "=ctl 2", "setup 21 22 0003 0000 0000", "=ctl 2",
    "setup 21 20 0000 0002 0007", "out 0 00c20100000008", "status", "=ctl 2", "setup 21 22 0003 0002 0000", "=ctl 2",
    "=civ", NULL };
static int pw_i = -2, pw_tries, pw_result;    /* pw_result: 1 power-on confirmed, -1 no answer */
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
        PW_LOG("USB driver up at vt %.2f s\n", now * 1e-9);
        pw_i = 0;
    }
    const char *c = pw_steps[pw_i];
    if (!c) { pw_i = -3; return; }
    if (!strncmp(c, "=ctl", 4)) {
        if (!pw_wait_until) pw_wait_until = now + (int64_t)(atof(c + 5) * 1e9);
        st = shim_qom_get("/machine/usb0", "host");
        int done = st && strstr(st, "ctsq=0");
        if (!done && now < pw_wait_until) { g_free(st); pw_at = now + 20000000LL; return; }
        if (!done) PW_LOG("USB: control transfer open at vt %.2f s: %.120s\n", now * 1e-9, st ? st : "");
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
        if (st && strstr(st, "fbfd")) { PW_LOG("power on confirmed at vt %.2f s\n", now * 1e-9); pw_i = -3; pw_result = 1; }
        else if (++pw_tries >= 8) { PW_LOG("power on: no answer\n"); pw_i = -3; pw_result = -1; }
        g_free(st);
        pw_at = now + 100000000LL;
        return;
    }
    if (!shim_qom_set("/machine/usb0", "host", c, &err)) PW_LOG("usb0 host %s: %s\n", c, err);
    pw_i++;
    pw_at = now + 150000000LL;
}

#endif
