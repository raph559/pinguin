// An i386 program (freestanding: raw int 0x80 system calls, no libc) that mixes audio with the x87 unit (fld, fmul,
// fadd, fstp per sample, as x87mix32) while SIGALRM arrives every millisecond, and checks in the handler that the
// context it was given is the one the loop was in: the stack pointer the loop runs at, and the source pointer, mix
// pointer and count it holds in eax, ecx and edx, in step with each other. FEX runs much of such a loop in its
// dispatcher's x87 code; a signal taken there gets the registers FEX last wrote to memory, and builds the signal
// frame at that stack pointer. Prints "x87signal32: S signals, I in the loop, W wrong, sum 0x...", and for the first
// wrong context how far its stack pointer and loop registers were from what they should have been.
typedef unsigned int u32;

static int sys(int n, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static int sys4(int n, int a, int b, int c, int d) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d) : "memory");
    return r;
}

static void out(const char *s) {
    int n = 0;
    while (s[n]) n++;
    sys(4, 1, (int)s, n);
}

static void number(u32 v) {
    char b[12];
    int n = 11;
    b[n] = 0;
    do b[--n] = (char)('0' + v % 10), v /= 10; while (v);
    out(b + n);
}

static void hex(u32 v) {
    char b[11] = "0x";
    for (int i = 0; i < 8; i++) b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15];
    b[10] = 0;
    out(b);
}

enum { VOICES = 32, FRAMES = 1024, CHANNELS = 2, BLOCKS = 47, COUNT = FRAMES * CHANNELS };

static float source[VOICES][COUNT];
static float volume[VOICES];
static float mix[COUNT];

// What the loop holds; the loop itself sets in_loop and loop_esp.
volatile u32 in_loop, loop_esp;
static volatile u32 loop_src, signals, inside, wrong;
static volatile int first_wrong[4];  // esp, eax, ecx: off by; edx: as seen

static void handler(int sig, void *info, void *context) {
    (void)sig;
    (void)info;
    signals++;
    if (!in_loop) return;
    inside++;
    const u32 *regs = (const u32 *)((const char *)context + 20);  // uc_mcontext after uc_flags, uc_link, uc_stack
    u32 esp = regs[7], edx = regs[9], ecx = regs[10], eax = regs[11];
    u32 src = loop_src, dst = (u32)mix;
    int ok = esp == loop_esp;
    ok = ok && eax >= src && eax <= src + COUNT * 4 && ecx >= dst && ecx <= dst + COUNT * 4;
    ok = ok && (eax - src) - (ecx - dst) <= 4 && ((eax - src) & 3) == 0 && ((ecx - dst) & 3) == 0;
    u32 done = (ecx - dst) / 4;
    ok = ok && (edx + done == COUNT || edx + done == COUNT + 1);
    if (!ok && !wrong++) {
        first_wrong[0] = (int)(esp - loop_esp), first_wrong[1] = (int)(eax - src), first_wrong[2] = (int)(ecx - dst);
        first_wrong[3] = (int)edx;
    }
}

__asm__(".globl restorer\nrestorer:\n\tmovl $173, %eax\n\tint $0x80\n");  // rt_sigreturn
void restorer(void);

static void mix_voice(const float *src, const float *vol, float *dst) {
    loop_src = (u32)src;
    int count = COUNT;
    __asm__ volatile(
        "movl %%esp, loop_esp\n\t"
        "movl $1, in_loop\n\t"
        "1:\n\t"
        "flds (%0)\n\t"
        "fmuls (%3)\n\t"
        "fadds (%1)\n\t"
        "fstps (%1)\n\t"
        "addl $4, %0\n\t"
        "addl $4, %1\n\t"
        "decl %2\n\t"
        "jnz 1b\n\t"
        "movl $0, in_loop\n\t"
        : "+a"(src), "+c"(dst), "+d"(count)
        : "b"(vol)
        : "memory", "cc");
}

void start(void) {
    u32 seed = 12345;
    for (int v = 0; v < VOICES; v++) {
        for (int i = 0; i < COUNT; i++) {
            seed = seed * 1664525u + 1013904223u;
            u32 bits = 0x3e800000u | (seed >> 9);
            if (seed & 0x100) bits |= 0x80000000u;
            __builtin_memcpy(&source[v][i], &bits, 4);
        }
        u32 bits = 0x3d000000u + (u32)v * 0x40000u;
        __builtin_memcpy(&volume[v], &bits, 4);
    }
    struct {
        void (*handler)(int, void *, void *);
        u32 flags;
        void (*restorer)(void);
        u32 mask[2];
    } action = {handler, 0x04000004u /* SA_RESTORER | SA_SIGINFO */, restorer, {0, 0}};
    sys4(174, 14, (int)&action, 0, 8);  // rt_sigaction(SIGALRM)
    int timer[4] = {0, 1000, 0, 1000};  // every 1 ms
    sys(104, 0, (int)timer, 0);  // setitimer(ITIMER_REAL)
    u32 sum = 0;
    for (int round = 0; round < 3; round++)
        for (int block = 0; block < BLOCKS; block++) {
            for (int i = 0; i < COUNT; i++) mix[i] = 0;
            for (int v = 0; v < VOICES; v++) mix_voice(source[v], &volume[v], mix);
            for (int i = 0; i < COUNT; i++) {
                u32 bits;
                __builtin_memcpy(&bits, &mix[i], 4);
                sum = (sum ^ bits) * 16777619u;
            }
        }
    int stop[4] = {0, 0, 0, 0};
    sys(104, 0, (int)stop, 0);
    out("x87signal32: ");
    number(signals);
    out(" signals, ");
    number(inside);
    out(" in the loop, ");
    number(wrong);
    out(" wrong, sum ");
    hex(sum);
    out("\n");
    if (wrong) {
        const char *names[4] = {"first wrong: esp off by ", ", eax by ", ", ecx by ", ", edx "};
        for (int i = 0; i < 4; i++) {
            out(names[i]);
            if (first_wrong[i] < 0) out("-");
            number(first_wrong[i] < 0 ? (u32)-first_wrong[i] : (u32)first_wrong[i]);
        }
        out("\n");
    }
    sys(1, wrong * 100 >= inside ? 1 : 0, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
