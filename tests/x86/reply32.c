// The renderer starts a thread to take the second reply on a different channel.
static int call(int nr, int a, int b, int c, int d) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c), "S"(d) : "memory");
    return r;
}

static void done(int status) {
    call(252, status, 0, 0, 0);
    for (;;) {}
}

static char stack[65536] __attribute__((aligned(16)));
static int reader;
static volatile int value;

__attribute__((used)) static void worker(void) {
    int ep = call(329 /* epoll_create1 */, 0, 0, 0, 0);
    int event[3] = {1, 23, 0};
    if (ep < 0 || call(255 /* epoll_ctl */, ep, 1, reader, (int)event)) done(10);
    char reply;
    if (call(256 /* epoll_wait */, ep, (int)event, 1, -1) != 1 || event[1] != 23) done(11);
    if (call(3, reader, (int)&reply, 1, 0) != 1 || reply != 'y' || value != 41) done(12);
    done(0);
}

void _start(void) {
    int pipe[2], sockets[2], status = -1;
    int args[] = {1, 1, 0, (int)sockets};
    if (call(102, 8, (int)args, 0, 0) || call(42, (int)pipe, 0, 0, 0)) done(1);
    reader = sockets[0];
    value = 12;
    int pid = call(2, 0, 0, 0, 0);
    if (pid < 0) done(2);
    if (!pid) {
        call(6, pipe[1], 0, 0, 0);
        call(6, sockets[1], 0, 0, 0);
        value = 41;
        char reply;
        if (call(3, pipe[0], (int)&reply, 1, 0) != 1 || reply != 'x') done(3);
        int tid;
        // clone with a new stack and shared thread state. Enter the worker without using the old stack.
        __asm__ volatile("int $0x80; test %%eax, %%eax; jnz 1f; call worker; 1:"
                         : "=a"(tid) : "a"(120), "b"(0x10f00), "c"(stack + sizeof(stack)) : "memory", "cc");
        if (tid < 0) done(4);
        for (;;) call(240 /* futex_wait_private */, (int)&value, 128, 41, 0);
    }
    call(6, pipe[0], 0, 0, 0);
    call(6, sockets[0], 0, 0, 0);
    if (value != 12 || call(4, pipe[1], (int)"x", 1, 0) != 1) done(5);
    value = 29;
    if (call(4, sockets[1], (int)"y", 1, 0) != 1) done(6);
    if (call(7, pid, (int)&status, 0, 0) != pid || status || value != 29) done(7);
    call(4, 1, (int)"reply32: ok\n", 12, 0);
    done(0);
}
