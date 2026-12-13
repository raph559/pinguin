// An i386 program (freestanding: raw int 0x80 system calls, no libc) that mixes audio as FMOD Ex does on 32-bit x86, with
// the x87 unit: for each voice and each sample, fld (m32), fmul (the voice's volume), fadd (what is mixed so far),
// fstp (m32), at the default control word (64-bit precision, as glibc starts a thread). Tomb Raider's mixer thread
// spent a whole core so and its stream ran dry. It mixes one second of 48 kHz stereo for 32 voices and prints how long
// that took (the share of a core it needs to keep up) and a checksum of the mix, which must not change when FEX
// computes faster: "x87mix32: 32 voices, 1002 ms of audio in N ms (P% of a core), sum 0x...".
typedef unsigned int u32;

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

enum { VOICES = 32, FRAMES = 1024, CHANNELS = 2, BLOCKS = 47 };  // 47 blocks of 1024 frames: ~1 s at 48 kHz

static float source[VOICES][FRAMES * CHANNELS];
static float volume[VOICES];
static float mix[FRAMES * CHANNELS];

// mix[i] += source[i] * volume, with the x87 unit, as a 32-bit compiler without SSE math writes it.
static void mix_voice(const float *src, const float *vol, float *dst, int count) {
    __asm__ volatile(
        "1:\n\t"
        "flds (%0)\n\t"
        "fmuls (%1)\n\t"
        "fadds (%2)\n\t"
        "fstps (%2)\n\t"
        "addl $4, %0\n\t"
        "addl $4, %2\n\t"
        "decl %3\n\t"
        "jnz 1b\n\t"
        : "+r"(src), "+r"(vol), "+r"(dst), "+r"(count)
        :
        : "memory", "cc");
}

void start(void) {
    // Sources and volumes from a fixed sequence: the same numbers on every run.
    u32 seed = 12345;
    for (int v = 0; v < VOICES; v++) {
        for (int i = 0; i < FRAMES * CHANNELS; i++) {
            seed = seed * 1664525u + 1013904223u;
            u32 bits = 0x3e800000u | (seed >> 9);  // [0.25, 0.5)
            if (seed & 0x100) bits |= 0x80000000u;
            __builtin_memcpy(&source[v][i], &bits, 4);
        }
        u32 bits = 0x3d000000u + (u32)v * 0x40000u;  // small volumes, all different
        __builtin_memcpy(&volume[v], &bits, 4);
    }
    u32 sum = 0;
    u32 began = now_ms();
    for (int block = 0; block < BLOCKS; block++) {
        for (int i = 0; i < FRAMES * CHANNELS; i++) mix[i] = 0;
        for (int v = 0; v < VOICES; v++) mix_voice(source[v], &volume[v], mix, FRAMES * CHANNELS);
        for (int i = 0; i < FRAMES * CHANNELS; i++) {
            u32 bits;
            __builtin_memcpy(&bits, &mix[i], 4);
            sum = (sum ^ bits) * 16777619u;
        }
    }
    u32 elapsed = now_ms() - began;
    u32 audio = BLOCKS * FRAMES * 1000u / 48000u;
    out("x87mix32: ");
    number(VOICES);
    out(" voices, ");
    number(audio);
    out(" ms of audio in ");
    number(elapsed);
    out(" ms (");
    number(elapsed * 100u / audio);
    out("% of a core), sum ");
    hex(sum);
    out("\n");
    sys(1, 0, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
