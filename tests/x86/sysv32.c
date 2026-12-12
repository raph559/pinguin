// i386 SysV shared images. A second attachment must see writes through
// the first, even after IPC_RMID, until both sides have detached.
enum { EXIT = 1, WRITE = 4, SHMGET = 395, SHMCTL = 396, SHMAT = 397, SHMDT = 398 };
enum { IPC_CREAT = 01000, IPC_RMID = 0, SHM_RDONLY = 010000 };

static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void done(int status) {
    call(EXIT, status, 0, 0);
    for (;;) {}
}

static void image(int size, unsigned at) {
    int id = call(SHMGET, 0, size, IPC_CREAT | 0600);
    if (id < 0) done(1);
    unsigned addr = call(SHMAT, id, at, 0);
    if (addr >= (unsigned)-4095 || !addr || (at && addr != at)) done(2);
    volatile unsigned char *pixels = (void *)addr;
    if (pixels[0] || pixels[size - 1]) done(3);
    pixels[0] = 17;
    if (call(SHMCTL, id, IPC_RMID, 0)) done(4);
    unsigned peer = call(SHMAT, id, 0, SHM_RDONLY);
    if (peer >= (unsigned)-4095 || !peer || peer == addr) done(5);
    const volatile unsigned char *reader = (void *)peer;
    if (reader[0] != 17) done(6);
    for (int i = 0; i < size - 1; i += 4096) pixels[i] = 1 + i / 4096;
    pixels[size - 1] = 203;
    if (call(SHMDT, addr, 0, 0)) done(7);
    for (int i = 0; i < size - 1; i += 4096) if (reader[i] != 1 + i / 4096) done(8);
    if (reader[size - 1] != 203 || call(SHMDT, peer, 0, 0)) done(9);
    if (call(SHMCTL, id, IPC_RMID, 0) != -22) done(10);
}

void _start(void) {
    image(240 * 160 * 4, 0x30000000);
    image(240 * 160 * 4, 0);
    image(512 * 320 * 4, 0);
    image(4097, 0x30000000);
    static const char ok[] = "sysv32: ok\n";
    call(WRITE, 1, (int)ok, sizeof(ok) - 1);
    done(0);
}
