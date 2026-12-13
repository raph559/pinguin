// An i386 program (freestanding: raw int 0x80 system calls, no libc) that stores 80-bit x87 values as float and double
// (fst and fstp, m32 and m64) in every rounding mode and hashes what it gets: the stored bits, the status word after
// each store and the flags set before the stores, which an x87 store must leave alone. The values cover both signs,
// zeros, denormals and pseudo-denormals, unnormals, infinities, NaNs, the exponents where float and double run out,
// and every pattern of the mantissa bits the rounding reads, with the carries into the exponent. FEX stores the
// common ones without its softfloat call; the hashes must match what softfloat gives. Prints
// "x87store32: N values in T ms, stored 0x..., status 0x..., flags kept K of K".
typedef unsigned int u32;
typedef unsigned long long u64;

// The values, in order. A host program includes this file with X87STORE_CORPUS defined to compute the same
// stored-bits hash with softfloat.
static u64 rng = 0x9E3779B97F4A7C15ull;

static u64 next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static const unsigned short edge_exps[] = {
    0x0000, 0x0001, 0x0002, 0x3B00, 0x3BCC, 0x3BCD, 0x3C00, 0x3C01, 0x3C02, 0x3C03, 0x3F7F, 0x3F80, 0x3F81,
    0x3F82, 0x3FFF, 0x4000, 0x407B, 0x407C, 0x407D, 0x407E, 0x407F, 0x43FB, 0x43FC, 0x43FD, 0x43FE, 0x43FF,
    0x4400, 0x7FFE, 0x7FFF,
};

static const u64 his[] = {0x8000000000000000ull, 0xFFFFFFFFFFFFF000ull, 0xFFFFFF0000000000ull, 0x8000000000001000ull,
                          0x8000010000000000ull, 0xC000000000000000ull, 0, 0x4000000000000000ull};

static void corpus(void (*each)(u64 mant, unsigned short se)) {
    const u64 jams[] = {0, 1, 1ull << 32, 1ull << 16, 0x1FFFFFFFFull};
    for (u32 s = 0; s < 2; s++) {
        unsigned short one = (unsigned short)(0x3FFF | (s << 15));
        for (u32 hi = 0; hi < sizeof his / sizeof *his; hi++) {
            // Every pattern of the 12 bits double rounding reads.
            for (u64 low = 0; low < 4096; low++) each((his[hi] & ~0xFFFull) | low, one);
            // Float rounding reads bits 40..33 in full and the bits below as a sticky bit.
            for (u64 top = 0; top < 256; top++)
                for (u32 j = 0; j < 5; j++) each((his[hi] & ~0x1FFFFFFFFFFull) | (top << 33) | jams[j], one);
        }
        for (u32 e = 0; e < sizeof edge_exps / sizeof *edge_exps; e++) {
            unsigned short se = (unsigned short)(edge_exps[e] | (s << 15));
            for (u32 hi = 0; hi < sizeof his / sizeof *his; hi++) {
                for (u64 low = 0; low < 4096; low += 64) each((his[hi] & ~0xFFFull) | low | (low >> 6), se);
                for (u64 top = 0; top < 256; top += 17) each((his[hi] & ~0x1FFFFFFFFFFull) | (top << 33) | 1, se);
            }
            for (u32 i = 0; i < 64; i++) each(next(), se);
            for (u32 i = 0; i < 64; i++) each(next() | 0x8000000000000000ull, se);
        }
    }
    // Any sign and exponent, half of them with the integer bit clear.
    for (u32 i = 0; i < 60000; i++) {
        u64 x = next();
        each(next() | ((x & 0x10000) ? 0x8000000000000000ull : 0), (unsigned short)x);
    }
    // Exponents in and just past float's and double's ranges.
    for (u32 i = 0; i < 60000; i++) {
        u64 x = next();
        u32 r = (u32)(x >> 1) & 0x7FF;
        unsigned short e = (unsigned short)((x & 1) ? 0x3F60 + (r & 0xFF) + (r >> 8 & 0x3F) : 0x3BE0 + r);
        each(next() | 0x8000000000000000ull, (unsigned short)(e | ((x >> 20) & 0x8000)));
    }
}

#ifndef X87STORE_CORPUS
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

static u32 values, stored = 2166136261u, status = 2166136261u, kept, checked;

static void each(u64 mant, unsigned short se) {
    struct __attribute__((packed)) {
        u32 lo, hi;
        unsigned short se;
    } v = {(u32)mant, (u32)(mant >> 32), se};
    for (u32 rc = 0; rc < 4; rc++) {
        unsigned short cw = (unsigned short)(0x037F | (rc << 10));
        u32 flags = flag_patterns[(values + rc) % (sizeof flag_patterns / sizeof *flag_patterns)];
        u32 r[6];
        unsigned short sw[4];
        u32 after;
        __asm__ volatile(
            "fldcw %[cw]\n\t"
            "pushl %[flags]\n\t"
            "popfl\n\t"
            "fldt %[v]\n\t"
            "fsts 0(%[r])\n\t"
            "fnstsw 0(%[sw])\n\t"
            "fstl 4(%[r])\n\t"
            "fnstsw 2(%[sw])\n\t"
            "fstps 12(%[r])\n\t"
            "fnstsw 4(%[sw])\n\t"
            "fldt %[v]\n\t"
            "fstpl 16(%[r])\n\t"
            "fnstsw 6(%[sw])\n\t"
            "pushfl\n\t"
            "popl %[after]\n\t"
            "fnclex\n\t"
            : [after] "=&r"(after)
            : [cw] "m"(cw), [flags] "r"(flags), [v] "m"(v), [r] "r"(r), [sw] "r"(sw)
            : "memory", "cc");
        for (int i = 0; i < 6; i++) stored = (stored ^ r[i]) * 16777619u;
        for (int i = 0; i < 4; i++) status = (status ^ sw[i]) * 16777619u;
        checked++;
        if ((after & 0x8D5) == flags) kept++;
    }
    values++;
}

void start(void) {
    u32 began = now_ms();
    corpus(each);
    u32 elapsed = now_ms() - began;
    unsigned short cw = 0x037F;
    __asm__ volatile("fldcw %0" : : "m"(cw));
    out("x87store32: ");
    number(values);
    out(" values in ");
    number(elapsed);
    out(" ms, stored ");
    hex(stored);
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
