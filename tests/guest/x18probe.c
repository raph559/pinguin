// Static guest without libc: keeps a value in x18 through a long syscall-free loop and reports whether the
// host preserved it ("X18 preserved", exit 0) or not ("X18 clobbered", exit 1). Meaningful in raw x18 mode.
static long sys3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

void _start(void) {
    long seen;
    __asm__ volatile(
        "movz x18, #0x1234\n"
        "movz x9, #0x6000, lsl #16\n"  // about 1.6e9 iterations
        "1: subs x9, x9, #1\n"
        "b.ne 1b\n"
        "mov %0, x18\n"
        : "=r"(seen) : : "x9", "x18", "cc");
    int ok = seen == 0x1234;
    static const char good[] = "X18 preserved\n", bad[] = "X18 clobbered\n";
    sys3(64, 1, (long)(ok ? good : bad), 14);
    sys3(94, ok ? 0 : 1, 0, 0);
    for (;;) {}
}
