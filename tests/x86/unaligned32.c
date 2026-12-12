// Locked read-modify-writes and plain accesses that straddle a 16-byte boundary, a 64-byte line and a page, as x86
// allows and arm64 atomics do not: FEX repairs each such fault. On the main thread, a second thread and a fork child
// that has not exec'd and runs after its parent's reply. The exit status names the first wrong result.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void say(const char *s) {
    int n = 0;
    while (s[n]) n++;
    call(4, 1, (int)s, n);
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

static unsigned xadd32(volatile unsigned *p, unsigned v) {
    __asm__ volatile("lock xaddl %0, %1" : "+r"(v), "+m"(*p) : : "memory");
    return v;
}

static unsigned short xadd16(volatile unsigned short *p, unsigned short v) {
    __asm__ volatile("lock xaddw %0, %1" : "+r"(v), "+m"(*p) : : "memory");
    return v;
}

static unsigned cmpxchg32(volatile unsigned *p, unsigned expected, unsigned value) {
    __asm__ volatile("lock cmpxchgl %2, %1" : "+a"(expected), "+m"(*p) : "r"(value) : "memory");
    return expected;
}

static unsigned xchg32(volatile unsigned *p, unsigned v) {
    __asm__ volatile("xchgl %0, %1" : "+r"(v), "+m"(*p) : : "memory");
    return v;
}

static void or32(volatile unsigned *p, unsigned v) { __asm__ volatile("lock orl %1, %0" : "+m"(*p) : "r"(v) : "memory"); }
static void inc32(volatile unsigned *p) { __asm__ volatile("lock incl %0" : "+m"(*p) : : "memory"); }

static unsigned long long cmpxchg64(volatile unsigned long long *p, unsigned long long expected, unsigned long long value) {
    unsigned lo = (unsigned)expected, hi = (unsigned)(expected >> 32);
    __asm__ volatile("lock cmpxchg8b %2"
                     : "+a"(lo), "+d"(hi), "+m"(*p)
                     : "b"((unsigned)value), "c"((unsigned)(value >> 32))
                     : "memory");
    return ((unsigned long long)hi << 32) | lo;
}

static unsigned long long movq(volatile unsigned long long *from, volatile unsigned long long *to) {
    __asm__ volatile("movq %1, %%xmm0\n\tmovq %%xmm0, %0" : "=m"(*to) : "m"(*from) : "xmm0", "memory");
    return *to;
}

// Each offset straddles: 16 bytes (13, 15 and 9 for 8 bytes), a 64-byte line (62), a 4 KiB page and a 16 KiB page.
static int check(volatile unsigned char *base, unsigned seed) {
    static const int at32[] = {13, 14, 62, 4094, 16382};
    for (unsigned i = 0; i < sizeof(at32) / sizeof(at32[0]); i++) {
        volatile unsigned *p = (volatile unsigned *)(base + at32[i]);
        int fail = 10 * (int)(i + 1);
        *p = seed;
        if (*p != seed) return fail + 1;
        if (xadd32(p, 5) != seed || *p != seed + 5) return fail + 2;
        if (cmpxchg32(p, seed + 5, seed + 9) != seed + 5 || *p != seed + 9) return fail + 3;
        if (cmpxchg32(p, 1, 2) != seed + 9 || *p != seed + 9) return fail + 4;
        if (xchg32(p, seed) != seed + 9 || *p != seed) return fail + 5;
        or32(p, 0x80000000u);
        inc32(p);
        if (*p != ((seed | 0x80000000u) + 1)) return fail + 6;
    }
    volatile unsigned short *h = (volatile unsigned short *)(base + 15);
    *h = (unsigned short)seed;
    if (xadd16(h, 3) != (unsigned short)seed || *h != (unsigned short)(seed + 3)) return 71;
    volatile unsigned long long *q = (volatile unsigned long long *)(base + 9), *r = (volatile unsigned long long *)(base + 16380);
    unsigned long long v = ((unsigned long long)seed << 32) | 0x01020304u;
    *q = v;
    if (cmpxchg64(q, v, v + 1) != v || *q != v + 1) return 72;
    if (cmpxchg64(q, 0, 5) != v + 1 || *q != v + 1) return 73;
    if (movq(q, r) != v + 1 || *r != v + 1) return 74;
    return 0;
}

