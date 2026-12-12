// i386 shared frame buffers. The reader maps both files before the fork.
// The writer receives fresh descriptors over a Unix socket after a reply.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

static void out(const char *s) {
    int n = 0;
    while (s[n]) n++;
    call(4, 1, (int)s, n);
}

static volatile unsigned *view(int fd, int bytes, int prot) {
    int args[] = {0, bytes, prot, fd < 0 ? 0x22 : 1, fd, 0};
    return (volatile unsigned *)call(90, (int)args, 0, 0);
}

// i386 socketcall, SCM_RIGHTS with one file per message.
static int pass(int socket, int fd) {
    char b = 'x';
    int vec[] = {(int)&b, 1};
    int control[8] = {16, 1, 1, fd};
    int msg[] = {0, 0, (int)vec, 1, (int)control, fd < 0 ? (int)sizeof(control) : 16, 0};
    int args[] = {socket, (int)msg, 0};
    if (call(102, fd < 0 ? 17 : 16, (int)args, 0) != 1 || msg[5] < 16 ||
        control[0] != 16 || control[1] != 1 || control[2] != 1 || control[3] < 0) done(10);
    return control[3];
}

static const int sizes[] = {930 * 640 * 4, 2360 * 1640 * 4};
static unsigned pattern(int i, int j) { return 0x5aa5a55a ^ (i + 1) ^ (j * 65537u); }

void _start(void) {
    int fds[2], sockets[2], status = -1;
    volatile unsigned *readers[2];
    int pair[] = {1, 1, 0, (int)sockets};
    if (call(102, 8, (int)pair, 0)) done(1);
    volatile unsigned *guard = view(-1, 4096, 3);
    if ((unsigned)guard >= (unsigned)-4095) done(2);
    *guard = 42;
    for (int i = 0; i < 2; i++) {
        fds[i] = call(356 /* memfd_create */, (int)"frame", 0, 0);
        if (fds[i] < 0 || call(93 /* ftruncate */, fds[i], sizes[i], 0)) done(3);
        readers[i] = view(fds[i], sizes[i], 1);
        if ((unsigned)readers[i] >= (unsigned)-4095 || readers[i][0]) done(4);
    }
    int pid = call(2, 0, 0, 0);
    if (pid < 0) done(5);
    if (!pid) {
        call(6, sockets[0], 0, 0);
        for (int i = 0; i < 2; i++) call(6, fds[i], 0, 0);
        *guard = 84;
        for (int i = 0; i < 2; i++) {
            int fd = pass(sockets[1], -1);
            volatile unsigned *w = view(fd, sizes[i], 3);
            call(6, fd, 0, 0);
            if ((unsigned)w >= (unsigned)-4095) done(8);
            for (int j = 0; j < sizes[i] / 4; j += 1024) w[j] = pattern(i, j);
            int last = sizes[i] / 4 - 1;
            w[last] = pattern(i, last);
        }
        done(*guard != 84);
    }
    call(6, sockets[1], 0, 0);
    for (int i = 0; i < 2; i++) pass(sockets[0], fds[i]);
    if (call(7, pid, (int)&status, 0) != pid || *guard != 42) done(6);
    if (status) done(9);
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < sizes[i] / 4; j += 1024) if (readers[i][j] != pattern(i, j)) done(7);
        int last = sizes[i] / 4 - 1;
        if (readers[i][last] != pattern(i, last)) done(7);
    }
    out("surface32: ok\n");
    done(0);
}
