// Static guest without libc: two ALSA streams played at once, as Tomb Raider plays FMOD's and SDL's. One writes a
// 480 Hz sine as S16 at 48 kHz in periods of 1024 frames (4 of them buffered), the other a 750 Hz sine as float at
// 48 kHz in periods of 512 (2 buffered), starting 7 ms later; both are opened non-blocking and fed by one thread for
// 3 s, each write taking what fits, each sine going on where the last write left it. "alsamix loud" plays each at
// 0.8 of full scale, so that their sum goes past it; otherwise at 0.45. "alsamix resampled" plays the float stream at
// 44.1 kHz instead, a 735 Hz sine, which the host converts to 48 kHz.
// Prints "alsamix: N writes of S16 and M of float".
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

// sin(2 pi x) for x in [0, 1), within 1e-6: a Taylor series of 13 terms around the nearest quarter.
static double sine(double x) {
    double t = x * 6.283185307179586;
    if (t > 3.141592653589793) t -= 6.283185307179586;
    double term = t, sum = t;
    for (int k = 1; k < 13; k++) {
        term *= -t * t / ((2 * k) * (2 * k + 1));
        sum += term;
    }
    return sum;
}

static long open_stream(unsigned format, unsigned rate, unsigned period, unsigned periods) {
    long pcm = sys6(56, -100, (long)"/dev/snd/pcmC0D0p", 2 /* O_RDWR */ | 04000 /* O_NONBLOCK */, 0, 0, 0);
    unsigned char hw[608];
    for (int i = 0; i < 608; i++) hw[i] = 0;
    for (int m = 0; m < 3; m++) *(unsigned *)(hw + 4 + m * 32) = 0xffffffffu;
    *(unsigned *)(hw + 4 + 32) = 1u << format;  // FORMAT: S16_LE 2 or FLOAT_LE 14
    for (int k = 0; k < 12; k++) *(unsigned *)(hw + 260 + k * 12 + 4) = 0xffffffffu;
    unsigned *iv = (unsigned *)(hw + 260);  // CHANNELS 2, RATE, PERIOD_SIZE, PERIODS
    iv[2 * 3] = iv[2 * 3 + 1] = 2;
    iv[3 * 3] = iv[3 * 3 + 1] = rate;
    iv[5 * 3] = iv[5 * 3 + 1] = period;
    iv[7 * 3] = iv[7 * 3 + 1] = periods;
    if (pcm < 0 || ioctl_file(pcm, 0xc2604111u /* HW_PARAMS */, hw) || ioctl_file(pcm, 0x00004140u /* PREPARE */, 0)) {
        put("alsamix: FAIL could not set a stream up\n");
        sys6(94, 1, 0, 0, 0, 0, 0);
    }
    return pcm;
}

// One stream: its sine (a whole number of periods in `cycle` frames), how far into it the next frame is, and the frames
// of the period being written that are still to go.
struct feed {
    long pcm;
    int is_float;
    unsigned period, cycle, at, left;
    double level;
    unsigned long writes;
    short s16[1024 * 2];
    float f32[1024 * 2];
};

static void fill(struct feed *f) {
    for (unsigned i = 0; i < f->period; i++, f->at = (f->at + 1) % f->cycle) {
        double v = sine((double)f->at / f->cycle) * f->level;
        if (f->is_float) f->f32[2 * i] = f->f32[2 * i + 1] = (float)v;
        else f->s16[2 * i] = f->s16[2 * i + 1] = (short)(v * 32767.0);
    }
    f->left = f->period;
}

// Writes what fits of the period under way; a new period once it is all written.
static void feed(struct feed *f) {
    if (!f->left) fill(f);
    unsigned done = f->period - f->left;
    struct { long result; unsigned long buf; unsigned long frames; } x;
    x.result = 0;
    x.buf = f->is_float ? (unsigned long)(f->f32 + 2 * done) : (unsigned long)(f->s16 + 2 * done);
    x.frames = f->left;
    long r = ioctl_file(f->pcm, 0x40184150u /* WRITEI_FRAMES */, &x);
    if (r == -32) ioctl_file(f->pcm, 0x00004140u /* PREPARE */, 0);
    if (r == 0 && x.result > 0) {
        f->left -= (unsigned)x.result;
        f->writes++;
    }
}

static struct feed feeds[2];

__attribute__((used, noreturn)) static void start(long *stack) {
    int argc = (int)stack[0];
    const char *mode = argc > 1 ? (const char *)stack[2] : "";
    double level = mode[0] == 'l' ? 0.8 : 0.45;
    struct feed *a = &feeds[0], *b = &feeds[1];
    a->is_float = 0, a->period = 1024, a->cycle = 100, a->level = level;  // 480 Hz
    b->is_float = 1, b->period = 512, b->cycle = 64, b->level = level;    // 750 Hz
    unsigned rate = 48000;
    if (mode[0] == 'r') rate = 44100, b->cycle = 60;                      // 735 Hz
    a->pcm = open_stream(2, 48000, 1024, 4);
    b->pcm = open_stream(14, rate, 512, 2);
    long began = now_ms();
    while (now_ms() - began < 3000) {
        feed(a);
        if (now_ms() - began >= 7) feed(b);
        sleep_ms(1);
    }
    // Closed as they are: draining one would leave the other unfed, and the end is not what is looked at.
    for (int i = 0; i < 2; i++) sys6(57, feeds[i].pcm, 0, 0, 0, 0, 0);
    put("alsamix: ");
    put_number(a->writes);
    put(" writes of S16 and ");
    put_number(b->writes);
    put(" of float\n");
    // The host's mixer says how the mix went at its next tick once nothing plays (5 to 20 ms later): an exit right
    // away ends the host first (natively, without qemu, it did).
    sleep_ms(50);
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
