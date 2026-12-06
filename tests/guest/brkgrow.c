// Static guest without libc, position independent as most programs are: moves its break with brk(2) as glibc's
// malloc does. The break grows and the new memory is usable, it shrinks back, and it stops at a mapping made past it
// (FEX claims the page there). Prints one word per check.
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

static unsigned long brk(unsigned long to) { return (unsigned long)sys6(214, (long)to, 0, 0, 0, 0, 0); }

__attribute__((used, noreturn)) static void start(long *stack) {
    (void)stack;
    const unsigned long n = 8ul << 20;
    unsigned long base = brk(0);
    if (brk(base + n) != base + n) {
        put("stuck\n");
        sys6(93, 1, 0, 0, 0, 0, 0);
    }
    volatile char *heap = (volatile char *)base;
    for (unsigned long i = 0; i < n; i += 4096) heap[i] = 7;
    heap[n - 1] = 7;
    put(heap[0] == 7 && heap[n - 1] == 7 ? "grew" : "unusable");
    put(brk(base) == base ? " shrank" : " kept");
    // mmap(base + 64 KiB, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0)
    unsigned long claim = base + (64u << 10);
    put((unsigned long)sys6(222, (long)claim, 4096, 0, 0x100022, -1, 0) == claim ? " claimed" : " unclaimed");
    put(brk(base + (128u << 10)) == base ? " stopped" : " overran");
    put(brk(base + 4096) == base + 4096 ? " below\n" : " blocked\n");
    sys6(93, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
