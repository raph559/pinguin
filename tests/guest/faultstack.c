// A crash handler that faults again on every delivery (SA_NODEFER), on an alternate stack whose lowest 4 KiB the
// program made a guard page (no access): Mono's handler in Human Fall Flat faulted hundreds of times so. Its signal
// frames go down the alternate stack; the one that would reach the guard must not be written: Linux kills the process
// with SIGSEGV there. With 16 KiB host pages, the guard shares a host page with the stack, which stays writable for the
// host: frames written there with host stores went on below the mapping, into whatever lay there.
// Before that, enough ordinary faults are recovered from to use up the fault reports.
static long call(long nr, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = -1;
    register long x5 __asm__("x5") = 0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

static void fault(unsigned long addr) {
    __asm__ volatile("ldr x9, [%0]" : : "r"(addr) : "x9", "memory");
}

static void handler(int sig, const unsigned long *info, char *uc) {
    (void)sig;
    if (info[2] == 0x10000) {
        *(unsigned long *)(uc + 176 + 264) += 4;  // uc_mcontext.pc: step over the load
        return;
    }
    fault(0x158);  // and again from each new frame, until the frames reach the guard
    call(94, 3, 0, 0, 0);  // never reached
}

void _start(void) {
    // 64 KiB without access; then all but the lowest 4 KiB opened as the alternate stack.
    long area = call(222, 0, 65536, 0, 0x22);
    struct { long sp, flags, size; } stack = {area + 4096, 0, 32768};
    // Filled at run time: a constant initialiser would hold the handler's link-time address, which this program,
    // loaded elsewhere and never relocated, does not run at.
    volatile struct { long fn, flags, restorer, mask; } act;
    act.fn = (long)handler;
    act.flags = 0x48000004;  // SA_ONSTACK | SA_NODEFER | SA_SIGINFO
    act.restorer = act.mask = 0;
    if (area >= 0 && !call(226, area + 4096, 65536 - 4096, 3, 0) && !call(132, (long)&stack, 0, 0, 0) &&
        !call(134, 11, (long)&act, 0, 8)) {
        for (int i = 0; i < 24; i++) fault(0x10000);
        fault(0x24);
    }
    call(94, 2, 0, 0, 0);
    for (;;) {}
}
