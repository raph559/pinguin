// Static guest without libc: after half a second, maps /dev/shm/pinguin-futex-test, stores 1 in its first word and
// FUTEX_WAKEs it (shared, not private), for the shared-futex test.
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

void _start(void) {
    long pause[2] = {0, 500000000};
    sys6(101, (long)pause, 0, 0, 0, 0, 0);  // nanosleep
    int fd = (int)sys6(56, -100, (long)"/dev/shm/pinguin-futex-test", 2, 0, 0, 0);  // openat O_RDWR
    volatile unsigned *word = (volatile unsigned *)sys6(222, 0, 4096, 3, 1, fd, 0);  // mmap shared
    *word = 1;
    sys6(98, (long)word, 1, 1, 0, 0, 0);  // FUTEX_WAKE
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
