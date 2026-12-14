// An i386 program (freestanding: raw int 0x80 system calls, no libc) that stores 80-bit x87 values as integers, as a
// mixer writes its 16-bit samples (fist and fistp to m16, fistp to m32, fisttp to m16), under every rounding control,
// and hashes what it gets: the integers stored and the invalid flag in each status word. The values cover every
// integer and half-integer near zero and near the ends of the 16-bit range, values just under and over them, tiny
// values, zeros of both signs, denormals, pseudo-denormals, unnormals, infinities and NaNs. FEX converts the common
// ones without its softfloat call; the hashes must match what the softfloat-only build gives. Prints
// "x87fist32: N values in T ms, stored 0x..., status 0x...".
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

static u64 rng = 0x9E3779B97F4A7C15ull;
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

static u32 values, stored = 2166136261u, status = 2166136261u;

static void each(u64 sig, unsigned short se) {
    struct x80 v = {(u32)sig, (u32)(sig >> 32), se};
    static const unsigned short control_words[] = {0x037F, 0x077F, 0x0B7F, 0x0F7F};
    for (u32 c = 0; c < 4; c++) {
        unsigned short cw = control_words[c], sw[4], i16[3];
        u32 i32;
        __asm__ volatile(
            "fldcw %[cw]\n\t"
            "fldt %[v]\n\t"
            "fists 0(%[i16])\n\t"
            "fnstsw 0(%[sw])\n\t"
            "fnclex\n\t"
            "fld %%st(0)\n\t"
            "fistps 2(%[i16])\n\t"
            "fnstsw 2(%[sw])\n\t"
            "fnclex\n\t"
            "fld %%st(0)\n\t"
            "fistpl 0(%[i32])\n\t"
            "fnstsw 4(%[sw])\n\t"
            "fnclex\n\t"
            "fisttps 4(%[i16])\n\t"
            "fnstsw 6(%[sw])\n\t"
            "fnclex\n\t"
            :
            : [cw] "m"(cw), [v] "m"(v), [i16] "r"(i16), [i32] "r"(&i32), [sw] "r"(sw)
            : "memory", "cc");
        for (int i = 0; i < 3; i++) stored = (stored ^ i16[i]) * 16777619u;
        stored = (stored ^ i32) * 16777619u;
        for (int i = 0; i < 4; i++) status = (status ^ (sw[i] & 0x0001u)) * 16777619u;  // invalid
    }
    values++;
}

// n + f/8 as an 80-bit value, n of 0 to 2^20 and f of 0 to 7, of either sign.
static void around(u32 n, u32 eighths, unsigned short sign) {
    u64 v = ((u64)n << 3) | eighths;  // the value in eighths
    if (!v) {
        each(0, sign);
        return;
    }
    int top = 63 - __builtin_clzll(v);
    u64 sig = v << (63 - top);
    unsigned short exp = (unsigned short)(0x3FFF + top - 3);
    each(sig, (unsigned short)(exp | sign));
    each(sig + 1, (unsigned short)(exp | sign));  // just over in magnitude
    each(sig - 1 < 0x8000000000000000ull ? sig : sig - 1, (unsigned short)(exp | sign));  // just under
}

void start(void) {
    u32 began = now_ms();
    for (u32 s = 0; s < 2; s++) {
        unsigned short sign = (unsigned short)(s << 15);
        // Every integer and quarter step near zero, near 2^15 and near 2^16.
        for (u32 n = 0; n < 40; n++)
            for (u32 f = 0; f < 8; f += 2) around(n, f, sign);
        for (u32 n = 32700; n < 32800; n++)
            for (u32 f = 0; f < 8; f += 2) around(n, f, sign);
        for (u32 n = 65500; n < 65560; n++)
            for (u32 f = 0; f < 8; f += 4) around(n, f, sign);
        // Samples as a mixer makes them: anywhere in the 16-bit range and a little past it.
        for (u32 i = 0; i < 6000; i++) {
            u64 x = next();
            around((u32)x % 40000, (u32)(x >> 32) & 7, sign);
        }
        // Tiny values, zeros, denormals, pseudo-denormals, unnormals, infinities and NaNs.
        static const u64 sigs[] = {0, 1, 0x4000000000000000ull, 0x8000000000000000ull, 0xC000000000000001ull,
                                   0xFFFFFFFFFFFFFFFFull};
        static const unsigned short exps[] = {0, 1, 0x3FBF, 0x3FFD, 0x3FFE, 0x400E, 0x401D, 0x401E, 0x403E, 0x7FFE, 0x7FFF};
        for (u32 i = 0; i < sizeof sigs / sizeof *sigs; i++)
            for (u32 j = 0; j < sizeof exps / sizeof *exps; j++) each(sigs[i], (unsigned short)(exps[j] | sign));
        for (u32 i = 0; i < 2000; i++) {
            u64 x = next();
            each(next() & ((x & 1) ? ~0ull : 0x7FFFFFFFFFFFFFFFull), (unsigned short)((u32)(x >> 8) % 0x8000 | sign));
        }
    }
    u32 elapsed = now_ms() - began;
    unsigned short cw = 0x037F;
    __asm__ volatile("fldcw %0" : : "m"(cw));
    out("x87fist32: ");
    number(values);
    out(" values in ");
    number(elapsed);
    out(" ms, stored ");
    hex(stored);
    out(", status ");
    hex(status);
    out("\n");
    sys(1, 0, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
