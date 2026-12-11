// Static PIE guest: code from a file (as a library's) given a guest pointer below 4 GiB, where the low 4 GiB are
// emulated (an aperture, as on iOS), reads and writes the guest's memory there (core/signal.c,
// retry_through_aperture). The program's own code is not helped this way: the code is written to a file and mapped.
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

static uint32_t code[4096];  // one 16 KiB page, so the whole mapping lies inside the file

__attribute__((used, noreturn)) static void start(long *stack) {
    (void)stack;
    long low = sys6(222, 0x20000000, 16384, 3, 0x32, -1, 0);  // PROT_READ|WRITE, MAP_PRIVATE|ANONYMOUS|FIXED
    if (low != 0x20000000) fail("low mapping");
    code[0] = 0xb9000001;  // poke: str w1, [x0]
    code[1] = 0xd65f03c0;  //       ret
    code[2] = 0xb9400000;  // peek: ldr w0, [x0]
    code[3] = 0xd65f03c0;  //       ret
    long fd = sys6(56, -100, (long)"/tmp/lowlib-code", 0102 | 01000, 0700, 0, 0);  // O_RDWR|O_CREAT|O_TRUNC
    if (fd < 0) fail("open");
    if (sys6(64, fd, (long)code, sizeof(code), 0, 0, 0) != (long)sizeof(code)) fail("write");
    long text = sys6(222, 0, sizeof(code), 5, 0x02, fd, 0);  // PROT_READ|EXEC, MAP_PRIVATE
    if (text < 0 || (unsigned long)text >> 48) fail("code mapping");
    void (*poke)(uint64_t, uint32_t) = (void (*)(uint64_t, uint32_t))text;
    uint32_t (*peek)(uint64_t) = (uint32_t (*)(uint64_t))(text + 8);
    poke(0x20000100, 0x5a5a1234);
    if (peek(0x20000100) != 0x5a5a1234) fail("read back");
    if (peek(0x20000104) != 0) fail("neighbour");
    sys6(35, -100, (long)"/tmp/lowlib-code", 0, 0, 0, 0);  // unlinkat
    put("PASS lowlib\n");
    sys6(94, 0, 0, 0, 0, 0, 0);
    for (;;) {}
}
