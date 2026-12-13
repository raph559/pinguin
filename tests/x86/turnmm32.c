// A 32-bit launcher changes its memory while its fork child waits for a reply: it unmaps a region the child still uses
// and maps a new one, which FEX places below 4 GiB with MAP_FIXED_NOREPLACE probes. The new region must not land on
// what the child holds, each side keeps its own bytes, and the region is free again once the child is gone.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

enum { SIZE = 256 << 10 };

static volatile unsigned char *map(unsigned at, int flags) {
    int args[] = {(int)at, SIZE, 3, flags, -1, 0};
    int r = call(90, (int)args, 0, 0);
    return (unsigned)r >= (unsigned)-4095 ? 0 : (volatile unsigned char *)r;
}

void _start(void) {
    volatile unsigned char *region = map(0, 0x22);
    if (!region) done(2);
    region[0] = region[SIZE - 1] = 10;
    int fds[2];
    if (call(42, (int)fds, 0, 0)) done(3);
    int pid = call(2, 0, 0, 0);
    if (pid < 0) done(4);
    if (!pid) {
        call(6, fds[1], 0, 0);
        region[0] = region[SIZE - 1] = 11;
        char go;
        // The launcher runs its turn while this read waits for its byte.
        if (call(3, fds[0], (int)&go, 1) != 1 || go != 'g') done(5);
        done(region[0] == 11 && region[SIZE - 1] == 11 ? 0 : 6);
    }
    call(6, fds[0], 0, 0);
    if (region[0] != 10) done(7);
    if (call(91, (int)region, SIZE, 0)) done(8);
    volatile unsigned char *fresh = map(0, 0x22);
    if (!fresh) done(9);
    // Linux may reuse the region's addresses; here they still hold the child's bytes, which its check below sees.
    unsigned f = (unsigned)fresh, r = (unsigned)region;
    fresh[0] = fresh[SIZE - 1] = 33;
    if (call(4, fds[1], (int)"g", 1) != 1) done(11);
    int status = -1;
    if (call(7, pid, (int)&status, 0) != pid || status) done(12);
    if (fresh[0] != 33 || fresh[SIZE - 1] != 33) done(13);
    if (f >= r + SIZE || r >= f + SIZE) {
        volatile unsigned char *again = map(r, 0x22 | 0x100000);  // MAP_FIXED_NOREPLACE where the region was
        if (again != region || again[0] || again[SIZE - 1]) done(14);
    }
    static const char ok[] = "turnmm32: ok\n";
    call(4, 1, (int)ok, sizeof(ok) - 1);
    done(0);
}
