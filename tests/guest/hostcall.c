// Static guest without libc: calls the test host functions `pinguin-linux --test-hostcalls` registers and prints
// "HOSTCALL ok" when every result matches the same computation done here.
#include <stdint.h>

__asm__(".text\n"
        ".global hc_mixed\nhc_mixed: mov x16, #0\n mov x8, #0x4d44\n svc #0\n ret\n"
        ".global hc_halve\nhc_halve: mov x16, #1\n mov x8, #0x4d44\n svc #0\n ret\n"
        ".global hc_missing\nhc_missing: mov x16, #99\n mov x8, #0x4d44\n svc #0\n ret\n");

double hc_mixed(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f, int64_t g, int8_t h, int16_t i,
                float j, double k);
float hc_halve(float x);
long hc_missing(void);

static double mixed(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f, int64_t g, int8_t h, int16_t i,
                    float j, double k) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + (double)f * 6 + (double)g * 7 + h * 8 + i * 9 + j * 10 + k * 11;
}

static long sys3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

void _start(void) {
    volatile int8_t a = -100, h = 0x7f;
    volatile int16_t c = -32768, i = -28672;
    volatile float j = 1.5f, x = 7.0f;
    double want = mixed(a, 200, c, 65535, -10, 4000000000u, -16, h, i, j, -2.25);
    double got = hc_mixed(a, 200, c, 65535, -10, 4000000000u, -16, h, i, j, -2.25);
    int ok = got == want && hc_halve(x) == 3.5f && hc_missing() == -38;
    static const char good[] = "HOSTCALL ok\n", bad[] = "HOSTCALL bad\n";
    sys3(64, 1, (long)(ok ? good : bad), ok ? 12 : 13);
    sys3(94, ok ? 0 : 1, 0, 0);
    for (;;) {}
}
