// Static guest without libc: writes a function, runs it, rewrites it in place, runs it again, and exits
// with the sum of both results (1 + 2).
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

static void sync_code(volatile unsigned *p) {
    __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" : : "r"(p) : "memory");
}

void _start(void) {
    // mmap(NULL, 65536, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
    volatile unsigned *code = (volatile unsigned *)sys6(222, 0, 65536, 7, 0x22, -1, 0);
    code[0] = 0x52800020;  // mov w0, #1
    code[1] = 0xd65f03c0;  // ret
    sync_code(code);
    long first = ((long (*)(void))code)();
    code[0] = 0x52800040;  // mov w0, #2
    sync_code(code);
    long second = ((long (*)(void))code)();
    sys6(94, first + second, 0, 0, 0, 0, 0);
    for (;;) {}
}
