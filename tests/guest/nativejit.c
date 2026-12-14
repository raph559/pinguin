// Static guest without libc: the contract of FEX's code run as it is (core/jitpool.c, PINGUIN_NATIVE_FEX_JIT=native),
// checked without FEX. It takes code memory as FEX does (0x4d46), copies the routines below into it and runs them:
// a call in and back; calls out to translated code through a thunk and through a plain pointer; a fault in the middle
// of them, handled and resumed with every register as it was; a signal sent while one spins without calling anything;
// code rewritten and run again. "nativejit exit" leaves with exit_group while a thread spins there. Exits 0 when all is
// right; each check prints a line.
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

// The routines run from code memory: position-independent, literals after them (.ltorg), copied as they are.
// Each register gets a pattern: x<r> = (r + 1) * 0x0101010101010101; v<i> = (i + 1) * 0x0001000100010001 in its
// low half and the complement in its high half; the flags N and V.
#define HIDDEN __attribute__((visibility("hidden")))
extern char nj_begin[] HIDDEN, nj_end[] HIDDEN, nj_add[] HIDDEN, nj_seven[] HIDDEN, nj_call[] HIDDEN,
    nj_fault[] HIDDEN, nj_fault_load[] HIDDEN, nj_spin[] HIDDEN, nj_forever[] HIDDEN;
__asm__(
    ".macro SETV\n"
    "  adr x10, nj_vtable\n"
    "  .irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
    "    ldr q\\i, [x10, #(\\i * 16)]\n"
    "  .endr\n"
    "  ldr x10, =0x90000000\n"
    "  msr nzcv, x10\n"
    ".endm\n"
    ".macro SETX skip1, skip2\n"
    "  .irp r,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30\n"
    "    .if (\\r != \\skip1) && (\\r != \\skip2)\n"
    "      ldr x\\r, =((\\r + 1) * 0x0101010101010101)\n"
    "    .endif\n"
    "  .endr\n"
    ".endm\n"
    // Frame: x19-x30 at 0, d8-d15 at 96, the output buffer at 160, the flags for a moment at 168.
    ".macro PRO\n"
    "  sub sp, sp, #176\n"
    "  stp x19, x20, [sp, #0]\n  stp x21, x22, [sp, #16]\n  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n  stp x27, x28, [sp, #64]\n  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  str x1, [sp, #160]\n"
    ".endm\n"
    ".macro EPI\n"
    "  ldp x19, x20, [sp, #0]\n  ldp x21, x22, [sp, #16]\n  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n  ldp x27, x28, [sp, #64]\n  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #176\n"
    "  ret\n"
    ".endm\n"
    // Every register into the buffer: x0-x30 (x9's slot holds the buffer's address), the flags, v0-v31.
    ".macro DUMP\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #168]\n"
    "  ldr x9, [sp, #160]\n"
    "  stp x0, x1, [x9, #0]\n  stp x2, x3, [x9, #16]\n  stp x4, x5, [x9, #32]\n  stp x6, x7, [x9, #48]\n"
    "  stp x8, x9, [x9, #64]\n  stp x10, x11, [x9, #80]\n  stp x12, x13, [x9, #96]\n  stp x14, x15, [x9, #112]\n"
    "  stp x16, x17, [x9, #128]\n  stp x18, x19, [x9, #144]\n  stp x20, x21, [x9, #160]\n  stp x22, x23, [x9, #176]\n"
    "  stp x24, x25, [x9, #192]\n  stp x26, x27, [x9, #208]\n  stp x28, x29, [x9, #224]\n  str x30, [x9, #240]\n"
    "  ldr x0, [sp, #168]\n  str x0, [x9, #248]\n"
    "  add x0, x9, #256\n"
    "  stp q0, q1, [x0, #0]\n  stp q2, q3, [x0, #32]\n  stp q4, q5, [x0, #64]\n  stp q6, q7, [x0, #96]\n"
    "  stp q8, q9, [x0, #128]\n  stp q10, q11, [x0, #160]\n  stp q12, q13, [x0, #192]\n  stp q14, q15, [x0, #224]\n"
    "  stp q16, q17, [x0, #256]\n  stp q18, q19, [x0, #288]\n  stp q20, q21, [x0, #320]\n  stp q22, q23, [x0, #352]\n"
    "  stp q24, q25, [x0, #384]\n  stp q26, q27, [x0, #416]\n  stp q28, q29, [x0, #448]\n  stp q30, q31, [x0, #480]\n"
    ".endm\n"
    "  .text\n"
    "  .p2align 6\n"
    "nj_begin:\n"
    // long nj_add(long a, long b)
    "nj_add:\n"
    "  add x0, x0, x1\n"
    "  ret\n"
    // long nj_seven(void): rewritten to return 9
    "nj_seven:\n"
    "  mov x0, #7\n"
    "  ret\n"
    // long nj_call(long (*fn)(long), long arg): fn(arg) + 1, or the callee-saved registers fn changed (bit r for xr)
    // with bit 63 set.
    "nj_call:\n"
    "  stp x29, x30, [sp, #-96]!\n"
    "  stp x19, x20, [sp, #16]\n  stp x21, x22, [sp, #32]\n  stp x23, x24, [sp, #48]\n"
    "  stp x25, x26, [sp, #64]\n  stp x27, x28, [sp, #80]\n"
    "  .irp r,19,20,21,22,23,24,25,26,27,28\n"
    "    ldr x\\r, =((\\r + 1) * 0x0101010101010101)\n"
    "  .endr\n"
    "  mov x9, x0\n"
    "  mov x0, x1\n"
    "  blr x9\n"
    "  mov x10, #0\n"
    "  .irp r,19,20,21,22,23,24,25,26,27,28\n"
    "    ldr x11, =((\\r + 1) * 0x0101010101010101)\n"
    "    cmp x\\r, x11\n"
    "    cset x12, ne\n"
    "    orr x10, x10, x12, lsl #\\r\n"
    "  .endr\n"
    "  cbz x10, 1f\n"
    "  orr x0, x10, #0x8000000000000000\n"
    "  b 2f\n"
    "1:\n"
    "  add x0, x0, #1\n"
    "2:\n"
    "  ldp x19, x20, [sp, #16]\n  ldp x21, x22, [sp, #32]\n  ldp x23, x24, [sp, #48]\n"
    "  ldp x25, x26, [sp, #64]\n  ldp x27, x28, [sp, #80]\n"
    "  ldp x29, x30, [sp], #96\n"
    "  ret\n"
    // void nj_fault(long *address, void *out): every register patterned, a load from address (which faults: the
    // handler skips it), then every register into out.
    "nj_fault:\n"
    "  PRO\n"
    "  mov x9, x0\n"
    "  SETV\n"
    "  SETX 9, 9\n"
    "nj_fault_load:\n"
    "  ldr x9, [x9]\n"
    "  DUMP\n"
    "  EPI\n"
    // void nj_spin(volatile int *flag, void *out): every register patterned, waits for *flag without a call, then
    // every register into out.
    "nj_spin:\n"
    "  PRO\n"
    "  mov x9, x0\n"
    "  SETV\n"
    "  SETX 9, 10\n"
    "3:\n"
    "  ldr w10, [x9]\n"
    "  cbz w10, 3b\n"
    "  DUMP\n"
    "  EPI\n"
    "nj_forever:\n"
    "  b nj_forever\n"
    "  .p2align 4\n"
    "nj_vtable:\n"
    "  .irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
    "    .quad ((\\i + 1) * 0x0001000100010001)\n"
    "    .quad ~((\\i + 1) * 0x0001000100010001)\n"
    "  .endr\n"
    "  .ltorg\n"
    "  .p2align 6\n"
    "nj_end:\n");

