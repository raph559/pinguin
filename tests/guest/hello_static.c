// Static guest without libc: writes "hello\n" and exits with status 7.
static long sys3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

void _start(void) {
    static const char msg[] = "hello\n";
    sys3(64, 1, (long)msg, 6);
    sys3(94, 7, 0, 0);
    for (;;) {}
}
