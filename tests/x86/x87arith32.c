// An i386 program (freestanding: raw int 0x80 system calls, no libc) that adds, subtracts and multiplies 80-bit x87
// values (fadd, fsub, fsubr, fmul from registers, and faddp) under every precision control (24, 53 and 64 bits) and
// rounding control, and hashes what it gets: the 80-bit results, the status word and the flags set before, which x87
// arithmetic must leave alone. The pairs cover every exponent difference to 140, the halfway and sticky cases of each,
// cancellations, carries into the exponent, zeros of both signs, denormals, unnormals, infinities, NaNs and results
// near both ends of the range. FEX computes the common ones without its softfloat call; the hashes must match what
// softfloat gives. Prints "x87arith32: N pairs in T ms, results 0x..., status 0x..., flags kept K of K".
typedef unsigned int u32;
typedef unsigned long long u64;

// The pairs, in order. A host program includes this file with X87ARITH_CORPUS defined to compute the same results hash
// with softfloat.
static u64 rng = 0x9E3779B97F4A7C15ull;

static u64 next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static u64 sig_pattern(u32 i) {
    static const u64 fixed[] = {0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull, 0x8000000000000001ull,
                                0xC000000000000000ull, 0xFFFFFFFFFFFFF800ull, 0x8000000000000400ull,
                                0x8000018000000000ull, 0xAAAAAAAAAAAAAAAAull};
    if (i < 8) return fixed[i];
    return next() | 0x8000000000000000ull;
}

static void corpus(void (*each)(u64 sa, unsigned short ea, u64 sb, unsigned short eb)) {
    // Every exponent difference to 70, fixed and random significands, both signs each.
    for (u32 d = 0; d <= 70; d++)
        for (u32 i = 0; i < 9; i++)
            for (u32 j = 0; j < 9; j++)
                for (u32 s = 0; s < 4; s++) {
                    u64 sa = sig_pattern(i);
                    u64 sb = sig_pattern(j);
                    each(sa, (unsigned short)(0x3FFF | ((s & 1) << 15)), sb, (unsigned short)((0x3FFF - d) | ((s & 2) << 14)));
                }
    // The bits of the smaller operand that fall off: exactly half, just under, just over, none, one, all.
    for (u32 d = 1; d < 64; d++)
        for (u32 t = 0; t < 6; t++)
            for (u32 s = 0; s < 4; s++) {
                u64 half = 1ull << (d - 1);
                u64 low = t == 0 ? half : t == 1 ? half - 1 : t == 2 ? half + 1 : t == 3 ? 0 : t == 4 ? 1 : (half << 1) - 1;
                u64 sa = next() | 0x8000000000000000ull;
                u64 sb = ((next() | 0x8000000000000000ull) & ~((half << 1) - 1)) | low;
                each(sa & ~1ull, (unsigned short)(0x4000 | ((s & 1) << 15)), sb, (unsigned short)((0x4000 - d) | ((s & 2) << 14)));
                each(sa | 1, (unsigned short)(0x4000 | ((s & 1) << 15)), sb, (unsigned short)((0x4000 - d) | ((s & 2) << 14)));
            }
    // Zeros, denormals, unnormals, infinities, NaNs and the ends of the range against each other.
    static const unsigned short exps[] = {0, 1, 2, 0x3F, 0x40, 0x3FFE, 0x3FFF, 0x7FFC, 0x7FFD, 0x7FFE, 0x7FFF};
    for (u32 i = 0; i < sizeof exps / sizeof *exps; i++)
        for (u32 j = 0; j < sizeof exps / sizeof *exps; j++)
            for (u32 k = 0; k < 24; k++) {
                u64 x = next();
                u64 sa = (x & 1) ? 0 : sig_pattern(k % 9), sb = (x & 4) ? 0 : sig_pattern((k + 5) % 9);
                if (x & 0x10) sa &= 0x7FFFFFFFFFFFFFFFull;
                each(sa, (unsigned short)(exps[i] | ((x >> 1 & 1) << 15)), sb, (unsigned short)(exps[j] | ((x >> 3 & 1) << 15)));
            }
    // Products and sums near the top and the bottom of the range, and near cancellations.
    for (u32 i = 0; i < 14000; i++) {
        u64 x = next();
        u32 r = (u32)(x >> 24);
        unsigned short ea = (unsigned short)(1 + (u32)x % 0x7FFE), eb;
        switch ((x >> 20) & 3) {
        case 0: eb = (unsigned short)(0x3FFE + 0x3FFF - ea + r % 5 - 2); break;
        case 1: eb = (unsigned short)(0x3FFE + 1 - ea + r % 5); break;
        case 2: eb = (unsigned short)(ea - r % 72); break;
        default: eb = (unsigned short)(1 + r % 0x7FFE); break;
        }
        if (eb == 0 || eb >= 0x7FFF) eb = 0x3FFF;
        u64 sa = next() | 0x8000000000000000ull, sb = next() | 0x8000000000000000ull;
        if (x & 0x100) sb = sa ^ (next() & ((1ull << ((x >> 50) & 63)) - 1));
        each(sa, (unsigned short)(ea | ((x >> 40) & 0x8000)), sb, (unsigned short)(eb | ((x >> 41) & 0x8000)));
    }
    // Exponent differences of 71 to 140 and far beyond, where the smaller operand only rounds the larger one: a mixer
    // adding a tiny value to keep its filters off denormals.
    for (u32 d = 71; d <= 140; d++)
        for (u32 i = 0; i < 5; i++)
            for (u32 j = 0; j < 5; j++)
                for (u32 s = 0; s < 4; s++)
                    each(sig_pattern(i), (unsigned short)(0x3FFF | ((s & 1) << 15)), sig_pattern(j),
                         (unsigned short)((0x3FFF - d) | ((s & 2) << 14)));
    for (u32 i = 0; i < 1500; i++) {
        u64 x = next();
        u32 ea = 0x200 + (u32)x % 0x7C00, d = 64 + (u32)(x >> 20) % 0x180;
        u64 sa = next() | 0x8000000000000000ull, sb = next() | 0x8000000000000000ull;
        if (x & 0x100) sa = 0x8000000000000000ull;
        each(sa, (unsigned short)(ea | ((x >> 40) & 0x8000)), sb, (unsigned short)((ea - d) | ((x >> 41) & 0x8000)));
    }
}

