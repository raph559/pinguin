// Static guest without libc: prints the names in the directory given as argv[1], one per line, sorted
// as the kernel returns them, skipping "." and "..".
static long sys(long nr, long a, long b, long c, long d) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static unsigned long length(const char *s) {
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

void start(long *sp) {
    char **argv = (char **)(sp + 1);
    long fd = sys(56, -100, (long)argv[1], 0x10000, 0);  // openat(AT_FDCWD, path, O_DIRECTORY)
    if (fd < 0) sys(94, 2, 0, 0, 0);
    static char buf[8192];
    for (;;) {
        long n = sys(61, fd, (long)buf, sizeof(buf), 0);
        if (n <= 0) break;
        for (long off = 0; off < n;) {
            unsigned short reclen = *(unsigned short *)(buf + off + 16);
            char *name = buf + off + 19;
            if (!(name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])))) {
                sys(64, 1, (long)name, (long)length(name), 0);
                sys(64, 1, (long)"\n", 1, 0);
            }
            off += reclen;
        }
    }
    sys(94, 0, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n mov x0, sp\n b start\n");
