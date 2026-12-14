// An i386 program (freestanding: raw int 0x80 system calls, no libc) that uses the controller as a 32-bit SDL does:
// how /dev/input/event0 describes itself, the events it reads (struct input_event is 16 bytes there, with a 32-bit
// timeval), and force feedback (struct ff_effect is 44 bytes there: the union's pointer is 4 bytes). The host test
// presses A, Back, Start and Guide and moves the left stick to 1000 (PINGUIN_TEST_DEVICES). Prints "ok ..." or
// "FAIL ..." for each check.
typedef unsigned int u32;

// clang fills the zeroed arrays and structures below with memset, which nothing provides without libc. The stores
// go through a volatile pointer, which clang does not turn back into a memset call.
void *memset(void *s, int c, unsigned n);
void *memset(void *s, int c, unsigned n) {
    volatile unsigned char *p = s;
    while (n--) *p++ = (unsigned char)c;
    return s;
}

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

static int failed;
static void check(const char *what, int ok) {
    out(ok ? "ok " : "FAIL ");
    out(what);
    out("\n");
    failed |= !ok;
}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

struct input_event32 {
    int seconds, microseconds;
    unsigned short type, code;
    int value;
};

struct ff_effect32 {
    unsigned short type;
    short id;
    unsigned short direction, button, interval, length, delay, pad;
    unsigned short strong, weak;
    unsigned char rest[24];
};

void start(void) {
    _Static_assert(sizeof(struct input_event32) == 16 && sizeof(struct ff_effect32) == 44, "i386 layouts");
    int pad = sys(5, (int)"/dev/input/event0", 0, 0);  // open
    check("event0 opens", pad >= 0);
    char name[64] = {0};
    unsigned short id[4] = {0};
    unsigned char keys[96] = {0};
    int axis[6] = {0};
    sys(54, pad, 0x80404506 /* EVIOCGNAME(64) */, (int)name);
    check("its name", same(name, "Microsoft X-Box 360 pad"));
    sys(54, pad, 0x80084502 /* EVIOCGID */, (int)id);
    check("its identifiers", id[1] == 0x045e && id[2] == 0x028e);
    sys(54, pad, 0x80604521 /* EVIOCGBIT(EV_KEY, 96) */, (int)keys);
    check("it has an A button", keys[0x130 / 8] & (1 << (0x130 % 8)));
    sys(54, pad, 0x80184540 /* EVIOCGABS(ABS_X) */, (int)axis);
    check("its stick range", axis[1] == -32768 && axis[2] == 32767);

    // Each read gives whole 16-byte events with the time in seconds and microseconds.
    int a = 0, x = 0, back = 0, start = 0, guide = 0, whole = 1, timed = 1;
    struct input_event32 events[4];
    for (int i = 0; i < 10000 && !(a && x && back && start && guide); i++) {
        int n = sys(3, pad, (int)events, sizeof(events));
        if (n <= 0) break;
        whole &= n % 16 == 0;
        for (int k = 0; k < n / 16; k++) {
            timed &= events[k].seconds > 1000000000 && events[k].microseconds >= 0 && events[k].microseconds < 1000000;
            a |= events[k].type == 1 && events[k].code == 0x130 && events[k].value == 1;
            x |= events[k].type == 3 && events[k].code == 0 && events[k].value == 1000;
            back |= events[k].type == 1 && events[k].code == 0x13a && events[k].value == 1;  // BTN_SELECT
            start |= events[k].type == 1 && events[k].code == 0x13b && events[k].value == 1;  // BTN_START
            guide |= events[k].type == 1 && events[k].code == 0x13c && events[k].value == 1;  // BTN_MODE
        }
    }
    check("events come whole, 16 bytes each", whole);
    check("their time is seconds and microseconds", timed);
    check("A pressed and the stick moved", a && x);
    check("Back, Start and Guide pressed", back && start && guide);

    // Force feedback as SDL drives xpad: upload a rumble effect, play it, and let it end by its length.
    struct ff_effect32 effect = {0};
    effect.type = 0x50;
    effect.id = -1;
    effect.length = 200;
    effect.strong = 40000;
    effect.weak = 20000;
    check("a rumble uploads", sys(54, pad, 0x402c4580 /* EVIOCSFF, 44 bytes */, (int)&effect) == 0 && effect.id == 0);
    effect.type = 0x52;  // constant force: xpad has none
    effect.id = -1;
    check("a constant force does not", sys(54, pad, 0x402c4580, (int)&effect) == -22);
    struct input_event32 play = {0, 0, 0x15, 0, 1};
    check("it plays", sys(4, pad, (int)&play, sizeof(play)) == sizeof(play));
    int nap[2] = {0, 400 * 1000 * 1000};
    sys(162, (int)nap, 0, 0);  // nanosleep, past its 200 ms
    check("an effect never uploaded is not removed", sys(54, pad, 0x40044581 /* EVIOCRMFF */, 1) == -22);
    check("it is removed", sys(54, pad, 0x40044581, 0) == 0);
    sys(6, pad, 0, 0);
    out(failed ? "evdev32: FAIL\n" : "evdev32: ok\n");
    sys(1, failed, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
