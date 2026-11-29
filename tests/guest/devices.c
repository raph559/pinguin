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
    sys6(94, failed, 0, 0, 0, 0, 0);
    for (;;) {}
}
