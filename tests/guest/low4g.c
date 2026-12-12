// Static PIE guest: checks the virtual < 4 GiB aperture (0x4d46(5), MAP_FIXED < 4 GiB, MAP_FIXED_NOREPLACE,
// MAP_32BIT, syscall pointer translation, mprotect, munmap, mremap within it, and fork preservation).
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

static void shared_placement(uint64_t low, long mfd) {
    // On a 16 KiB host a shared file needs matching address and offset
    // residues. A neighbour must not occupy the file page's unused bytes.
    if (sys6(46, mfd, 16384, 0, 0, 0, 0)) fail("shared-size");
    const int probe = 0x100000;
    if (sys6(222, 0x601000, 4096, 1, probe | 1, mfd, 0) != -17) fail("shared-reader-retry");
    if (sys6(222, 0x601000, 4096, 3, probe | 1, mfd, 0) != -17) fail("shared-writer-retry");
    if (sys6(222, 0x601000, 4096, 3, 0x11, mfd, 0) != -22) fail("shared-fixed");
    if (sys6(222, 0x601000, 4096, 3, probe | 1, mfd, 4096) != 0x601000) fail("shared-offset");
    if (sys6(222, 0x600000, 4096, 3, probe | 0x22, -1, 0) != -17) fail("shared-head");
    if (sys6(222, 0x602000, 4096, 3, probe | 0x22, -1, 0) != -17) fail("shared-tail");
    if (sys6(222, 0x611000, 4096, 1, probe | 1, mfd, 4096) != 0x611000) fail("shared-alias");
    *(volatile char *)(low + 0x601000) = 37;
    if (*(volatile char *)(low + 0x611000) != 37) fail("shared-update");
    if (sys6(215, 0x601000, 4096, 0, 0, 0, 0)) fail("shared-unmap");
    if (sys6(222, 0x602000, 4096, 3, probe | 0x22, -1, 0) != 0x602000) fail("shared-reuse");
    if (sys6(222, 0x600000, 4096, 1, probe | 1, mfd, 0) != -17) fail("shared-neighbour");
    if (sys6(215, 0x602000, 4096, 0, 0, 0, 0) || sys6(215, 0x611000, 4096, 0, 0, 0, 0)) fail("shared-cleanup");
}

