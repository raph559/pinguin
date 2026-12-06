// Static PIE guest: checks the virtual < 4 GiB aperture (0x4d46(5), MAP_FIXED < 4 GiB, MAP_FIXED_NOREPLACE,
// MAP_32BIT, syscall pointer translation, mprotect, munmap, and fork preservation).
#include <stdint.h>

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

static void put(const char *s) {
    long n = 0;
    while (s[n]) n++;
    sys6(64, 1, (long)s, n, 0, 0, 0);
}

static void fail(const char *msg) {
    put("FAIL ");
    put(msg);
    put("\n");
    sys6(94, 1, 0, 0, 0, 0, 0);
    for (;;) {}
}

__attribute__((used, noreturn)) static void start(long *stack) {
    (void)stack;
    uint64_t low = 0;
    if (sys6(0x4d46, 5, (long)&low, 0, 0, 0, 0) != 0) fail("query");
    if (!low || (low & 0xffffffffull) || (low >> 48)) fail("base");

    // Fixed mapping at 0x400000
    long p = sys6(222, 0x400000, 16384, 3, 0x22 | 0x10, -1, 0);
    if (p != 0x400000) fail("fixed");

    // Duplicate MAP_FIXED_NOREPLACE must return -EEXIST (-17)
    long dup = sys6(222, 0x400000, 4096, 3, 0x22 | 0x100000, -1, 0);
    if (dup != -17) fail("noreplace");

    // Write via host aperture, round-trip through pipe2 + write/read using guest < 4 GiB pointers
    volatile char *host_p = (volatile char *)(uintptr_t)(low + 0x400000);
    const char tag[] = "low4g-ok";
    for (int i = 0; i < 8; i++) host_p[i] = tag[i];
    int fds[2] = {-1, -1};
    if (sys6(59, (long)fds, 0, 0, 0, 0, 0) != 0) fail("pipe2");
    if (sys6(64, fds[1], 0x400000, 8, 0, 0, 0) != 8) fail("write");
    if (sys6(63, fds[0], 0x401000, 8, 0, 0, 0) != 8) fail("read");
    sys6(57, fds[0], 0, 0, 0, 0, 0);
    sys6(57, fds[1], 0, 0, 0, 0, 0);
    volatile char *host_rx = (volatile char *)(uintptr_t)(low + 0x401000);
    for (int i = 0; i < 8; i++)
        if (host_rx[i] != tag[i]) fail("pipe-data");

    // Non-fixed MAP_32BIT lands below 2 GiB
    long p32 = sys6(222, 0, 65536, 3, 0x22 | 0x40, -1, 0);
    if (p32 < 0x10000 || (uint64_t)p32 >= (1ull << 31)) fail("map32");
    if (sys6(226, p32, 65536, 1, 0, 0, 0) != 0) fail("mprotect");
    if (sys6(215, p32, 65536, 0, 0, 0, 0) != 0) fail("munmap32");

    // Fork preserves parent's < 4 GiB page while child modifies its copy
    long child = sys6(220, 17 /* SIGCHLD */, 0, 0, 0, 0, 0);
    if (child < 0) fail("fork");
    if (child == 0) {
        host_p[0] = 'X';
        sys6(94, 0, 0, 0, 0, 0, 0);
    }
    sys6(260, child, 0, 0, 0, 0, 0);
    if (host_p[0] != 'l') fail("fork-restore");

    if (sys6(215, 0x400000, 16384, 0, 0, 0, 0) != 0) fail("munmap");
    put("PASS low4g\n");
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
