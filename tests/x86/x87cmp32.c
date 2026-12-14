// An i386 program (freestanding: raw int 0x80 system calls, no libc) that compares 80-bit x87 values as a mixer does
// before it clips a sample (fcom, fucom, fcomi, fucomi, ftst, fcompp) and hashes what it gets: the condition codes and
// the invalid flag in each status word, and ZF, PF and CF after fcomi and fucomi with the other flags set before. The
// pairs cover zeros of both signs, denormals, pseudo-denormals, unnormals, normal values next to each other and far
// apart, equal values, infinities, pseudo-infinities, quiet and signalling NaNs. FEX compares all but the NaNs without
// its softfloat call; the hashes must match what the softfloat-only build gives. Prints
// "x87cmp32: N pairs in T ms, status 0x..., flags 0x...".
typedef unsigned int u32;
typedef unsigned long long u64;

static int sys(int n, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c) : "memory");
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

static u32 now_ms(void) {
    int ts[2] = {0, 0};
    sys(265, 1, (int)ts, 0);  // clock_gettime(CLOCK_MONOTONIC)
    return (u32)ts[0] * 1000u + (u32)ts[1] / 1000000u;
}

static u64 rng = 0x2545F4914F6CDD1Dull;
static u64 next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

struct __attribute__((packed)) x80 {
    u32 lo, hi;
    unsigned short se;
};

static const u32 flag_patterns[] = {0x000, 0x8D5, 0x041, 0x880, 0x014, 0x8C1, 0x095};
static u32 pairs, status = 2166136261u, flags = 2166136261u;

static void each(u64 sa, unsigned short ea, u64 sb, unsigned short eb) {
    struct x80 a = {(u32)sa, (u32)(sa >> 32), ea}, b = {(u32)sb, (u32)(sb >> 32), eb};
    // Precision control 64 and 53 bits: a comparison does not depend on it.
    static const unsigned short control_words[] = {0x037F, 0x027F};
    for (u32 c = 0; c < 2; c++) {
        unsigned short cw = control_words[c], sw[6];
        u32 before = flag_patterns[(pairs + c) % 7], after[2];
        __asm__ volatile(
            "fldcw %[cw]\n\t"
            "fldt %[b]\n\t"
            "fldt %[a]\n\t"
            "fcom %%st(1)\n\t"
            "fnstsw 0(%[sw])\n\t"
            "fnclex\n\t"
            "fucom %%st(1)\n\t"
            "fnstsw 2(%[sw])\n\t"
            "fnclex\n\t"
            "pushl %[before]\n\t"
            "popfl\n\t"
            "fcomi %%st(1), %%st\n\t"
            "pushfl\n\t"
            "popl 0(%[after])\n\t"
            "fnstsw 4(%[sw])\n\t"
            "fnclex\n\t"
            "pushl %[before]\n\t"
            "popfl\n\t"
            "fucomi %%st(1), %%st\n\t"
            "pushfl\n\t"
            "popl 4(%[after])\n\t"
            "fnstsw 6(%[sw])\n\t"
            "fnclex\n\t"
            "ftst\n\t"
            "fnstsw 8(%[sw])\n\t"
            "fnclex\n\t"
            "fcompp\n\t"
            "fnstsw 10(%[sw])\n\t"
            "fnclex\n\t"
            :
            : [cw] "m"(cw), [before] "r"(before), [a] "m"(a), [b] "m"(b), [sw] "r"(sw), [after] "r"(after)
            : "memory", "cc");
        for (int i = 0; i < 6; i++) status = (status ^ (sw[i] & 0x4501u)) * 16777619u;  // C3 C2 C0, invalid
        for (int i = 0; i < 2; i++) flags = (flags ^ (after[i] & 0x8D5u)) * 16777619u;
    }
    pairs++;
}

// Significand and sign/exponent of special and ordinary values.
static const u64 sigs[] = {0, 1, 0x00000000FFFFFFFFull, 0x4000000000000000ull, 0x7FFFFFFFFFFFFFFFull,
                           0x8000000000000000ull, 0x8000000000000001ull, 0xC000000000000000ull, 0xFFFFFFFFFFFFFFFFull};
static const unsigned short exps[] = {0, 1, 2, 0x3FFE, 0x3FFF, 0x4000, 0x400D, 0x400E, 0x7FFD, 0x7FFE, 0x7FFF};

void start(void) {
    u32 began = now_ms();
    // Every special against every other, both signs each.
    for (u32 i = 0; i < sizeof sigs / sizeof *sigs; i++)
        for (u32 j = 0; j < sizeof exps / sizeof *exps; j++)
            for (u32 k = 0; k < sizeof sigs / sizeof *sigs; k++)
                for (u32 l = 0; l < sizeof exps / sizeof *exps; l++)
                    for (u32 s = 0; s < 4; s++)
                        each(sigs[i], (unsigned short)(exps[j] | (s & 1) << 15), sigs[k],
                             (unsigned short)(exps[l] | (s & 2) << 14));
    // Neighbours and equals: the same value, one ulp apart, the next exponent, the other sign.
    for (u32 i = 0; i < 6000; i++) {
        u64 x = next(), sa = next() | 0x8000000000000000ull;
        unsigned short ea = (unsigned short)(1 + (u32)x % 0x7FFE), sign = (unsigned short)((x >> 40) & 0x8000);
        u64 sb = sa;
        unsigned short eb = ea;
        switch ((x >> 20) & 7) {
        case 0: break;
        case 1: sb = sa + 1; break;
        case 2: sb = sa - 1; break;
        case 3: eb = (unsigned short)(ea + 1 < 0x7FFF ? ea + 1 : ea - 1); break;
        case 4: sb = sa ^ (next() & 0xFFFF); break;
        case 5: eb = (unsigned short)(1 + (u32)(x >> 32) % 0x7FFE); sb = next() | 0x8000000000000000ull; break;
        case 6: sb = sa & 0x7FFFFFFFFFFFFFFFull; break;  // the same bits but an unnormal
        default: eb = 0; sb = sa >> ((x >> 50) & 63); break;
        }
        unsigned short signb = (x >> 24) & 1 ? sign : (unsigned short)(sign ^ 0x8000);
        if ((x >> 25) & 3) signb = sign;
        each(sa, (unsigned short)(ea | sign), sb, (unsigned short)(eb | signb));
    }
    u32 elapsed = now_ms() - began;
    unsigned short cw = 0x037F;
    __asm__ volatile("fldcw %0" : : "m"(cw));
    out("x87cmp32: ");
    number(pairs);
    out(" pairs in ");
    number(elapsed);
    out(" ms, status ");
    hex(status);
    out(", flags ");
    hex(flags);
    out("\n");
    sys(1, 0, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
