// An i386 program (built freestanding: raw int 0x80 system calls, no libc) that looks at every address the system
// hands a 32-bit program and reports any at or above 4 GiB, which a 32-bit kernel never shows. Tomb Raider kept the
// pages of its address space in a 4 GiB bitset and aborted on one: FEX's own mappings had reached it.
//   - /proc/self/maps, /proc/self/smaps and its parent's maps: each line's range, read as 64-bit hexadecimal as
//     programs do (the parent is the shell of a launch script, a 64-bit process);
//   - mmap2 of a fresh page.
// Prints "x86_32: ok" when every address it saw is below 4 GiB, else "x86_32: <source> 0x<address>" for each one.
typedef unsigned int u32;
typedef unsigned long long u64;

static int sys(int n, int a, int b, int c, int d, int e, int f) {
    int r;
    __asm__ volatile("push %%ebp\n\tmov %7, %%ebp\n\tint $0x80\n\tpop %%ebp"
                     : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "g"(f) : "memory");
    return r;
}

static void out(const char *s) {
    int n = 0;
    while (s[n]) n++;
    sys(4, 1, (int)s, n, 0, 0, 0);
}

static void hex(u64 v) {
    char b[19] = "0x";
    int n = 2;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int digit = (int)(v >> shift) & 15;
        if (n > 2 || digit || !shift) b[n++] = "0123456789abcdef"[digit];
    }
    b[n] = 0;
    out(b);
}

static int bad;

static void report(const char *source, u64 address) {
    bad++;
    out("x86_32: ");
    out(source);
    out(" ");
    hex(address);
    out("\n");
}

static char buffer[1 << 20];

static int slurp(const char *path) {
    int fd = sys(5, (int)path, 0, 0, 0, 0, 0);
    if (fd < 0) return -1;
    int total = 0, n;
    while (total < (int)sizeof(buffer) - 1 && (n = sys(3, fd, (int)(buffer + total), sizeof(buffer) - 1 - total, 0, 0, 0)) > 0)
        total += n;
    sys(6, fd, 0, 0, 0, 0, 0);
    buffer[total] = 0;
    return total;
}

static int digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// Each line that starts with "<hex>-<hex> ": both ends checked.
static void ranges(const char *source) {
    if (slurp(source) < 0) return;
    for (char *line = buffer; *line;) {
        char *p = line;
        u64 start = 0, end = 0;
        int ok = 0, width = 0;
        while (digit(*p) >= 0) start = start * 16 + (u64)digit(*p++), ok = 1, width++;
        // Linux writes a 32-bit program's addresses with 8 digits exactly; a parser may count on that width.
        if (ok && *p == '-' && width != 8) report("an address not 8 digits wide in", (u64)width);
        if (ok && *p == '-') {
            p++;
            while (digit(*p) >= 0) end = end * 16 + (u64)digit(*p++);
            if (*p == ' ') {
                if (start >= (1ull << 32)) report(source, start);
                else if (end > (1ull << 32)) report(source, end);
            }
        }
        while (*line && *line != '\n') line++;
        if (*line) line++;
    }
}

void _start(void) {
    ranges("/proc/self/maps");
    ranges("/proc/self/smaps");
    // The parent's (a launch script's shell, a 64-bit process): what a 32-bit kernel shows, below 4 GiB too.
    char parent[32] = "/proc/";
    int ppid = sys(64, 0, 0, 0, 0, 0, 0), n = 6;
    char digits[12];
    int d = 0;
    do digits[d++] = (char)('0' + ppid % 10), ppid /= 10; while (ppid);
    while (d) parent[n++] = digits[--d];
    const char *tail = "/maps";
    for (int i = 0; tail[i]; i++) parent[n++] = tail[i];
    parent[n] = 0;
    ranges(parent);
    int page = sys(192, 0, 4096, 3, 0x22, -1, 0);  // mmap2(NULL, 4096, RW, PRIVATE|ANONYMOUS)
    if (page < 0 && page > -4096) report("mmap2 failed", (u64)(u32)-page);
    out(bad ? "x86_32: done\n" : "x86_32: ok\n");
    sys(1, bad ? 1 : 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