__attribute__((used, noreturn)) static void start(long *stack) {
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

    // getresuid / getresgid with < 4 GiB output pointers, plus EFAULT on NULL
    if (sys6(148, 0, 0x402004, 0x402008, 0, 0, 0) != -14) fail("getresuid-null");
    if (sys6(148, 0x402000, 0x402004, 0x402008, 0, 0, 0) != 0) fail("getresuid");
    volatile uint32_t *ids = (volatile uint32_t *)(uintptr_t)(low + 0x402000);
    if (ids[0] != 1000 || ids[1] != 1000 || ids[2] != 1000) fail("getresuid-val");
    ids[0] = ids[1] = ids[2] = 0;
    if (sys6(150, 0x402000, 0x402004, 0x402008, 0, 0, 0) != 0) fail("getresgid");
    if (ids[0] != 1000 || ids[1] != 1000 || ids[2] != 1000) fail("getresgid-val");

    // semctl: SETVAL integer stays raw, while IPC_STAT / SETALL / GETALL translate < 4 GiB pointers
    long semid = sys6(190, 0 /* IPC_PRIVATE */, 2, 01000 | 0600, 0, 0, 0);
    if (semid < 0) fail("semget");
    if (sys6(191, semid, 0, 16 /* SETVAL */, 7, 0, 0) != 0) fail("semctl-setval");
    if (sys6(191, semid, 0, 12 /* GETVAL */, 0, 0, 0) != 7) fail("semctl-getval");
    if (sys6(191, semid, 0, 2 /* IPC_STAT */, 0x402100, 0, 0) != 0) fail("semctl-stat");
    volatile uint64_t *sem_ds = (volatile uint64_t *)(uintptr_t)(low + 0x402100);
    // linux_semid64_ds: perm(48) + otime(8) + ctime(8) + nsems(8) => offset 64 (qword 8)
    if (sem_ds[8] != 2) fail("semctl-nsems");
    volatile uint16_t *sem_in = (volatile uint16_t *)(uintptr_t)(low + 0x402200);
    volatile uint16_t *sem_out = (volatile uint16_t *)(uintptr_t)(low + 0x402210);
    sem_in[0] = 3;
    sem_in[1] = 9;
    if (sys6(191, semid, 0, 17 /* SETALL */, 0x402200, 0, 0) != 0) fail("semctl-setall");
    if (sys6(191, semid, 0, 13 /* GETALL */, 0x402210, 0, 0) != 0) fail("semctl-getall");
    if (sem_out[0] != 3 || sem_out[1] != 9) fail("semctl-all-val");
    sys6(191, semid, 0, 0 /* IPC_RMID */, 0, 0, 0);

    // preadv2 / pwritev2 with pos == -1 and both iovec array and iov_base < 4 GiB
    if (sys6(59, (long)fds, 0, 0, 0, 0, 0) != 0) fail("pipe2-iov");
    volatile uint64_t *iov_w = (volatile uint64_t *)(uintptr_t)(low + 0x402300);
    volatile uint64_t *iov_r = (volatile uint64_t *)(uintptr_t)(low + 0x402310);
    iov_w[0] = 0x400000;
    iov_w[1] = 8;
    iov_r[0] = 0x402400;
    iov_r[1] = 8;
    if (sys6(287, fds[1], 0x402300, 1, -1, 0, 0) != 8) fail("pwritev2");
    if (sys6(286, fds[0], 0x402310, 1, -1, 0, 0) != 8) fail("preadv2");
    sys6(57, fds[0], 0, 0, 0, 0, 0);
    sys6(57, fds[1], 0, 0, 0, 0, 0);
    volatile char *host_iov_rx = (volatile char *)(uintptr_t)(low + 0x402400);
    for (int i = 0; i < 8; i++)
        if (host_iov_rx[i] != tag[i]) fail("preadv2-data");

    // preadv / pwritev with pos >= 0 on a memfd and both iovec array and iov_base < 4 GiB
    volatile char *mname = (volatile char *)(uintptr_t)(low + 0x402480);
    mname[0] = 't'; mname[1] = 0;
    long mfd = sys6(279, 0x402480, 0, 0, 0, 0, 0);
    if (mfd < 0) fail("memfd");
    for (int i = 0; i < 8; i++) host_iov_rx[i] = 0;
    if (sys6(70, mfd, 0x402300, 1, 0, 0, 0) != 8) fail("pwritev");
    if (sys6(69, mfd, 0x402310, 1, 0, 0, 0) != 8) fail("preadv");
    if (stack[0] > 1) shared_placement(low, mfd);
    sys6(57, mfd, 0, 0, 0, 0, 0);
    for (int i = 0; i < 8; i++)
        if (host_iov_rx[i] != tag[i]) fail("preadv-data");

    // set_robust_list / get_robust_list round-trip preserves the raw < 4 GiB guest head pointer
    if (sys6(99, 0x402500, 24, 0, 0, 0, 0) != 0) fail("set-robust");
    if (sys6(100, 0, 0x402520, 0x402528, 0, 0, 0) != 0) fail("get-robust");
    volatile uint64_t *rob_out = (volatile uint64_t *)(uintptr_t)(low + 0x402520);
    if (rob_out[0] != 0x402500 || rob_out[1] != 24) fail("robust-val");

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

    // mremap as FEX's 32-bit allocator moves a mapping: room reserved below 4 GiB, then MREMAP_MAYMOVE|MREMAP_FIXED
    // there. The result must be that address, holding the old contents (it once came back above 4 GiB).
    if (sys6(222, 0x500000, 16384, 3, 0x22 | 0x10, -1, 0) != 0x500000) fail("mremap-src");
    volatile char *src = (volatile char *)(uintptr_t)(low + 0x500000);
    for (int i = 0; i < 8; i++) src[i] = tag[i];
    if (sys6(222, 0x600000, 32768, 0, 0x22 | 0x10, -1, 0) != 0x600000) fail("mremap-room");
    if (sys6(216, 0x500000, 16384, 32768, 3, 0x600000, 0) != 0x600000) fail("mremap-fixed");
    volatile char *dst = (volatile char *)(uintptr_t)(low + 0x600000);
    for (int i = 0; i < 8; i++)
        if (dst[i] != tag[i]) fail("mremap-fixed-data");
    // Moved without a destination, a mapping below 4 GiB stays below 4 GiB.
    long grown = sys6(216, 0x600000, 32768, 65536, 1, 0, 0);
    if (grown <= 0 || (unsigned long)grown >= (1ul << 32)) fail("mremap-stays-low");
    volatile char *g = (volatile char *)(uintptr_t)(low + (uint64_t)grown);
    for (int i = 0; i < 8; i++)
        if (g[i] != tag[i]) fail("mremap-move-data");
    if (sys6(215, grown, 65536, 0, 0, 0, 0) != 0) fail("mremap-unmap");

    if (sys6(215, 0x400000, 16384, 0, 0, 0, 0) != 0) fail("munmap");
    put("PASS low4g\n");
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
