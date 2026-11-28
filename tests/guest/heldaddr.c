// Static guest without libc: maps a page, starts itself again as a child, and the child asks for that same page with
// MAP_FIXED_NOREPLACE. Every guest process shares the host's address space, so the parent's page is in the way: the
// child must be told it is taken (EEXIST), as FEX sizes the address space that way. An address past the address
// space stays ENOMEM. Prints the two results.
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

static void result(unsigned long at) {
    // mmap(at, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0)
    long r = sys6(222, (long)at, 4096, 3, 0x100022, -1, 0);
    put((unsigned long)r == at ? "mapped" : r == -17 ? "taken" : r == -12 ? "no-memory" : "other");
}

__attribute__((used, noreturn)) static void start(long *stack) {
    long argc = stack[0];
    char **argv = (char **)(stack + 1);
    if (argc > 1) {
        unsigned long at = 0;
        for (const char *c = argv[1]; *c; c++) at = at * 16 + (unsigned long)(*c <= '9' ? *c - '0' : *c - 'a' + 10);
        result(at);
        put(" ");
        result(1ul << 62);
        put("\n");
        sys6(94, 0, 0, 0, 0, 0, 0);
    }
    unsigned long held = (unsigned long)sys6(222, 0, 4096, 3, 0x22, -1, 0);
    char hex[20];
    int n = sizeof(hex) - 1;
    hex[n] = 0;
    for (unsigned long v = held; v; v >>= 4) hex[--n] = "0123456789abcdef"[v & 15];
    long child = sys6(220, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
    if (child == 0) {
        char *args[3] = {argv[0], hex + n, 0};
        char *env[1] = {0};
        sys6(221, (long)argv[0], (long)args, (long)env, 0, 0, 0);
        sys6(94, 3, 0, 0, 0, 0, 0);
    }
    int status = 0;
    sys6(260, child, (long)&status, 0, 0, 0, 0);
    sys6(94, child > 0 && status == 0 ? 0 : 2, 0, 0, 0, 0, 0);
    for (;;) {}
}
