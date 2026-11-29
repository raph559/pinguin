// Static guest without libc: a function calls another on a page of its own, twice, so that their translations are
// joined; then that page loses all access and the next call must end with SIGSEGV, not run the old translation.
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

enum { PAGE = 65536 };

void _start(void) {
    // mmap(NULL, 2 * PAGE, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
    volatile unsigned *caller = (volatile unsigned *)sys6(222, 0, 2 * PAGE, 7, 0x22, -1, 0);
    volatile unsigned *callee = caller + PAGE / 4;
    caller[0] = 0xa9bf7bfd;                          // stp x29, x30, [sp, #-16]!
    caller[1] = 0x94000000u | ((PAGE - 4) / 4);      // bl callee
    caller[2] = 0xa8c17bfd;                          // ldp x29, x30, [sp], #16
    caller[3] = 0xd65f03c0;                          // ret
    callee[0] = 0x528000e0;                          // mov w0, #7
    callee[1] = 0xd65f03c0;                          // ret
    sync_code(caller);
    sync_code(callee);
    long (*call)(void) = (long (*)(void))caller;
    if (call() != 7 || call() != 7) sys6(94, 1, 0, 0, 0, 0, 0);
    sys6(226, (long)callee, PAGE, 0 /* PROT_NONE */, 0, 0, 0);
    call();
    sys6(94, 0, 0, 0, 0, 0, 0);  // only reached if the old translation still ran
    for (;;) {}
}
