// Static guest without libc: maps the given number of MiB writable without touching them, then forks. A fork has to
// copy the parent's writable memory, so the layer must refuse one it has no memory for (ENOMEM) instead of dying.
// Prints "forked" or "no-memory".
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

__asm__(".global _start\n_start: mov x0, sp\n b start\n");

static void put(const char *text) {
    long n = 0;
    while (text[n]) n++;
    sys6(64, 1, (long)text, n, 0, 0, 0);
}

__attribute__((used, noreturn)) static void start(long *stack) {
    long argc = stack[0];
    char **argv = (char **)(stack + 1);
    long mib = 0;
    for (const char *c = argc > 1 ? argv[1] : "0"; *c; c++) mib = mib * 10 + (*c - '0');
    // mmap(0, mib MiB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    if (mib && sys6(222, 0, mib << 20, 3, 0x22, -1, 0) < 0) sys6(94, 2, 0, 0, 0, 0, 0);
    long child = sys6(220, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
    if (child == 0) sys6(94, 0, 0, 0, 0, 0, 0);
    if (child > 0) sys6(260, child, 0, 0, 0, 0, 0);
    put(child > 0 ? "forked\n" : child == -12 ? "no-memory\n" : "other\n");
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
