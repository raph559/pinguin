// Static guest without libc: a function A calls a function B on the same page, and B is rewritten 40 times while
// both keep running, as FEX rewrites code next to code that runs. B reads the flags A set before calling it, so a
// check on B's entry must leave them alone. Exits 0 when every call returned what the code said at the time.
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
    code[0] = 0xa9bf7bfd;  // A: stp x29, x30, [sp, #-16]!
    code[1] = 0xeb00001f;  // cmp x0, x0 (Z set)
    code[2] = 0x9400003e;  // bl B (word 64)
    code[3] = 0xa8c17bfd;  // ldp x29, x30, [sp], #16
    code[4] = 0xd65f03c0;  // ret
    code[64] = 0x1a9f17e1;  // B: cset w1, eq
    code[65] = 0x52800000;  // mov w0, #0 (rewritten below)
    code[66] = 0x0b010000;  // add w0, w0, w1
    code[67] = 0xd65f03c0;  // ret
    sync_code(code);
    long (*a)(void) = (long (*)(void))code;
    long wrong = a() != 1;
    for (unsigned round = 1; round <= 40; round++) {
        code[65] = 0x52800000u | (round << 5);  // mov w0, #round
        code[200] = round;                       // and data on the same page
        sync_code(code + 65);
        wrong += a() != (long)round + 1;
        wrong += a() != (long)round + 1;
    }
    sys6(94, wrong ? 1 : 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
