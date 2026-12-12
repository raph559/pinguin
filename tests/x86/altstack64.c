// An x86-64 program (freestanding: raw system calls, no libc) whose crash handler faults again on every delivery
// (SA_NODEFER), on an alternate signal stack with writable memory right below it: Mono's handler in Human Fall Flat
// did so hundreds of times. Linux x86 writes no frame that would leave the alternate stack and kills the process with
// SIGSEGV; FEX wrote them on down, through what lay below (on iOS, the app's own memory). A fork child does it, over
// a shared mapping whose lowest 16 KiB is a canary the parent checks once the child has died.
// Prints "altstack64: ok" when the child died of SIGSEGV and the canary is whole, else what went wrong.
typedef unsigned long u64;

static long sys(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

static void out(const char *s) {
    long n = 0;
    while (s[n]) n++;
    sys(1, 1, (long)s, n, 0, 0, 0);
}

static void hex(u64 v) {
    char b[19] = "0x";
    int n = 2;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int digit = (int)(v >> shift) & 15;
        if (n > 2 || digit || !shift) b[n++] = "0123456789abcdef"[digit];
    }
    b[n] = 0;
    out(b);
}

enum { CANARY = 16384, ALT = 32768 };

static void handler(int sig) {
    (void)sig;
    __asm__ volatile("mov 0x158, %%rax" : : : "rax", "memory");  // faults again, as Mono's handler did
}

// The handler never returns; the restorer is only there because x86-64 handlers need one.
__asm__(".globl restorer\nrestorer:\n\tmov $15, %eax\n\tsyscall\n");
void restorer(void);

void _start(void) {
    // MAP_SHARED | MAP_ANONYMOUS: the parent sees what the child wrote, as a fork child's own memory it would not.
    long base = sys(9, 0, CANARY + ALT, 3, 0x21, -1, 0);
    if (base < 0 && base > -4096) {
        out("altstack64: mmap failed\n");
        sys(60, 1, 0, 0, 0, 0, 0);
    }
    unsigned char *canary = (unsigned char *)base;
    for (int i = 0; i < CANARY; i++) canary[i] = 0xa5;
    long pid = sys(57, 0, 0, 0, 0, 0, 0);  // fork
    if (pid == 0) {
        struct { long sp; int flags; long size; } stack = {base + CANARY, 0, ALT};
        struct { long fn, flags, restorer, mask; } act = {(long)handler, 0x4c000000, (long)restorer, 0};
        // SA_ONSTACK | SA_NODEFER | SA_RESTORER
        if (sys(131, (long)&stack, 0, 0, 0, 0, 0) || sys(13, 11, (long)&act, 0, 8, 0, 0)) sys(60, 3, 0, 0, 0, 0, 0);
        __asm__ volatile("mov 0x24, %%rax" : : : "rax", "memory");
        sys(60, 4, 0, 0, 0, 0, 0);
    }
    int status = 0;
    sys(61, pid, (long)&status, 0, 0, 0, 0);  // wait4
    int bad = 0;
    if ((status & 0x7f) != 11) {
        out("altstack64: the child ended with status ");
        hex((u64)status);
        out(" instead of SIGSEGV\n");
        bad = 1;
    }
    for (int i = CANARY - 1; i >= 0; i--) {
        if (canary[i] != 0xa5) {
            out("altstack64: written below the alternate stack, down to at least ");
            hex((u64)(CANARY - i));
            out(" bytes\n");
            bad = 1;
            break;
        }
    }
    out(bad ? "altstack64: done\n" : "altstack64: ok\n");
    sys(60, bad, 0, 0, 0, 0, 0);
    for (;;) {}
}
