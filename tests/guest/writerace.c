// Static guest without libc: threads keep writing into a page that holds code the main thread keeps running, so
// writes fault on the translated (write-protected) page while others do. Chromium's JavaScript engine writes code
// from several threads. Exits 0; a write that faults after another thread unprotected the page must not crash.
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

enum { THREADS = 4, ROUNDS = 3000 };
static volatile unsigned long *data;
static volatile int stop;
static char stacks[THREADS][65536] __attribute__((aligned(16)));

static void worker(long i) {
    while (!stop) data[i * 8]++;
}

// clone() a thread that runs fn(arg) and exits; the child must not touch the parent's stack frame.
static long spawn(void *stack_top, void (*fn)(long), long arg) {
    register long x0 __asm__("x0") = 0x50f00;  // VM|FS|FILES|SIGHAND|THREAD|SYSVSEM
    register void *x1 __asm__("x1") = stack_top;
    register long x2 __asm__("x2") = 0;
    register long x3 __asm__("x3") = 0;
    register long x4 __asm__("x4") = 0;
    register long x8 __asm__("x8") = 220;
    register void (*x9)(long) __asm__("x9") = fn;
    register long x10 __asm__("x10") = arg;
    __asm__ volatile("svc #0\n"
                     "cbnz x0, 1f\n"
                     "mov x0, x10\n"
                     "blr x9\n"
                     "mov x8, #93\n"
                     "svc #0\n"
                     "1:"
                     : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8), "r"(x9), "r"(x10) : "memory", "x30");
    return x0;
}

void _start(void) {
    // mmap(NULL, 65536, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
    volatile unsigned *code = (volatile unsigned *)sys6(222, 0, 65536, 7, 0x22, -1, 0);
    code[0] = 0xd65f03c0;  // ret
    __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" : : "r"(code) : "memory");
    data = (volatile unsigned long *)((char *)code + 2048);
    for (long i = 0; i < THREADS; i++)
        if (spawn(stacks[i] + sizeof(stacks[i]), worker, i) < 0) sys6(94, 2, 0, 0, 0, 0, 0);
    for (int round = 0; round < ROUNDS; round++) {
        ((void (*)(void))code)();  // translated again after a write retired it, protecting the page again
        sys6(124, 0, 0, 0, 0, 0, 0);  // sched_yield
    }
    stop = 1;
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
