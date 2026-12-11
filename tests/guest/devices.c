// Static guest without libc: finds the virtual controller as SDL does, checks how it describes itself, reads the
// state the host test sends, and writes to the audio device. Prints what it found; exits 0 when all of it is right.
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

static int same(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static int failed;
static void check(const char *what, int ok) {
    put(ok ? "ok " : "FAIL ");
    put(what);
    put("\n");
    failed |= !ok;
}

static long open_file(const char *path, int flags) { return sys6(56, -100, (long)path, flags, 0, 0, 0); }
static long ioctl_file(long fd, unsigned long request, void *arg) { return sys6(29, fd, (long)request, (long)arg, 0, 0, 0); }

static unsigned char buffer[4096];

__attribute__((used, noreturn)) static void start(long *stack) {
    long dir = open_file("/dev/input", 00 | 040000 /* O_DIRECTORY */);
    int listed = 0;
    for (long n; dir >= 0 && (n = sys6(61, dir, (long)buffer, sizeof(buffer), 0, 0, 0)) > 0;)
        for (long at = 0; at < n;) {
            unsigned short length = *(unsigned short *)(buffer + at + 16);
            listed |= same((const char *)buffer + at + 19, "event0");
            at += length;
        }
    check("/dev/input lists event0", listed);

    struct { unsigned long dev, ino; unsigned mode; char rest[200]; } st;
    check("event0 is a character device",
          sys6(79, -100, (long)"/dev/input/event0", (long)&st, 0, 0, 0) == 0 && (st.mode & 0170000) == 0020000);

    long pad = open_file("/dev/input/event0", 0);
    char name[64] = {0};
    unsigned short id[4] = {0};
    unsigned char keys[96] = {0};
    int axis[6] = {0};
    check("event0 opens", pad >= 0);
    ioctl_file(pad, 0x80404506 /* EVIOCGNAME(64) */, name);
    check("its name", same(name, "Microsoft X-Box 360 pad"));
    ioctl_file(pad, 0x80084502 /* EVIOCGID */, id);
    check("its identifiers", id[1] == 0x045e && id[2] == 0x028e);
    ioctl_file(pad, 0x80604521 /* EVIOCGBIT(EV_KEY, 96) */, keys);
    check("it has an A button", keys[0x130 / 8] & (1 << (0x130 % 8)));
    ioctl_file(pad, 0x80184540 /* EVIOCGABS(ABS_X) */, axis);
    check("its stick range", axis[1] == -32768 && axis[2] == 32767);

    int a = 0, x = 0;
    struct { long s, us; unsigned short type, code; int value; } event;
    for (int i = 0; i < 10000 && !(a && x); i++) {
        if (sys6(63, pad, (long)&event, sizeof(event), 0, 0, 0) != sizeof(event)) break;
        a |= event.type == 1 && event.code == 0x130 && event.value == 1;
        x |= event.type == 3 && event.code == 0 && event.value == 1000;
    }
    check("A pressed and the stick moved", a && x);

    // Force feedback as SDL drives xpad: upload a rumble effect, play it, and let it end by its length.
    unsigned char ff[16] = {0};
    ioctl_file(pad, 0x80104535 /* EVIOCGBIT(EV_FF, 16) */, ff);
    check("it rumbles", (ff[0x50 / 8] & (1 << (0x50 % 8))) && (ff[0x60 / 8] & (1 << (0x60 % 8))));
    int slots = 0;
    ioctl_file(pad, 0x80044584 /* EVIOCGEFFECTS */, &slots);
    check("16 effects at once", slots == 16);
    struct { unsigned short type; short id; unsigned short direction, button, interval, length, delay, pad;
             unsigned short strong, weak; unsigned char rest[28]; } effect = {0};
    effect.type = 0x50;
    effect.id = -1;
    effect.length = 200;
    effect.strong = 40000;
    effect.weak = 20000;
    check("a rumble uploads", ioctl_file(pad, 0x40304580 /* EVIOCSFF */, &effect) == 0 && effect.id == 0);
    effect.type = 0x52;  // constant force: xpad has none
    effect.id = -1;
    check("a constant force does not", ioctl_file(pad, 0x40304580, &effect) == -22);
    struct { long s, us; unsigned short type, code; int value; } play = {0, 0, 0x15, 0, 1};
    check("it plays", sys6(64, pad, (long)&play, sizeof(play), 0, 0, 0) == sizeof(play));
    struct { long s, ns; } nap = {0, 400 * 1000 * 1000};
    sys6(101, (long)&nap, 0, 0, 0, 0, 0);  // past its 200 ms
    check("an effect never uploaded is not removed", ioctl_file(pad, 0x40044581 /* EVIOCRMFF */, (void *)1) == -22);
    check("it is removed", ioctl_file(pad, 0x40044581, (void *)0) == 0);

    long audio = open_file("/dev/pinguin-audio", 1 /* O_WRONLY */ | 0100 /* O_CREAT */ | 01000 /* O_TRUNC */);
    check("the audio device opens as ALSA opens a file", audio >= 0);
    for (int i = 0; i < (int)sizeof(buffer); i++) buffer[i] = (unsigned char)i;
    long written = 0;
    for (int k = 0; k < 16; k++) {
        long done = 0;
        while (done < (long)sizeof(buffer)) {
            long n = sys6(64, audio, (long)(buffer + done), sizeof(buffer) - done, 0, 0, 0);
            if (n <= 0) break;
            done += n;
        }
        written += done;
    }
    check("64 KiB of audio written", written == 16 * sizeof(buffer));
    sys6(57, audio, 0, 0, 0, 0, 0);

    // ALSA control and concurrent multi-stream playback (/dev/snd/controlC0 + two /dev/snd/pcmC0D0p handles).
    long ctl = open_file("/dev/snd/controlC0", 2 /* O_RDWR */);
    check("ALSA controlC0 opens", ctl >= 0);
    int ctl_ver = 0;
    check("ALSA controlC0 protocol version", ctl >= 0 && ioctl_file(ctl, 0x80045500u /* SNDRV_CTL_IOCTL_PVERSION */, &ctl_ver) == 0 && ctl_ver > 0);
    unsigned char pcm_info[288] = {0};
    check("ALSA controlC0 pcm_info reports multi-stream subdevices",
          ctl >= 0 && ioctl_file(ctl, 0xc1205531u /* SNDRV_CTL_IOCTL_PCM_INFO */, pcm_info) == 0 &&
              *(unsigned *)(pcm_info + 200) >= 2 /* subdevices_count */);

    long pcm1 = open_file("/dev/snd/pcmC0D0p", 2 /* O_RDWR */);
    long pcm2 = open_file("/dev/snd/pcmC0D0p", 2 /* O_RDWR */);
    check("two ALSA playback streams open concurrently without EBUSY", pcm1 >= 0 && pcm2 >= 0);

    // Configure both streams via HW_PARAMS for 48 kHz stereo S16_LE (period 1024, 4 periods = 4096 frames).
    unsigned char hw1[608], hw2[608];
    for (int i = 0; i < 608; i++) hw1[i] = hw2[i] = 0;
    for (int m = 0; m < 3; m++) *(unsigned *)(hw1 + 4 + m * 32) = *(unsigned *)(hw2 + 4 + m * 32) = 0xffffffffu;
    for (int k = 0; k < 12; k++) {
        *(unsigned *)(hw1 + 260 + k * 12 + 4) = 0xffffffffu;
        *(unsigned *)(hw2 + 260 + k * 12 + 4) = 0xffffffffu;
    }
    // Pin CHANNELS(2)=2, RATE(3)=48000, PERIOD_SIZE(5)=1024, PERIODS(7)=4.
    unsigned *iv1 = (unsigned *)(hw1 + 260), *iv2 = (unsigned *)(hw2 + 260);
    iv1[2 * 3] = iv1[2 * 3 + 1] = iv2[2 * 3] = iv2[2 * 3 + 1] = 2;
    iv1[3 * 3] = iv1[3 * 3 + 1] = iv2[3 * 3] = iv2[3 * 3 + 1] = 48000;
    iv1[5 * 3] = iv1[5 * 3 + 1] = iv2[5 * 3] = iv2[5 * 3 + 1] = 1024;
    iv1[7 * 3] = iv1[7 * 3 + 1] = iv2[7 * 3] = iv2[7 * 3 + 1] = 4;
    check("stream 1 hw_params + prepare",
          pcm1 >= 0 && ioctl_file(pcm1, 0xc2604111u /* HW_PARAMS */, hw1) == 0 &&
              ioctl_file(pcm1, 0x00004140u /* PREPARE */, 0) == 0);
    check("stream 2 hw_params + prepare",
          pcm2 >= 0 && ioctl_file(pcm2, 0xc2604111u /* HW_PARAMS */, hw2) == 0 &&
              ioctl_file(pcm2, 0x00004140u /* PREPARE */, 0) == 0);

    // As Linux: a prepared playback stream with nothing written does not start (EPIPE) and stays prepared.
    check("start with nothing queued answers EPIPE", pcm1 >= 0 && ioctl_file(pcm1, 0x00004142u /* START */, 0) == -32);
    long delay = -1;  // DELAY answers EPIPE once a stream ran dry: 0 frames and no error means still prepared
    check("and stays prepared, nothing queued",
          pcm1 >= 0 && ioctl_file(pcm1, 0x80084121u /* DELAY */, &delay) == 0 && delay == 0);

    static short tone1[256], tone2[256];
    for (int i = 0; i < 256; i++) { tone1[i] = 1000; tone2[i] = 2000; }
    struct { long result; unsigned long buf; unsigned long frames; } x1, x2;
    x1.result = 0; x1.buf = (unsigned long)tone1; x1.frames = 64;
    x2.result = 0; x2.buf = (unsigned long)tone2; x2.frames = 64;
    check("both concurrent ALSA streams write frames",
          pcm1 >= 0 && pcm2 >= 0 &&
              ioctl_file(pcm1, 0x40184150u /* WRITEI_FRAMES */, &x1) == 0 && x1.result == 64 &&
              ioctl_file(pcm2, 0x40184150u /* WRITEI_FRAMES */, &x2) == 0 && x2.result == 64);

    if (pcm1 >= 0) sys6(57, pcm1, 0, 0, 0, 0, 0);
    if (pcm2 >= 0) sys6(57, pcm2, 0, 0, 0, 0, 0);
    if (ctl >= 0) sys6(57, ctl, 0, 0, 0, 0, 0);
    sys6(94, failed, 0, 0, 0, 0, 0);
    for (;;) {}
}
