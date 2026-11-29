// Static guest without libc: what one write into a page that holds translated code costs (the fault, discarding the
// page's translations, translating again), measured against the same call with the write elsewhere. FEX causes this
// all the time while it translates a game.
static long sys6(long nr, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

static long now_ns(void) {
    long time[2];
    sys6(113, 1 /* CLOCK_MONOTONIC */, (long)time, 0, 0, 0, 0);
    return time[0] * 1000000000 + time[1];
}

static char *number(char *at, long value) {
    char digits[24];
    int n = 0;
    do digits[n++] = (char)('0' + value % 10);
    while ((value /= 10) > 0);
    while (n) *at++ = digits[--n];
    return at;
}

static char *words(char *at, const char *text) {
    while (*text) *at++ = *text++;
    return at;
}

enum { TIMES = 2000 };

// Writes TIMES times at `target` and calls the code each time; returns the nanoseconds each round took.
static long rounds(long (*code)(void), volatile unsigned *target) {
    long began = now_ns();
    for (int i = 0; i < TIMES; i++) {
        *target = (unsigned)i;
        code();
    }
    return (now_ns() - began) / TIMES;
}

void _start(void) {
    // mmap(NULL, 131072, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
    volatile unsigned *code = (volatile unsigned *)sys6(222, 0, 131072, 7, 0x22, -1, 0);
    code[0] = 0x52800020;  // mov w0, #1
    code[1] = 0xd65f03c0;  // ret
    __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" : : "r"(code) : "memory");
    long (*function)(void) = (long (*)(void))code;
    function();
    // 32 KiB on, another host page whatever its size; 8 bytes on, the page of the code itself.
    long elsewhere = rounds(function, code + 8192);
    long same_page = rounds(function, code + 2);
    char line[160], *at = words(line, "churncost: writing into a page that holds code costs ");
    at = number(at, (same_page - elsewhere) / 1000);
    at = words(at, " us a time (");
    at = number(at, same_page);
    at = words(at, " ns against ");
    at = number(at, elsewhere);
    at = words(at, " ns elsewhere)\n");
    sys6(64, 1, (long)line, at - line, 0, 0, 0);
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
