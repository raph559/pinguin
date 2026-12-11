// Keep the runtime's own footprint steady while we reserve, optionally touch, then release 128 MiB.
static long call(long nr, long a, long b, long c, long d, long e, long f) {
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

static long allocate(long bytes) {
    return call(222, 0, bytes, 3, 0x22, -1, 0);  // mmap private anonymous
}

static long available(void) {
    long info[32];
    if (call(179, (long)info, 0, 0, 0, 0, 0)) return -1;  // sysinfo
    return info[5];  // freeram in bytes
}

__asm__(".global _start\n_start: ldr x0, [sp]\n b start\n");

__attribute__((used, noreturn)) static void start(long argc) {
    const long size = 128 << 20;
    long delay[] = {1, 100000000};
    long initial = available();
    long a = allocate(size);
    if (a < 0 || call(101, (long)delay, 0, 0, 0, 0, 0)) goto fail;  // nanosleep
    if (argc > 1)
        for (long i = 0; i < size; i += 4096) ((volatile char *)a)[i] = 1;
    // Touch every page of the next mapping. Only anonymous pages should count against the simulated limit.
    long before = available();
    if (argc > 2) {
        // A bulk mapping can go straight to the file without triggering a switch for the small one.
        if (initial < 0 || before < 0 || initial - before > (4 << 20)) goto fail;
        argc = 1;
    }
    long b = allocate(16 << 20);
    if (b < 0) goto fail;
    for (long i = 0; i < (16 << 20); i += 4096) ((volatile char *)b)[i] = 42;
    long after = available();
    if (before < 0 || after < 0 || (argc > 1 ? before - after > (4 << 20) : before - after < (12 << 20)))
        goto fail;
    // Replace the middle of the allocation while keeping 4 KiB live at either end. With
    // 16 KiB host pages, the interior still has to follow the current pressure decision.
    long middle = b + 4096, span = (16 << 20) - 8192;
    if (call(222, middle, span, 3, 0x32, -1, 0) != middle) goto fail;
    for (long i = 0; i < span; i += 4096) {
        volatile char *p = (volatile char *)(middle + i);
        if (*p) goto fail;
        *p = 42;
    }
    if (argc > 1 && before - available() > (4 << 20)) goto fail;
    if (call(215, a, size, 0, 0, 0, 0)) goto fail;  // munmap
    long c = allocate(1 << 20);
    if (c < 0 || *(volatile char *)c) goto fail;
    for (long i = 0; i < (16 << 20); i += 4096) if (((volatile char *)b)[i] != 42) goto fail;
    call(94, 0, 0, 0, 0, 0, 0);
fail:
    call(94, 1, 0, 0, 0, 0, 0);
    for (;;) {}
}
