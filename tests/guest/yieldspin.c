// Static guest without libc: spins on sched_yield for 300 ms, as a thread does that waits for another without blocking
// (Tomb Raider's main thread yielded 400 000 times a second), and prints how many times it yielded and how much of a
// core that took: "yieldspin: N yields in W ms, C ms of a core". A yield that keeps the core while nothing else waits
// for it costs the whole 300 ms.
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

static void number(unsigned long v) {
    char b[24];
    int n = 23;
    b[n] = 0;
    do b[--n] = (char)('0' + v % 10), v /= 10; while (v);
    put(b + n);
}

static long now(int clock) {
    struct { long s, ns; } t = {0, 0};
    sys6(113, clock, (long)&t, 0, 0, 0, 0);  // clock_gettime
    return t.s * 1000000000L + t.ns;
}

__attribute__((used, noreturn)) static void start(long *stack) {
    (void)stack;
    long wall = now(1 /* CLOCK_MONOTONIC */), cpu = now(3 /* CLOCK_THREAD_CPUTIME_ID */);
    unsigned long yields = 0;
    while (now(1) - wall < 300000000L) {
        sys6(124, 0, 0, 0, 0, 0, 0);  // sched_yield
        yields++;
    }
    wall = now(1) - wall;
    cpu = now(3) - cpu;
    put("yieldspin: ");
    number(yields);
    put(" yields in ");
    number((unsigned long)(wall / 1000000));
    put(" ms, ");
    number((unsigned long)(cpu / 1000000));
    put(" ms of a core\n");
    sys6(94, 0, 0, 0, 0, 0, 0);  // exit_group
    for (;;) {}
}