static volatile int thread_result = -1;
static char thread_stack[65536] __attribute__((aligned(16)));
static volatile unsigned char *thread_area;

static void thread_main(void) {
    thread_result = check(thread_area, 0x2468aceu);
}

// clone(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM): the thread runs
// thread_main on its own stack and exits.
static int spawn(void (*fn)(void), char *stack_top) {
    int r;
    __asm__ volatile("int $0x80\n\t"
                     "test %%eax, %%eax\n\t"
                     "jnz 1f\n\t"
                     "call *%%esi\n\t"
                     "movl $1, %%eax\n\t"
                     "xorl %%ebx, %%ebx\n\t"
                     "int $0x80\n"
                     "1:"
                     : "=a"(r)
                     : "a"(120), "b"(0x50f00), "c"(stack_top), "d"(0), "S"(fn), "D"(0)
                     : "memory");
    return r;
}

static volatile unsigned char *map(int size, int flags) {
    int args[] = {0, size, 3, flags, -1, 0};
    int r = call(90, (int)args, 0, 0);
    if ((unsigned)r >= (unsigned)-4095) done(2);
    return (volatile unsigned char *)r;
}

void _start(void) {
    volatile unsigned char *own = map(65536, 0x22);
    // A SysV segment for the memory both sides share (shmget, shmat, then IPC_RMID).
    int id = call(395, 0, 65536, 01600);
    unsigned shared_at = id < 0 ? -1u : (unsigned)call(397, id, 0, 0);
    if (shared_at >= -4095u || call(396, id, 0, 0)) done(12);
    volatile unsigned char *shared = (volatile unsigned char *)shared_at;
    int status = check(own, 0x13579bdu);
    if (status) done(status);
    say("unaligned32: main ok\n");

    thread_area = map(65536, 0x22);
    if (spawn(thread_main, thread_stack + sizeof(thread_stack)) <= 0) done(3);
    for (int i = 0; i < 100000 && thread_result < 0; i++) call(158, 0, 0, 0);
    if (thread_result) done(thread_result < 0 ? 4 : 100 + thread_result);
    say("unaligned32: thread ok\n");

    int fds[2];
    if (call(42, (int)fds, 0, 0)) done(5);
    int pid = call(2, 0, 0, 0);
    if (pid < 0) done(6);
    if (!pid) {
        call(6, fds[1], 0, 0);
        char go;
        // The parent runs while this child waits for its byte, then the child repeats the checks.
        if (call(3, fds[0], (int)&go, 1) != 1) done(7);
        int s = check(own, 0x7777u);
        done(s ? s : check(shared, 0x8888u) ? 75 : 0);
    }
    call(6, fds[0], 0, 0);
    if (check(own, 0x4444u)) done(8);
    if (call(4, fds[1], (int)"g", 1) != 1) done(9);
    int wstatus = 0;
    if (call(7, pid, (int)&wstatus, 0) != pid) done(10);
    if (wstatus) {
        say("unaligned32: child failed\n");
        // 80 + the child's exit status, 160 + its signal.
        done(wstatus & 0x7f ? 160 + (wstatus & 0x7f) : 80 + ((wstatus >> 8) & 0xff));
    }
    // The child's writes stay its own; the parent's last ones are back.
    if (*(volatile unsigned long long *)(own + 16380) != (((unsigned long long)0x4444u << 32) | 0x01020304u) + 1) done(11);
    say("unaligned32: fork ok\n");
    say("unaligned32: ok\n");
    done(0);
}
