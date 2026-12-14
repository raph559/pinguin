// An i386 program (freestanding: raw int 0x80 system calls, no libc) that frees memory as glibc frees a large block:
// one munmap of a whole mapping. FEX's 32-bit allocator made that one host munmap for each 4 KiB page, and Tomb Raider
// spent 2.2 s of every 10 s in them. Prints "ok ..." or "FAIL ..." for each check, then how long freeing 256 pages
// takes against freeing one (31 times as long on the PC with a call a page, twice with one call):
//     munmap32: 256 pages in N us, one page in M us, R times as long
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

static void number(unsigned v) {
    char digits[12];
    int n = 11;
    digits[n] = 0;
    do digits[--n] = (char)('0' + v % 10); while (v /= 10);
    out(digits + n);
}

static int failed;
static void check(const char *what, int ok) {
    out(ok ? "ok " : "FAIL ");
    out(what);
    out("\n");
    failed |= !ok;
}

enum { PAGE = 4096, BIG = 256 * PAGE, ROUNDS = 64, MAP_FIXED_NOREPLACE = 0x100000 };

// old_mmap (90) takes its six arguments in memory, so no sixth register is needed.
static int map(u32 addr, u32 len, int flags) {
    u32 args[6] = {addr, len, 3 /* PROT_READ | PROT_WRITE */, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */ | (u32)flags,
                   (u32)-1, 0};
    return sys(90, (int)args, 0, 0);
}

static int unmap(u32 addr, u32 len) { return sys(91, (int)addr, (int)len, 0); }

// An error is -4095 to -1; an address may be anywhere else, the top of the 4 GiB included (FEX maps from there down).
static int bad(int r) { return (u32)r > 0xfffff000u; }

static unsigned long long now_us(void) {
    int t[2];
    sys(265, 1 /* CLOCK_MONOTONIC */, (int)t, 0);  // clock_gettime, 32-bit timespec
    return (unsigned long long)t[0] * 1000000u + (unsigned)t[1] / 1000u;
}

static void touch(u32 addr, u32 len) {
    for (u32 at = 0; at < len; at += PAGE) *(volatile u32 *)(addr + at) = at + 1;
}

void start(void) {
    // A whole mapping goes, and the same range can be taken again with MAP_FIXED_NOREPLACE.
    int a = map(0, BIG, 0);
    check("1 MiB maps", !bad(a) && !(a & (PAGE - 1)));
    touch((u32)a, BIG);
    check("it is freed in one call", unmap((u32)a, BIG) == 0);
    int again = map((u32)a, BIG, MAP_FIXED_NOREPLACE);
    check("its range is free again", again == a);

    // The middle of a mapping goes, its ends stay with what was written there.
    touch((u32)a, BIG);
    check("its middle is freed", unmap((u32)a + 64 * PAGE, 128 * PAGE) == 0);
    check("its ends keep their data", *(volatile u32 *)(u32)a == 1 && *(volatile u32 *)((u32)a + BIG - PAGE) == BIG - PAGE + 1);
    check("the middle is free", map((u32)a + 64 * PAGE, 128 * PAGE, MAP_FIXED_NOREPLACE) == a + 64 * PAGE);
    check("an end is not", map((u32)a, PAGE, MAP_FIXED_NOREPLACE) == -17);

    // A range over a hole: both sides go.
    check("a hole is made", unmap((u32)a + 100 * PAGE, 8 * PAGE) == 0);
    check("a range over it is freed", unmap((u32)a, BIG) == 0);
    check("all of it is free", map((u32)a, BIG, MAP_FIXED_NOREPLACE) == a && unmap((u32)a, BIG) == 0);

    // How long freeing 256 pages takes against one, touched first as a program's memory is.
    unsigned big = 0, one = 0;  // microseconds; 32-bit, as freestanding i386 has no 64-bit division
    for (int r = 0; r < ROUNDS && !failed; r++) {
        int b = map(0, BIG, 0), s = map(0, PAGE, 0);
        if (bad(b) || bad(s)) {
            check("the timed blocks map", 0);
            break;
        }
        touch((u32)b, BIG);
        touch((u32)s, PAGE);
        unsigned long long t0 = now_us();
        int freed = unmap((u32)b, BIG);
        unsigned long long t1 = now_us();
        freed |= unmap((u32)s, PAGE);
        unsigned long long t2 = now_us();
        if (freed) check("the timed blocks are freed", 0);
        big += (unsigned)(t1 - t0);
        one += (unsigned)(t2 - t1);
    }
    out("munmap32: 256 pages in ");
    number(big / ROUNDS);
    out(" us, one page in ");
    number(one / ROUNDS);
    out(" us, ");
    number(one ? big / one : 0);
    out(" times as long\n");
    out(failed ? "munmap32: FAIL\n" : "munmap32: ok\n");
    sys(1, failed, 0, 0);
    for (;;) {}
}

__asm__(".globl _start\n_start:\n\txor %ebp, %ebp\n\tand $-16, %esp\n\tcall start\n");