struct regs {
    unsigned long x[31], nzcv;
    unsigned long v[32][2];
};

static void put(const char *text) {
    long n = 0;
    while (text[n]) n++;
    sys6(64, 1, (long)text, n, 0, 0, 0);
}

static void hex(unsigned long value) {
    char digits[19] = "0x";
    for (int i = 0; i < 16; i++) digits[2 + i] = "0123456789abcdef"[(value >> (60 - 4 * i)) & 15];
    digits[18] = 0;
    put(digits);
}

static int check(const char *what, int ok, unsigned long detail) {
    put("nativejit: ");
    put(what);
    put(ok ? ": ok\n" : ": FAIL ");
    if (!ok) {
        hex(detail);
        put("\n");
    }
    return ok;
}

// Bit r for each xr that lost its pattern (skip names registers not checked), bit 31 for the flags, and the v
// registers through *vmask.
static unsigned long differences(const struct regs *r, unsigned long skip, unsigned long *vmask) {
    unsigned long mask = 0;
    for (int i = 0; i < 31; i++)
        if (!(skip & (1ul << i)) && r->x[i] != (unsigned long)(i + 1) * 0x0101010101010101ul) mask |= 1ul << i;
    if ((r->nzcv & 0xf0000000ul) != 0x90000000ul) mask |= 1ul << 31;
    *vmask = 0;
    for (int i = 0; i < 32; i++) {
        unsigned long low = (unsigned long)(i + 1) * 0x0001000100010001ul;
        if (r->v[i][0] != low || r->v[i][1] != ~low) *vmask |= 1ul << i;
    }
    return mask;
}

