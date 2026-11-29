// Static guest without libc: a fault's signal must say what Linux says and point at the instruction that faulted.
// FEX relies on both: it repairs its own misaligned atomic accesses from a SIGBUS handler, rewriting the instruction
// at the reported pc. Each check runs a block that counts, then faults further down; the handler resumes after the
// faulting instruction, so a pc that is not that instruction shows in the report or in the count. A block that
// rewrites itself before faulting, as FEX patches code that is running, must still report that instruction. Exits 0.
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

static volatile unsigned long expected_pc, got_pc, got_address, count, faults;
static volatile int got_signal, got_code;
static unsigned long words[4] __attribute__((aligned(16)));

static void handler(int sig, const int *info, char *ucontext) {
    unsigned long *context = (unsigned long *)(ucontext + 176);  // fault address, x0..x30, sp, pc
    if (++faults > 8) sys6(94, 3, 0, 0, 0, 0, 0);  // resuming went wrong: give up
    got_signal = sig;
    got_code = info[2];
    got_address = *(const unsigned long *)(info + 4);
    got_pc = context[33];
    context[33] = expected_pc + 4;
}

static void put(const char *text) {
    long n = 0;
    while (text[n]) n++;
    sys6(64, 1, (long)text, n, 0, 0, 0);
}

static void number(long value) {
    char digits[24];
    int n = sizeof(digits);
    digits[--n] = 0;
    do digits[--n] = (char)('0' + value % 10); while ((value /= 10) != 0);
    put(digits + n);
}

static int report(const char *what, int sig, int code, unsigned long address) {
    int ok = got_signal == sig && got_code == code && got_address == address && got_pc == expected_pc && count == 1 &&
             faults == 1;
    put("alignfault: ");
    put(what);
    put(": signal ");
    number(got_signal);
    put(" code ");
    number(got_code);
    put(got_address == address ? ", address right" : ", address wrong");
    put(got_pc == expected_pc ? ", pc right" : ", pc wrong");
    put(", ran ");
    number((long)count);
    put(ok ? " time: ok\n" : " time(s): FAIL\n");
    count = faults = 0;
    got_signal = got_code = 0;
    return ok;
}

// Counts, prepares instructions whose translations are longer than one word (an address, a read of x18), notes
// where the next one is, and makes it a load from `address` with `load`.
#define FAULT_AT(load, address)                                                                                   \
    __asm__ volatile("ldr x9, [%[count]]\n"                                                                       \
                     "add x9, x9, #1\n"                                                                           \
                     "str x9, [%[count]]\n"                                                                       \
                     "adrp x10, 1f\n"                                                                             \
                     "add x11, x18, #0\n"                                                                         \
                     "adr x9, 1f\n"                                                                               \
                     "str x9, [%[pc]]\n"                                                                          \
                     "1: " load " x12, [%[at]]\n"                                                                 \
                     "clrex\n"                                                                                    \
                     :                                                                                            \
                     : [count] "r"(&count), [pc] "r"(&expected_pc), [at] "r"(address)                             \
                     : "x9", "x10", "x11", "x12", "memory")

// In its own writable page: stores a branch to the next instruction over the nop before the load, then faults. The
// running translation still holds the nop, so the pc must not be worked out from the code as it is now.
static int fault_after_patching_itself(void) {
    // mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    unsigned *code = (unsigned *)sys6(222, 0, 4096, 7, 0x22, -1, 0);
    code[0] = 0xb9000001;  // str w1, [x0]
    code[1] = 0xd503201f;  // nop, replaced by w1
    code[2] = 0xf9400043;  // ldr x3, [x2]
    code[3] = 0xd65f03c0;  // ret
    expected_pc = (unsigned long)&code[2];
    count = 1;
    void (*run)(unsigned *, unsigned, unsigned long) = (void (*)(unsigned *, unsigned, unsigned long))code;
    run(&code[1], 0x14000001 /* b .+4 */, 8);
    return report("load after the block rewrote itself", 11, 1, 8);
}

void _start(void) {
    // Assigned in code: a pointer in initialised data would need a relocation, which nothing applies here.
    volatile struct { unsigned long handler, flags, restorer, mask; } action;
    action.handler = (unsigned long)handler;
    action.flags = 4;  // SA_SIGINFO
    action.restorer = action.mask = 0;
    sys6(134, 7, (long)&action, 0, 8, 0, 0);   // rt_sigaction SIGBUS
    sys6(134, 11, (long)&action, 0, 8, 0, 0);  // rt_sigaction SIGSEGV
    // Crossing a 16-byte boundary: an unaligned access within one is allowed on newer processors.
    unsigned long odd = (unsigned long)words + 9, unmapped = 8;
    FAULT_AT("ldxr", odd);
    int ok = report("exclusive load on an odd address", 7, 1, odd);  // SIGBUS, BUS_ADRALN
    FAULT_AT("ldr", unmapped);
    ok &= report("load from an unmapped address", 11, 1, unmapped);  // SIGSEGV, SEGV_MAPERR
    ok &= fault_after_patching_itself();
    sys6(94, ok ? 0 : 1, 0, 0, 0, 0, 0);
    for (;;) {}
}
