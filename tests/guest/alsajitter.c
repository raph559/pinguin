// Static guest without libc: an ALSA writer whose wakeups come late, as a translated program's do. It asks for 48 kHz
// stereo with a buffer of 1024 frames (2 periods of 512, 21.3 ms), as Tomb Raider's SDL audio thread does, writes a
// period at a time for 3 s and, before one write in 8, sleeps 30 ms more: longer than its whole buffer. Each time the
// stream runs dry (a write refused with EPIPE) it prepares it again, as alsa-lib's callers do, and counts it.
// Prints "alsajitter: N times dry in M writes".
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

__asm__(".global _start\n_start: mov x0, sp\n b start\n");

static void put(const char *text) {
    long n = 0;
    while (text[n]) n++;
    sys6(64, 1, (long)text, n, 0, 0, 0);
}

static void put_number(unsigned long v) {
    char digits[24];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10); while (v /= 10);
    char text[24];
    for (int i = 0; i < n; i++) text[i] = digits[n - 1 - i];
    text[n] = 0;
    put(text);
}

static long ioctl_file(long fd, unsigned long request, void *arg) { return sys6(29, fd, (long)request, (long)arg, 0, 0, 0); }

static long now_ms(void) {
    long t[2];
    sys6(113, 1 /* CLOCK_MONOTONIC */, (long)t, 0, 0, 0, 0);
    return t[0] * 1000 + t[1] / 1000000;
}

static void sleep_ms(long ms) {
    long t[2] = {0, ms * 1000000};
    sys6(101, (long)t, 0, 0, 0, 0, 0);
}

static short period[512 * 2];

__attribute__((used, noreturn)) static void start(long *stack) {
    (void)stack;
    long pcm = sys6(56, -100, (long)"/dev/snd/pcmC0D0p", 2 /* O_RDWR */, 0, 0, 0);
    unsigned char hw[608];
    for (int i = 0; i < 608; i++) hw[i] = 0;
    for (int m = 0; m < 3; m++) *(unsigned *)(hw + 4 + m * 32) = 0xffffffffu;
    for (int k = 0; k < 12; k++) *(unsigned *)(hw + 260 + k * 12 + 4) = 0xffffffffu;
    unsigned *iv = (unsigned *)(hw + 260);  // CHANNELS 2, RATE 48000, PERIOD_SIZE 512, PERIODS 2
    iv[2 * 3] = iv[2 * 3 + 1] = 2;
    iv[3 * 3] = iv[3 * 3 + 1] = 48000;
    iv[5 * 3] = iv[5 * 3 + 1] = 512;
    iv[7 * 3] = iv[7 * 3 + 1] = 2;
    if (pcm < 0 || ioctl_file(pcm, 0xc2604111u /* HW_PARAMS */, hw) || ioctl_file(pcm, 0x00004140u /* PREPARE */, 0)) {
        put("alsajitter: FAIL could not set the stream up\n");
        sys6(94, 1, 0, 0, 0, 0, 0);
    }
    for (int i = 0; i < 512 * 2; i++) period[i] = (short)((i & 64) ? 3000 : -3000);
    unsigned long writes = 0, dry = 0;
    long until = now_ms() + 3000;
    while (now_ms() < until) {
        if (writes % 8 == 7) sleep_ms(30);
        // Field by field: an initializer holding an address would need a relocation, which nothing here applies.
        struct { long result; unsigned long buf; unsigned long frames; } x;
        x.result = 0;
        x.buf = (unsigned long)period;
        x.frames = 512;
        long r = ioctl_file(pcm, 0x40184150u /* WRITEI_FRAMES */, &x);
        writes++;
        if (r == -32) {  // EPIPE: ran dry
            dry++;
            ioctl_file(pcm, 0x00004140u /* PREPARE */, 0);
        }
    }
    put("alsajitter: ");
    put_number(dry);
    put(" times dry in ");
    put_number(writes);
    put(" writes\n");
    sys6(57, pcm, 0, 0, 0, 0, 0);
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
