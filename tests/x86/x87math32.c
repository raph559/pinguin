// Exercise the i386 x87 conversions, multiplies and adds that run through
// FEX's software extended-precision helpers. Compare the same work with SSE.
// The cancellation check catches a silent switch to double precision.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static unsigned now_us(void) {
    unsigned t[2];
    if (call(265, 1, (int)t, 0)) return 0;  // clock_gettime(CLOCK_MONOTONIC)
    return t[0] * 1000000u + t[1] / 1000u;
}

static void number(unsigned x) {
    char buf[10];
    int n = sizeof(buf);
    do { buf[--n] = '0' + x % 10; } while ((x /= 10));
    call(4, 1, (int)(buf + n), sizeof(buf) - n);
}

#define SAY(s) call(4, 1, (int)(s), sizeof(s) - 1)

__attribute__((noinline)) static float loop(int sse, unsigned n) {
    float x = 1.0f, factor = -1.0f, add = 0.25f;
    if (sse) {
        while (n--)
            __asm__ volatile("movss %0, %%xmm0; mulss %1, %%xmm0; addss %2, %%xmm0; movss %%xmm0, %0"
                             : "+m"(x) : "m"(factor), "m"(add) : "xmm0");
    } else {
        while (n--)
            __asm__ volatile("flds %0; fmuls %1; fadds %2; fstps %0" : "+m"(x) : "m"(factor), "m"(add) : "st");
    }
    return x;
}

__attribute__((force_align_arg_pointer)) void _start(void) {
    double large = 0x1p53, remainder;
    __asm__ volatile("fldl %1; fld1; faddp; fsubl %1; fstpl %0" : "=m"(remainder) : "m"(large) : "st");
    int ok = 1;
    unsigned us[2];
    for (int i = 0; i < 2; i++) {
        if (loop(i, 128) != 1.0f) ok = 0;
        unsigned begin = now_us();
        if (loop(i, 65535) != -0.75f) ok = 0;
        us[i] = now_us() - begin;
    }
    SAY("x87math32: 65535 iterations, x87 us ");
    number(us[0]);
    SAY(", SSE us ");
    number(us[1]);
    if (remainder == 1) SAY(", extended precision\n");
    else if (remainder == 0) SAY(", reduced precision\n");
    else ok = 0;
    if (ok) SAY("x87math32: ok\n");
    call(1, !ok, 0, 0);
    for (;;) {}
}
