// Static guest without libc: a SIGBUS handler that does not repair an unaligned exclusive load but resumes somewhere
// else, as FEX does when it passes such a fault on to the program. The layer must name that access; the code resumed
// at exits with 3.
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

static unsigned long words[4] __attribute__((aligned(16)));
static volatile unsigned long away;

static void handler(int sig, const int *info, char *ucontext) {
    (void)sig;
    (void)info;
    unsigned long *context = (unsigned long *)(ucontext + 176);  // fault address, x0..x30, sp, pc
    context[33] = away;
}

void _start(void) {
    // A page of its own, far from the fault: exit(3).
    unsigned *code = (unsigned *)sys6(222, 0, 4096, 7, 0x22, -1, 0);  // mmap rwx, private anonymous
    code[0] = 0xd2800060;  // mov x0, #3
    code[1] = 0xd2800bc8;  // mov x8, #94
    code[2] = 0xd4000001;  // svc #0
    away = (unsigned long)code;
    volatile struct { unsigned long handler, flags, restorer, mask; } action;
    action.handler = (unsigned long)handler;
    action.flags = 4;  // SA_SIGINFO
    action.restorer = action.mask = 0;
    sys6(134, 7, (long)&action, 0, 8, 0, 0);  // rt_sigaction SIGBUS
    unsigned long odd = (unsigned long)words + 9;  // across a 16-byte boundary
    __asm__ volatile("ldxr x12, [%0]\nclrex" : : "r"(odd) : "x12", "memory");
    sys6(94, 0, 0, 0, 0, 0, 0);  // the handler did not resume elsewhere
    for (;;) {}
}
