// Static guest without libc: one thread spins without system calls while the main thread writes to address 0. The
// whole process must die with SIGSEGV; the spinning thread was never asked to leave, so it hung.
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

static volatile unsigned long spins;
static char stack[65536] __attribute__((aligned(16)));

static void spin(void) {
    for (;;) spins++;
}

// clone() a thread that runs fn; the child must not touch the parent's stack frame.
static long spawn(void *stack_top, void (*fn)(void)) {
    register long x0 __asm__("x0") = 0x50f00;  // VM|FS|FILES|SIGHAND|THREAD|SYSVSEM
    register void *x1 __asm__("x1") = stack_top;
    register long x2 __asm__("x2") = 0;
    register long x3 __asm__("x3") = 0;
    register long x4 __asm__("x4") = 0;
    register long x8 __asm__("x8") = 220;
    register void (*x9)(void) __asm__("x9") = fn;
    __asm__ volatile("svc #0\n"
                     "cbnz x0, 1f\n"
                     "blr x9\n"
                     "1:"
                     : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8), "r"(x9) : "memory", "x30");
    return x0;
}

void _start(void) {
    if (spawn(stack + sizeof(stack), spin) < 0) sys6(94, 2, 0, 0, 0, 0, 0);
    while (!spins) sys6(124, 0, 0, 0, 0, 0, 0);  // sched_yield until the other thread runs
    *(volatile int *)0 = 1;
    sys6(94, 3, 0, 0, 0, 0, 0);
    for (;;) {}
}
