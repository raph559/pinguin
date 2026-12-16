// Two fork children rewrite x86 code in one 4 KiB page and run it, over and over, while they take turns with the
// memory (family mode, core/family.c); each also writes a 4 KiB data page beside it, in the same 16 KiB host page, as
// V8's code and data sit in a renderer. FEX write-protects the code page to see it rewritten, and the layer keeps that
// host page unwritable for it while the data page's writes are made for it. Each child must run what it last wrote:
// Garry's Mod's Awesomium renderers on an iPad ran old code, then crashed, once a sibling was forked beside them.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void say(const char *s) {
    int n = 0;
    while (s[n]) n++;
    call(4, 1, (int)s, n);
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

static char *text(char *at, const char *s) {
    while (*s) *at++ = *s++;
    return at;
}

static char *number(char *at, unsigned v) {
    char digits[12];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10); while (v /= 10);
    while (n) *at++ = digits[--n];
    return at;
}

enum { ROUNDS = 3000, PAGE = 4096, HOST_PAGE = 16384 };

typedef int (*code_fn)(void);

static void write_code(volatile unsigned char *code, unsigned value) {
    code[0] = 0xb8;  // mov eax, imm32
    code[1] = (unsigned char)value;
    code[2] = (unsigned char)(value >> 8);
    code[3] = (unsigned char)(value >> 16);
    code[4] = (unsigned char)(value >> 24);
    code[5] = 0xc3;  // ret
}

// Rewrites and runs the code ROUNDS times; returns how many runs gave an older value, and where the first one was.
static unsigned rewrite_and_run(volatile unsigned char *code, volatile unsigned *data, unsigned salt, unsigned *first) {
    unsigned stale = 0;
    *first = 0;
    for (unsigned i = 1; i <= ROUNDS; i++) {
        unsigned want = salt | i;
        write_code(code, want);
        data[(i * 7) % (PAGE / 4)] = want;  // the data page beside it, in the same host page
        unsigned got = (unsigned)((code_fn)(unsigned long)code)();
        if (got != want && !stale++) *first = i;
    }
    for (unsigned i = 1; i <= ROUNDS; i++)
        if (data[(i * 7) % (PAGE / 4)] >> 24 != salt >> 24) return stale + 1000000;  // the data page is the child's own
    return stale;
}

void _start(void) {
    int args[] = {0, 4 * HOST_PAGE, 7, 0x22, -1, 0};  // rwx, private anonymous
    int r = call(90, (int)args, 0, 0);
    if ((unsigned)r >= (unsigned)-4095) done(2);
    unsigned base = ((unsigned)r + HOST_PAGE - 1) & ~(unsigned)(HOST_PAGE - 1);
    volatile unsigned char *code = (volatile unsigned char *)base;
    volatile unsigned *data = (volatile unsigned *)(base + PAGE);
    if (call(125, (int)(base + PAGE), PAGE, 3)) done(3);  // the data page: read and write, not code
    write_code(code, 7);
    if (((code_fn)(unsigned long)code)() != 7) done(4);  // FEX has translated it: the page is watched
    int pid[2];
    for (int k = 0; k < 2; k++) {
        pid[k] = call(2, 0, 0, 0);
        if (pid[k] < 0) done(5);
        if (!pid[k]) {
            unsigned first;
            unsigned stale = rewrite_and_run(code, data, (unsigned)(k + 1) << 24, &first);
            char line[96];
            char *at = text(line, "smcfamily32: child ");
            *at++ = (char)('0' + k);
            if (stale) {
                at = number(text(at, " ran older code "), stale);
                at = number(text(at, " times, first at round "), first);
                *at++ = '\n';
            } else {
                at = text(at, " ran what it wrote every time\n");
            }
            *at = 0;
            say(line);
            done(stale ? 10 : 0);
        }
    }
    int bad = 0;
    for (int k = 0; k < 2; k++) {
        int status = -1;
        if (call(7, pid[k], (int)&status, 0) != pid[k] || status) bad = 1;
    }
    if (code[0] != 0xb8 || code[1] != 7) bad = 1;  // the parent's own code page
    say(bad ? "smcfamily32: failed\n" : "smcfamily32: ok\n");
    done(bad);
}
