// An i386 program (freestanding: raw int 0x80 system calls, no libc) that plays through the card with the requests a
// 32-bit alsa-lib makes, in their 32-bit layouts (the kernel's sound/core/pcm_compat.c): HW_REFINE and HW_PARAMS,
// SW_PARAMS, PREPARE, WRITEI_FRAMES, SYNC_PTR, STATUS, DELAY, CHANNEL_INFO, REWIND, and the control's ELEM_LIST.
// Garry's Mod had no sound: SYNC_PTR in its 32-bit size was refused (ENOTTY), and SDL gave the device up.
// Prints "alsa32: ok" when every request is answered as on Linux, else "alsa32: <step> <value>" for each that is not.
// "alsa32 play" instead writes for 10 s as an ALSA program driven by poll() does (a period of 1024 frames whenever the
// card has room for one, a buffer of 4096), and says how much was played against the clock and how often it ran dry.
typedef unsigned int u32;
typedef unsigned short u16;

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

static int bad;

static void report(const char *step, u32 value) {
    bad++;
    out("alsa32: ");
    out(step);
    out(" ");
    number(value);
    out("\n");
}

static void zero(void *p, int n) {
    for (int i = 0; i < n; i++) ((unsigned char *)p)[i] = 0;
}

#define IOC(dir, type, nr, size) (((u32)(dir) << 30) | ((u32)(size) << 16) | ((u32)(type) << 8) | (nr))

// struct snd_pcm_hw_params in its i386 layout: 604 bytes, fifo_size a 32-bit word at 536.
struct hw_params32 {
    u32 flags;
    u32 masks[3][8];
    u32 mres[5][8];
    struct { u32 min, max, flags; } intervals[12];
    u32 ires[9][3];
    u32 rmask, cmask, info, msbits, rate_num, rate_den, fifo_size;
    unsigned char reserved[64];
};
enum { CHANNELS = 2, RATE = 3, PERIOD_SIZE = 5, BUFFER_SIZE = 9 };

struct sw_params32 {
    int tstamp_mode;
    u32 period_step, sleep_min, avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size,
        boundary, proto, tstamp_type;
    unsigned char reserved[56];
};
struct status32 {
    int state, trigger_sec, trigger_nsec, tstamp_sec, tstamp_nsec;
    u32 appl_ptr, hw_ptr;
    int delay;
    u32 avail, avail_max, overrange;
    int suspended_state;
    u32 audio_tstamp_data;
    int audio_tstamp_sec, audio_tstamp_nsec, driver_tstamp_sec, driver_tstamp_nsec;
    u32 audio_tstamp_accuracy;
    unsigned char reserved[36];
};
struct sync_ptr32 {
    u32 flags;
    union { struct { int state, pad1; u32 hw_ptr; int rest[5]; } status; unsigned char reserved[64]; } s;
    union { struct { u32 appl_ptr, avail_min; } control; unsigned char reserved[64]; } c;
};
struct xferi32 { int result; u32 buf, frames; };
struct channel_info32 { u32 channel, offset, first, step; };
struct elem_list32 { u32 offset, space, used, count, pids; unsigned char reserved[52]; };

static struct hw_params32 hw;
static short silence[4096 * 2];

static void any(struct hw_params32 *p) {
    zero(p, sizeof(*p));
    for (int m = 0; m < 3; m++)
        for (int w = 0; w < 8; w++) p->masks[m][w] = ~0u;
    for (int i = 0; i < 12; i++) p->intervals[i].max = ~0u;
    p->rmask = p->info = ~0u;
}

static void exactly(struct hw_params32 *p, int which, u32 value) {
    p->intervals[which].min = p->intervals[which].max = value;
}

static int ioctl(int fd, u32 request, void *arg, const char *step) {
    int r = sys(54, fd, (int)request, (int)arg);
    if (r < 0) report(step, (u32)-r);
    return r;
}

static u32 now_ms(void) {
    int ts[2] = {0, 0};
    sys(265, 1, (int)ts, 0);  // clock_gettime(CLOCK_MONOTONIC), 32-bit timespec
    return (u32)ts[0] * 1000u + (u32)ts[1] / 1000000u;
}

// Ten seconds of periods, each written once poll() says the card has room for one.
static void play(int fd) {
    struct xferi32 x;
    int xruns = 0;
    u32 written = 0;
    for (int i = 0; i < 4; i++) {  // the buffer filled first
        x = (struct xferi32){0, (u32)silence, 1024};
        if (ioctl(fd, IOC(1, 'A', 0x50, sizeof(x)), &x, "WRITEI_FRAMES") == 0) written += x.result;
    }
    u32 began = now_ms();
    while (now_ms() - began < 10000) {
        struct { int fd; short events, revents; } ready = {fd, 4, 0};  // POLLOUT
        int r = sys(168, (int)&ready, 1, 1000);
        if (r <= 0) {
            report("poll", (u32)-r);
            break;
        }
        x = (struct xferi32){0, (u32)silence, 1024};
        r = sys(54, fd, (int)IOC(1, 'A', 0x50, sizeof(x)), (int)&x);
        if (r == -32) {  // EPIPE: ran dry
            xruns++;
            ioctl(fd, IOC(0, 'A', 0x40, 0), 0, "PREPARE");
            continue;
        }
        if (r < 0) {
            report("WRITEI_FRAMES", (u32)-r);
            break;
        }
        written += x.result;
    }
    u32 elapsed = now_ms() - began;
    int delay = 0;
    ioctl(fd, IOC(2, 'A', 0x21, 4), &delay, "DELAY");
    u32 played = written - (u32)delay, expected = elapsed * 48;  // 48 frames a millisecond
    out("alsa32: played ");
    number(played);
    out(" frames in ");
    number(elapsed);
    out(" ms (");
    number(expected);
    out(" in real time), ");
    number((u32)xruns);
    out(" times dry\n");
    if (xruns) report("ran dry", (u32)xruns);
    if (played + 2048 < expected || played > expected + 2048) report("played, not in real time", played);
}

