// A parent and two fork children of a 32-bit program map, fill, check, protect and unmap memory and move their break
// hundreds of times while they take turns with the memory (family mode, tests/test_native_x86.py), as tcmalloc does in
// Garry's Mod's Awesomium processes. FEX places their mappings 4 KiB apart, so at 16 KiB host pages the members share
// host pages; each must find its own bytes everywhere, through the end of the family.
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

enum { SLOTS = 48, ROUNDS = 500, STRIDE = 512 };
struct slot { unsigned addr, len, tag, readonly; };
static struct slot slots[SLOTS];
static unsigned seed;

static unsigned rnd(void) {
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}

static void fill(unsigned addr, unsigned len, unsigned tag) {
    for (unsigned off = 0; off < len; off += STRIDE) *(volatile unsigned *)(addr + off) = tag ^ off;
}

static unsigned bad_at, bad_want, bad_got, bad_len;

static int intact(unsigned addr, unsigned len, unsigned tag) {
    for (unsigned off = 0; off < len; off += STRIDE)
        if (*(volatile unsigned *)(addr + off) != (tag ^ off)) {
            bad_at = addr + off;
            bad_want = tag ^ off;
            bad_got = *(volatile unsigned *)(addr + off);
            bad_len = len;
            return 0;
        }
    return 1;
}

static char *hex(char *at, unsigned v) {
    at = text(at, "0x");
    for (int s = 28; s >= 0; s -= 4) *at++ = "0123456789abcdef"[(v >> s) & 15];
    return at;
}

static void fail(int who, const char *what, unsigned round) {
    char line[192];
    char *at = text(line, "mmapfamily32: process ");
    *at++ = (char)('0' + who);
    at = text(at, ": ");
    at = text(at, what);
    at = number(text(at, " at round "), round);
    at = hex(text(at, " (word at "), bad_at);
    at = hex(text(at, " of a mapping of "), bad_len);
    at = hex(text(at, " bytes holds "), bad_got);
    at = hex(text(at, ", not "), bad_want);
    at = text(at, ")\n");
    *at = 0;
    say(line);
    done(3);
}

static void work(int who) {
    seed = 0x9e3779b9u * (unsigned)(who + 1);
    unsigned brk0 = (unsigned)call(45, 0, 0, 0), brk_end = brk0, brk_tag = 0xb0000000u | ((unsigned)who << 20);
    for (unsigned round = 1; round <= ROUNDS; round++) {
        struct slot *s = &slots[rnd() % SLOTS];
        unsigned what = rnd() % 8;
        if (s->addr) {
            if (!intact(s->addr, s->len, s->tag)) fail(who, "a mapping lost its bytes", round);
            if (what < 3) {
                if (call(91, (int)s->addr, (int)s->len, 0)) fail(who, "munmap failed", round);
                s->addr = 0;
            } else if (what < 5) {
                if (call(125, (int)s->addr, (int)s->len, 1)) fail(who, "mprotect read-only failed", round);
                s->readonly = 1;
                if (!intact(s->addr, s->len, s->tag)) fail(who, "a read-only mapping lost its bytes", round);
                if (call(125, (int)s->addr, (int)s->len, 3)) fail(who, "mprotect read-write failed", round);
                s->readonly = 0;
                s->tag += 0x10000;
                fill(s->addr, s->len, s->tag);
            } else {
                s->tag += 1;
                fill(s->addr, s->len, s->tag);
            }
        } else {
            unsigned pages = what == 7 ? 64 + rnd() % 192 : 1 + rnd() % 24;  // 4 KiB to 1 MiB
            int args[] = {0, (int)(pages * 4096), 3, 0x22, -1, 0};
            int r = call(90, (int)args, 0, 0);
            if ((unsigned)r >= (unsigned)-4095) fail(who, "mmap failed", round);
            s->addr = (unsigned)r;
            s->len = pages * 4096;
            s->tag = ((unsigned)who << 28) ^ (round << 8);
            fill(s->addr, s->len, s->tag);
        }
        if (round % 16 == 0) {  // the break: grow it and write there, now and then give some back
            if (brk_end > brk0 && !intact(brk0, brk_end - brk0, brk_tag)) fail(who, "the break lost its bytes", round);
            unsigned want = rnd() % 4 == 0 && brk_end > brk0 + 65536 ? brk_end - 32768 : brk_end + 4096 * (1 + rnd() % 8);
            unsigned got = (unsigned)call(45, (int)want, 0, 0);
            if (got == want) {
                brk_end = want;
                fill(brk0, brk_end - brk0, brk_tag);  // one rule for the whole break: tag ^ offset from its start
            }
        }
    }
    for (int k = 0; k < SLOTS; k++)
        if (slots[k].addr && !intact(slots[k].addr, slots[k].len, slots[k].tag)) fail(who, "a mapping lost its bytes at the end", ROUNDS);
    char line[64];
    char *at = text(line, "mmapfamily32: process ");
    *at++ = (char)('0' + who);
    at = text(at, " kept all its memory\n");
    *at = 0;
    say(line);
}

void _start(void) {
    // Some memory of the parent's before the forks, which each child inherits and changes as its own.
    for (int k = 0; k < SLOTS / 2; k++) {
        int args[] = {0, 8 * 4096, 3, 0x22, -1, 0};
        int r = call(90, (int)args, 0, 0);
        if ((unsigned)r >= (unsigned)-4095) done(2);
        slots[k] = (struct slot){(unsigned)r, 8 * 4096, 0xa0000000u ^ (unsigned)k, 0};
        fill(slots[k].addr, slots[k].len, slots[k].tag);
    }
    int pid[2];
    for (int k = 0; k < 2; k++) {
        pid[k] = call(2, 0, 0, 0);
        if (pid[k] < 0) done(4);
        if (!pid[k]) {
            work(k + 1);
            done(0);
        }
    }
    work(0);
    int bad = 0;
    for (int k = 0; k < 2; k++) {
        int status = -1;
        if (call(7, pid[k], (int)&status, 0) != pid[k] || status) bad = 1;
    }
    say(bad ? "mmapfamily32: failed\n" : "mmapfamily32: ok\n");
    done(bad);
}