// Precision control 0 (24 bits), 2 (53) and 3 (64), each with the four rounding controls; exceptions masked.
static const unsigned short control_words[] = {0x007F, 0x047F, 0x087F, 0x0C7F, 0x027F, 0x067F,
                                               0x0A7F, 0x0E7F, 0x037F, 0x077F, 0x0B7F, 0x0F7F};

#ifndef X87ARITH_CORPUS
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

// The six arithmetic flags, in patterns that put every one of them both set and clear.
static const u32 flag_patterns[] = {0x000, 0x8D5, 0x041, 0x880, 0x014, 0x8C1, 0x095};

static u32 pairs, results = 2166136261u, status = 2166136261u, kept, checked;

struct __attribute__((packed)) x80 {
    u32 lo, hi;
    unsigned short se;
};

static void each(u64 sa, unsigned short ea, u64 sb, unsigned short eb) {
    struct x80 a = {(u32)sa, (u32)(sa >> 32), ea}, b = {(u32)sb, (u32)(sb >> 32), eb};
    for (u32 c = 0; c < sizeof control_words / sizeof *control_words; c++) {
        unsigned short cw = control_words[c];
        u32 flags = flag_patterns[(pairs + c) % (sizeof flag_patterns / sizeof *flag_patterns)];
        struct x80 r[5];
        unsigned short sw[5];
        u32 after;
        __asm__ volatile(
            "fldcw %[cw]\n\t"
            "pushl %[flags]\n\t"
            "popfl\n\t"
            "fldt %[b]\n\t"
            "fldt %[a]\n\t"
            "fld %%st(0)\n\t"
            "fadd %%st(2), %%st\n\t"
            "fstpt 0(%[r])\n\t"
            "fnstsw 0(%[sw])\n\t"
            "fld %%st(0)\n\t"
            "fsub %%st(2), %%st\n\t"
            "fstpt 10(%[r])\n\t"
            "fnstsw 2(%[sw])\n\t"
            "fld %%st(0)\n\t"
            "fsubr %%st(2), %%st\n\t"
            "fstpt 20(%[r])\n\t"
            "fnstsw 4(%[sw])\n\t"
            "fld %%st(0)\n\t"
            "fmul %%st(2), %%st\n\t"
            "fstpt 30(%[r])\n\t"
            "fnstsw 6(%[sw])\n\t"
            "faddp\n\t"
            "fstpt 40(%[r])\n\t"
            "fnstsw 8(%[sw])\n\t"
            "pushfl\n\t"
            "popl %[after]\n\t"
            "fnclex\n\t"
            : [after] "=&r"(after)
            : [cw] "m"(cw), [flags] "r"(flags), [a] "m"(a), [b] "m"(b), [r] "r"(r), [sw] "r"(sw)
            : "memory", "cc");
        for (int i = 0; i < 5; i++) {
            results = (results ^ r[i].lo) * 16777619u;
            results = (results ^ r[i].hi) * 16777619u;
            results = (results ^ r[i].se) * 16777619u;
            status = (status ^ sw[i]) * 16777619u;
        }
        checked++;
        if ((after & 0x8D5) == flags) kept++;
    }
    pairs++;
}

void start(void) {
    u32 began = now_ms();
    corpus(each);
    u32 elapsed = now_ms() - began;
    unsigned short cw = 0x037F;
    __asm__ volatile("fldcw %0" : : "m"(cw));
    out("x87arith32: ");
    number(pairs);
    out(" pairs in ");
    number(elapsed);
    out(" ms, results ");
    hex(results);
    out(", status ");
    hex(status);
    out(", flags kept ");
    number(kept);
    out(" of ");
    number(checked);
    out("\n");
    sys(1, kept == checked ? 0 : 1, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
#endif