void start(int *stack) {
    const char *mode = stack[0] > 1 ? (const char *)stack[2] : "";
    int playing = mode[0] == 'p';
    if (sizeof(struct hw_params32) != 604 || sizeof(struct sw_params32) != 104 || sizeof(struct status32) != 108 ||
        sizeof(struct sync_ptr32) != 132 || sizeof(struct xferi32) != 12 || sizeof(struct channel_info32) != 16)
        report("layout", 0);
    int fd = sys(5, (int)"/dev/snd/pcmC0D0p", 2, 0);  // open, O_RDWR
    if (fd < 0) {
        report("open", (u32)-fd);
        out("alsa32: done\n");
        sys(1, 1, 0, 0);
    }
    any(&hw);
    ioctl(fd, IOC(3, 'A', 0x10, sizeof(hw)), &hw, "HW_REFINE");
    any(&hw);
    hw.masks[0][0] = 1u << 3;  // RW_INTERLEAVED
    hw.masks[1][0] = 1u << 2;  // S16_LE
    hw.masks[2][0] = 1u;       // standard subformat
    exactly(&hw, CHANNELS, 2);
    exactly(&hw, RATE, 48000);
    exactly(&hw, PERIOD_SIZE, 1024);
    exactly(&hw, BUFFER_SIZE, 4096);
    if (ioctl(fd, IOC(3, 'A', 0x11, sizeof(hw)), &hw, "HW_PARAMS") == 0 &&
        (hw.intervals[CHANNELS].min != 2 || hw.intervals[RATE].min != 48000 || hw.intervals[BUFFER_SIZE].min != 4096))
        report("HW_PARAMS values, rate", hw.intervals[RATE].min);
    struct sw_params32 sw;
    zero(&sw, sizeof(sw));
    sw.period_step = sw.xfer_align = 1;
    sw.avail_min = 1024;
    sw.start_threshold = sw.stop_threshold = 4096;
    sw.boundary = 4096u << 18;
    ioctl(fd, IOC(3, 'A', 0x13, sizeof(sw)), &sw, "SW_PARAMS");
    ioctl(fd, IOC(0, 'A', 0x40, 0), 0, "PREPARE");
    if (playing) {
        play(fd);
        out(bad ? "alsa32: done\n" : "alsa32: ok\n");
        sys(1, bad ? 1 : 0, 0, 0);
    }
    struct xferi32 x = {0, (u32)silence, 1024};
    if (ioctl(fd, IOC(1, 'A', 0x50, sizeof(x)), &x, "WRITEI_FRAMES") == 0 && x.result != 1024)
        report("WRITEI_FRAMES result", (u32)x.result);
    struct sync_ptr32 sp;
    zero(&sp, sizeof(sp));
    sp.flags = 2 | 4;  // the card's appl_ptr and avail_min
    if (ioctl(fd, IOC(3, 'A', 0x23, sizeof(sp)), &sp, "SYNC_PTR") == 0) {
        if (sp.s.status.state != 2) report("SYNC_PTR state", (u32)sp.s.status.state);  // prepared
        if (sp.c.control.appl_ptr != 1024) report("SYNC_PTR appl_ptr", sp.c.control.appl_ptr);
        if (sp.c.control.avail_min != 1024) report("SYNC_PTR avail_min", sp.c.control.avail_min);
    }
    struct status32 st;
    zero(&st, sizeof(st));
    if (ioctl(fd, IOC(2, 'A', 0x20, sizeof(st)), &st, "STATUS") == 0) {
        if (st.state != 2) report("STATUS state", (u32)st.state);
        if (st.appl_ptr != 1024) report("STATUS appl_ptr", st.appl_ptr);
        if (st.avail != 3072) report("STATUS avail", st.avail);
    }
    int delay = -1;
    if (ioctl(fd, IOC(2, 'A', 0x21, 4), &delay, "DELAY") == 0 && delay != 1024) report("DELAY", (u32)delay);
    struct channel_info32 ci = {1, ~0u, 0, 0};
    if (ioctl(fd, IOC(2, 'A', 0x32, sizeof(ci)), &ci, "CHANNEL_INFO") == 0 && (ci.first != 16 || ci.step != 32))
        report("CHANNEL_INFO first", ci.first);
    u32 frames = 512;
    if (ioctl(fd, IOC(1, 'A', 0x46, 4), &frames, "REWIND") == 0 && frames != 0) report("REWIND", frames);
    ioctl(fd, IOC(0, 'A', 0x43, 0), 0, "DROP");
    sys(6, fd, 0, 0);
    int control = sys(5, (int)"/dev/snd/controlC0", 2, 0);
    if (control < 0) {
        report("open control", (u32)-control);
    } else {
        struct elem_list32 l;
        zero(&l, sizeof(l));
        l.used = l.count = 7;
        if (ioctl(control, IOC(3, 'U', 0x10, 72), &l, "ELEM_LIST") == 0 && (l.used || l.count))
            report("ELEM_LIST count", l.count);
        sys(6, control, 0, 0);
    }
    out(bad ? "alsa32: done\n" : "alsa32: ok\n");
    sys(1, bad ? 1 : 0, 0, 0);
    for (;;) {}
}

// start gets the stack the kernel entered with: argc, then argv.
__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tmov %esp, %eax\n\tand $-16, %esp\n\tsub $12, %esp\n\tpush %eax\n"
        "\tcall start\n");
