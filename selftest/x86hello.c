// A position-independent x86-64 program without libraries, for the app's FEX test: writes a line and exits 7.
static long sys3(long nr, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}

void _start(void) {
    static const char line[] = "x86 hello through FEX\n";
    sys3(1, 1, (long)line, sizeof(line) - 1);
    sys3(60, 7, 0, 0);
    for (;;) {}
}
