// A renderer's first read needs the forking process to answer before the renderer can run.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

static volatile int own;

// i386 socketcall(SYS_RECVMSG) with the guest's 32-bit iovec and msghdr.
static int receive(int fd, char *byte) {
    int vec[] = {(int)byte, 1};
    int msg[] = {0, 0, (int)vec, 1, 0, 0, 0};
    int args[] = {fd, (int)msg, 0};
    return call(102, 17, (int)args, 0);
}

void _start(void) {
    int fds[2], sockets[2], status = -1;
    int pair[] = {1, 1, 0, (int)sockets};
    if (call(102, 8, (int)pair, 0)) done(10);
    if (call(42, (int)fds, 0, 0)) done(1);
    own = 12;
    int pid = call(2, 0, 0, 0);
    if (pid < 0) done(2);
    if (!pid) {
        call(6, fds[1], 0, 0);
        call(6, sockets[0], 0, 0);
        own = 23;
        char reply;
        if (call(3, fds[0], (int)&reply, 1) != 1 || reply != 'x') done(3);
        if (own != 23) done(4);
        own = 45;
        if (call(4, sockets[1], (int)"y", 1) != 1) done(11);
        if (receive(sockets[1], &reply) != 1 || reply != 'z' || own != 45) done(12);
        done(0);
    }
    call(6, fds[0], 0, 0);
    call(6, sockets[1], 0, 0);
    if (own != 12) done(5);
    own = 34;
    int sent = call(4, fds[1], (int)"x", 1);
    char request;
    if (sent != 1 || receive(sockets[0], &request) != 1 || request != 'y' || own != 34) done(13);
    own = 56;
    sent = call(4, sockets[0], (int)"z", 1);
    call(6, fds[1], 0, 0);
    if (call(7, pid, (int)&status, 0) != pid || status || own != 56 || sent != 1) done(6);
    call(4, 1, (int)"forkreply32: ok\n", 16);
    done(0);
}
