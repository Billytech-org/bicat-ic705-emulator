/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CPU test program: runs on qemu-system-arm -M virt -cpu cortex-a9 and on our interpreter; prints the results. */
#include <stdint.h>

void semi_write0(const char *s);
void arm_asm_tests(uint32_t *out);
void thumb_asm_tests(uint32_t *out);

static uint32_t out[512];
static unsigned n;

static void put(uint32_t v) { out[n++] = v; }

__attribute__((noinline)) static float fpoly(float x) { return ((x * 1.5f - 2.25f) * x + 0.125f) / (x + 3.0f); }
__attribute__((noinline)) static double dpoly(double x) { return ((x * 1.5 - 2.25) * x + 0.125) / (x + 3.0); }

static uint32_t f2u(float f) { union { float f; uint32_t u; } x = { .f = f }; return x.u; }
static uint64_t d2u(double f) { union { double f; uint64_t u; } x = { .f = f }; return x.u; }

__attribute__((target("thumb"), noinline)) static uint32_t thumb_c(uint32_t a, uint32_t b)
{
    uint32_t r = 0, i;
    for (i = 0; i < 37; i++) {
        r = (r << 3) ^ (r >> 7) ^ (a * i) ^ (b >> (i & 15));
        if (r & 0x100) r += 0x1234567; else r -= b;
        r = r / 3u + (uint32_t)((int32_t)r >> 5);
    }
    return r;
}

__attribute__((target("thumb"), noinline)) static float thumb_f(float x)
{
    float s = 0;
    int i;
    for (i = 1; i < 20; i++) s += x / (float)i - (float)(i & 3) * 0.5f;
    return s;
}

static void vfp_tests(void)
{
    volatile float xf = 1.75f;
    volatile double xd = -2.625;
    float f;
    double d;
    int32_t i;
    put(f2u(fpoly(xf)));
    d = dpoly(xd);
    put((uint32_t)d2u(d)); put((uint32_t)(d2u(d) >> 32));
    put(f2u((float)xd));
    d = (double)xf * 1e10;
    put((uint32_t)d2u(d)); put((uint32_t)(d2u(d) >> 32));
    i = (int32_t)(xd * 1000.7); put((uint32_t)i);
    put((uint32_t)(uint32_t)(xf * 3e9f));
    put(f2u((float)(int32_t)-123456789));
    put(f2u((float)(uint32_t)4000000001u));
    f = __builtin_sqrtf(xf); put(f2u(f));
    d = __builtin_sqrt(-xd); put((uint32_t)d2u(d)); put((uint32_t)(d2u(d) >> 32));
    put(f2u(__builtin_fabsf(-xf)));
    put(xf < 2.0f); put(xd > 0.0); put(xf == 1.75f);
    put(f2u(xf * xf - 3.0625f));
    put(f2u(thumb_f(xf)));
    put(f2u(0.1f)); put(f2u(-31.0f));
}

static void hex(char *p, uint32_t v)
{
    int k;
    for (k = 7; k >= 0; k--) { p[k] = "0123456789abcdef"[v & 15]; v >>= 4; }
}

int main(void)
{
    char line[16];
    unsigned i;
    put(0xc0ffee00);
    arm_asm_tests(out + n); n += 40;
    put(0xc0ffee01);
    thumb_asm_tests(out + n); n += 60;
    put(0xc0ffee02);
    put(thumb_c(0x12345678, 0x9abcdef1));
    vfp_tests();
    put(0xc0ffee03);
    for (i = 0; i < n; i++) {
        hex(line, out[i]);
        line[8] = '\n'; line[9] = 0;
        semi_write0(line);
    }
    return 0;
}
