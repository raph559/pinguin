// Static guest without libc: a reader blocked in open() of a FIFO returns once a writer has opened it, even when the
// writer wrote and closed before the reader looked again, as `echo hi > fifo` does on a fast machine. Each round, a
// thread opens the FIFO for reading; 100 ms later the main thread opens it for writing, writes "hi" and closes it at
// once, and the reader must have read "hi" within 3 s. Prints "fifoopen: 5 rounds" and exits 0, or exits 1 at the first
// round the reader missed.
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

enum { ROUNDS = 5, AT_FDCWD = -100 };
static const char path[] = "/fifoopen.fifo";
static volatile int got;  // 0 until the reader is done, then 1 for "hi" and -1 for anything else
static char stacks[ROUNDS][65536] __attribute__((aligned(16)));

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

static void say(const char *s) {
    long n = 0;
    while (s[n]) n++;
    sys6(64, 1, (long)s, n, 0, 0, 0);
}

static void quit(int code, const char *why) {
    say(why);
    sys6(94, code, 0, 0, 0, 0, 0);
    for (;;) {}
}

static void sleep_ms(long ms) {
    long ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    sys6(101, (long)ts, 0, 0, 0, 0, 0);
}

static void reader(long unused) {
    (void)unused;
    char buf[8];
    long fd = sys6(56, AT_FDCWD, (long)path, 0, 0, 0, 0);  // O_RDONLY: waits for a writer
    long n = fd < 0 ? fd : sys6(63, fd, (long)buf, sizeof(buf), 0, 0, 0);
    if (fd >= 0) sys6(57, fd, 0, 0, 0, 0, 0);
    __atomic_store_n(&got, n == 3 && buf[0] == 'h' && buf[1] == 'i' && buf[2] == '\n' ? 1 : -1, __ATOMIC_RELEASE);
}

void _start(void) {
    sys6(35, AT_FDCWD, (long)path, 0, 0, 0, 0);  // unlinkat
    if (sys6(33, AT_FDCWD, (long)path, 0010000 | 0600, 0, 0, 0) < 0) quit(2, "fifoopen: mknodat failed\n");
    for (int round = 0; round < ROUNDS; round++) {
        got = 0;
        if (spawn(stacks[round] + sizeof(stacks[round]), reader, 0) < 0) quit(2, "fifoopen: clone failed\n");
        sleep_ms(100);  // the reader waits in open by now
        long fd = sys6(56, AT_FDCWD, (long)path, 1, 0, 0, 0);  // O_WRONLY
        if (fd < 0) quit(2, "fifoopen: open for writing failed\n");
        sys6(64, fd, (long)"hi\n", 3, 0, 0, 0);
        sys6(57, fd, 0, 0, 0, 0, 0);
        for (int wait = 0; wait < 300 && !__atomic_load_n(&got, __ATOMIC_ACQUIRE); wait++) sleep_ms(10);
        int result = __atomic_load_n(&got, __ATOMIC_ACQUIRE);
        if (result < 0) quit(1, "fifoopen: the reader read something else\n");
        if (!result) quit(1, "fifoopen: the reader missed the writer\n");
    }
    quit(0, "fifoopen: 5 rounds\n");
}