static void sleep_ms(long ms) {
    long t[2] = {ms / 1000, (ms % 1000) * 1000000};
    sys6(101, (long)t, 0, 0, 0, 0, 0);
}

static long clean_and_run_ready(char *rx, unsigned long len) {
    for (unsigned long at = 0; at < len; at += 64) __asm__ volatile("dc cvau, %0" : : "r"(rx + at) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (unsigned long at = 0; at < len; at += 64) __asm__ volatile("ic ivau, %0" : : "r"(rx + at) : "memory");
    __asm__ volatile("dsb ish\n isb" ::: "memory");
    return 0;
}

static volatile long helper_calls;
static long helper(long a) {
    helper_calls++;
    return a * 2;
}

static volatile unsigned long fault_pc, expected_fault_pc, faults;
static void on_segv(int sig, const int *info, char *ucontext) {
    unsigned long *context = (unsigned long *)(ucontext + 176);  // fault address, x0..x30, sp, pc
    (void)sig;
    (void)info;
    if (++faults > 4) sys6(94, 3, 0, 0, 0, 0, 0);
    fault_pc = context[33];
    context[33] += 4;
}

static volatile int flag, spin_done, usr1_count;
static void on_usr1(int sig, const int *info, char *ucontext) {
    (void)sig;
    (void)info;
    (void)ucontext;
    usr1_count++;
    flag = 1;
}

static char stack[65536] __attribute__((aligned(16)));
static struct regs spin_regs;
static void (*spin_fn)(volatile int *, struct regs *);
static void (*forever_fn)(void);

static void spinner(long unused) {
    (void)unused;
    spin_fn(&flag, &spin_regs);
    spin_done = 1;
}

static void forever(long unused) {
    (void)unused;
    forever_fn();
}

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

static void action(int sig, void *handler) {
    volatile struct { unsigned long handler, flags, restorer, mask; } act;
    act.handler = (unsigned long)handler;
    act.flags = 4;  // SA_SIGINFO
    act.restorer = act.mask = 0;
    sys6(134, sig, (long)&act, 0, 8, 0, 0);
}

// "nativejit giveback": code memory written and given back, as FEX's code buffers are when it clears its cache, must
// not stay written: taken again, it reads as zeros. 16 MiB is taken from the bottom of the pool, the same place twice.
static int give_back(long delta) {
    unsigned long size = 16ul << 20;
    long first = sys6(0x4d46, 1, (long)size, 0, 0, 0, 0);
    if (!check("16 MiB of code memory given", first > 0, (unsigned long)first)) return 0;
    for (unsigned long at = 0; at < size; at += 4096) *(volatile unsigned long *)(first + delta + at) = 0xd4200000d4200000ul;
    long r = sys6(0x4d46, 2, first, (long)size, 0, 0, 0);
    int ok = check("written code memory given back", r == 0, (unsigned long)r);
    long again = sys6(0x4d46, 1, (long)size, 0, 0, 0, 0);
    ok &= check("the same code memory taken again", again == first, (unsigned long)again);
    if (again <= 0) return 0;
    unsigned long written = 0;
    for (unsigned long at = 0; at < size; at += 4096) written += *(volatile unsigned long *)(again + at) != 0;
    ok &= check("code memory given back reads as zeros when taken again", !written, written);
    r = sys6(0x4d46, 2, again, (long)size, 0, 0, 0);
    return ok & check("given back again", r == 0, (unsigned long)r);
}

HIDDEN void nativejit_main(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    int exit_test = argc > 1 && argv[1][0] == 'e';
    long delta = 0;
    long mode = sys6(0x4d46, 0, (long)&delta, 0, 0, 0, 0);
    if (!check("the layer runs FEX's code as it is (mode 3)", mode == 3, (unsigned long)mode)) sys6(94, 1, 0, 0, 0, 0, 0);
    if (argc > 1 && argv[1][0] == 'g') sys6(94, give_back(delta) ? 0 : 1, 0, 0, 0, 0, 0);
    unsigned long size = 65536, len = (unsigned long)(nj_end - nj_begin);
    long pool = sys6(0x4d46, 1, (long)size, 0, 0, 0, 0);
    if (!check("code memory given", pool > 0, (unsigned long)pool)) sys6(94, 1, 0, 0, 0, 0, 0);
    char *rx = (char *)pool, *rw = (char *)(pool + delta);
    for (unsigned long i = 0; i < len; i++) rw[i] = nj_begin[i];
    clean_and_run_ready(rx, len);
#define AT(sym) ((void *)(rx + ((sym) - nj_begin)))
    if (exit_test) {
        forever_fn = (void (*)(void))AT(nj_forever);
        spawn(stack + sizeof(stack), forever, 0);
        sleep_ms(300);
        put("nativejit: leaving while a thread spins in code memory\n");
        sys6(94, 0, 0, 0, 0, 0, 0);
    }
    int ok = 1;
    long (*add)(long, long) = (long (*)(long, long))AT(nj_add);
    long r = add(40, 2);
    ok &= check("call in and return", r == 42, (unsigned long)r);

    long (*call)(long (*)(long), long) = (long (*)(long (*)(long), long))AT(nj_call);
    long thunk = sys6(0x4d46, 3, (long)helper, 0, 0, 0, 0);
    ok &= check("a thunk, not the function", thunk != (long)helper && thunk > 0, (unsigned long)thunk);
    helper_calls = 0;
    r = call((long (*)(long))thunk, 41);
    ok &= check("call out through a thunk, callee-saved kept", r == 83 && helper_calls == 1, (unsigned long)r);
    r = call(helper, 41);
    ok &= check("call out through a plain pointer, callee-saved kept", r == 83 && helper_calls == 2, (unsigned long)r);
    for (int i = 0; i < 1000; i++) r = call((long (*)(long))thunk, i);
    ok &= check("a thousand calls out", r == 999 * 2 + 1 && helper_calls == 1002, (unsigned long)helper_calls);

    // While a thread spins in code memory: enough translations to fill the cache of a run with PINGUIN_NATIVE_JIT_KB=64,
    // whose resets wait for every thread to leave guest code. Then a signal for the spinning thread.
    action(10, on_usr1);
    spin_fn = (void (*)(volatile int *, struct regs *))AT(nj_spin);
    long tid = spawn(stack + sizeof(stack), spinner, 0);
    sleep_ms(300);
    unsigned *gen = (unsigned *)sys6(222, 0, 65536, 7, 0x22, -1, 0);  // RWX, translated
    for (int i = 0; i < 4096; i++) {
        gen[2 * i] = 0xd2800000u | ((unsigned)i << 5);  // mov x0, #i
        gen[2 * i + 1] = 0xd65f03c0u;                   // ret
    }
    clean_and_run_ready((char *)gen, 32768);
    long sum = 0;
    for (int i = 0; i < 4096; i++) sum += ((long (*)(void))(gen + 2 * i))();
    ok &= check("translating while a thread spins in code memory", sum == 4095l * 4096 / 2, (unsigned long)sum);
    long pid = sys6(172, 0, 0, 0, 0, 0, 0);
    sys6(131, pid, tid, 10, 0, 0, 0);  // tgkill(pid, tid, SIGUSR1)
    for (int i = 0; i < 400 && !spin_done; i++) sleep_ms(50);
    ok &= check("a signal reaches a thread spinning in code memory", spin_done && usr1_count == 1, (unsigned long)usr1_count);
    unsigned long vmask, mask;
    if (spin_done) {
        mask = differences(&spin_regs, (1ul << 9) | (1ul << 10) | (1ul << 18), &vmask);
        ok &= check("every register kept across that signal", !mask, mask);
        ok &= check("every vector register kept across that signal", !vmask, vmask);
    }

    action(11, on_segv);
    static struct regs fault_regs;
    void (*fault)(long, struct regs *) = (void (*)(long, struct regs *))AT(nj_fault);
    expected_fault_pc = (unsigned long)AT(nj_fault_load);
    fault(8, &fault_regs);
    ok &= check("a fault reports the faulting instruction", fault_pc == expected_fault_pc && faults == 1, fault_pc);
    mask = differences(&fault_regs, (1ul << 9) | (1ul << 18), &vmask);
    ok &= check("every register kept across a fault and its handler", !mask, mask);
    ok &= check("every vector register kept across a fault and its handler", !vmask, vmask);

    long (*seven)(void) = (long (*)(void))AT(nj_seven);
    r = seven();
    ok &= check("code memory runs", r == 7, (unsigned long)r);
    unsigned *word = (unsigned *)(rw + (nj_seven - nj_begin));
    *word = 0xd2800120u;  // mov x0, #9
    clean_and_run_ready((char *)AT(nj_seven), 4);
    r = seven();
    ok &= check("rewritten code runs as rewritten", r == 9, (unsigned long)r);

    r = sys6(0x4d46, 2, pool, (long)size, 0, 0, 0);
    ok &= check("code memory given back", r == 0, (unsigned long)r);
    sys6(94, ok ? 0 : 1, 0, 0, 0, 0, 0);
}

__asm__(".text\n"
        ".globl _start\n"
        "_start:\n"
        "  mov x0, sp\n"
        "  b nativejit_main\n");
