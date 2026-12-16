// A launcher's shape (tests/test_native_x86.py): two threads waiting, a worker forked without exec, a helper forked
// that execs, then the launcher calls through its GOT and writes its data. Linked -z relro -z now at a fixed address,
// with its data starting in the middle of a 16 KiB page: the GOT's page (read-only, shared by the family as one
// mapping), the data and the .bss after it (each member's own) share one host page. The helper's exec gives back its
// own memory there and must leave the GOT to the others.
// Linked directly to the runtime's i386 libc, without 32-bit development headers on the PC.
struct pollfd { int fd; short events, revents; };
extern int pipe(int[2]);
extern int socketpair(int, int, int, int[2]);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
extern int fork(void);
extern int execve(const char *, char *const[], char *const[]);
extern int poll(struct pollfd *, unsigned long, int);
extern long read(int, void *, unsigned long);
extern long write(int, const void *, unsigned long);
extern int close(int);
extern int waitpid(int, int *, int);
extern int usleep(unsigned);
extern int getpid(void);
extern char *getenv(const char *);
extern int setenv(const char *, const char *, int);
extern char **environ;
extern int puts(const char *);
extern void exit(int) __attribute__((noreturn));
extern void _exit(int) __attribute__((noreturn));

enum { AF_UNIX = 1, SOCK_STREAM = 1, SOCK_SEQPACKET = 5, POLLIN = 1 };

static int launched[2], served[2];
volatile int counter = 1;
const char *const words[] = {"relayfork32", "helper"};  // .data.rel.ro, beside the GOT
// Sized so that, linked by lld at its default address, the GOT's page and the data's are the first two 4 KiB pages of
// a 16 KiB page, the .bss going on in the same one (the test checks the layout).
const volatile char pad[8192] = {1};
static volatile char big[65536];  // .bss past the data's page: anonymous memory, a second view in that host page

static void *wait_pipe(void *arg) {
    (void)arg;
    char byte;
    read(launched[0], &byte, 1);
    return 0;
}

static void *wait_poll(void *arg) {
    (void)arg;
    struct pollfd fd = {served[0], POLLIN, 0};
    poll(&fd, 1, -1);
    return 0;
}

static void check(int ok, const char *what) {
    if (!ok) {
        puts(what);
        exit(1);
    }
}

__attribute__((force_align_arg_pointer)) void _start(void) {
    if (getenv("RELAYFORK32_HELPER")) {
        usleep(300000);
        exit(0);
    }
    int packet[2];
    check(pipe(launched) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, served) == 0 &&
          socketpair(AF_UNIX, SOCK_SEQPACKET, 0, packet) == 0, "relayfork32: no channels");
    unsigned long a, b;
    check(pthread_create(&a, 0, wait_pipe, 0) == 0 && pthread_create(&b, 0, wait_poll, 0) == 0, "relayfork32: no threads");
    int worker = fork();
    check(worker >= 0, "relayfork32: no worker");
    if (!worker) {
        close(packet[0]);
        struct pollfd fd = {packet[1], POLLIN, 0};
        for (const char *next = "!abcde"; *next; next++) {
            char byte;
            if (poll(&fd, 1, -1) != 1 || read(packet[1], &byte, 1) != 1 || byte != *next) _exit(2);
        }
        _exit(0);
    }
    close(packet[1]);
    int helper = fork();
    check(helper >= 0, "relayfork32: no helper");
    if (!helper) {
        char *const argv[] = {"/tmp/pinguin-fex/relayfork32", 0};
        setenv("RELAYFORK32_HELPER", "1", 1);
        execve(argv[0], argv, environ);
        _exit(3);
    }
    // What a launcher does next: calls through its GOT, uses its data and its .bss.
    long sum = 0;
    for (int i = 0; i < 200; i++) {
        sum += getpid() + words[i & 1][0] + pad[i];
        counter++;
        big[i * 256] = (char)i;
        if (i % 20 == 0) usleep(5000);
    }
    for (const char *next = "!abcde"; *next; next++) check(write(packet[0], next, 1) == 1, "relayfork32: no packet");
    int status = 0;
    check(waitpid(worker, &status, 0) == worker && status == 0, "relayfork32: worker status");
    check(waitpid(helper, &status, 0) == helper && status == 0, "relayfork32: helper status");
    check(write(launched[1], "x", 1) == 1 && write(served[1], "x", 1) == 1, "relayfork32: threads not woken");
    pthread_join(a, 0);
    pthread_join(b, 0);
    check(counter == 201 && sum > 0, "relayfork32: data lost");
    puts("relayfork32: ok");
    exit(0);
}
