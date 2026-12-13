// For tests/test_native_x86.py: an i386 program starts and joins three threads, six times over, alone or after a
// fork whose child ends at once or waits for the parent to finish. Each new thread gets a JIT buffer from FEX with a
// guard page at its end; on 4 KiB host pages that guard reached past the buffer into the next mapping, and about one
// run in two crashed (tools/fex/guard4k.patch). It links to the Steam runtime's i386 libc, without i386 headers.
//     x86threadrounds32 [nofork|exit|wait]
typedef __SIZE_TYPE__ size_t;
typedef unsigned long pthread_t;
extern int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
extern int pthread_join(pthread_t, void **);
extern int fork(void);
extern int pipe(int[2]);
extern long read(int, void *, size_t);
extern int close(int);
extern void _exit(int) __attribute__((noreturn));
extern int waitpid(int, int *, int);
extern int strcmp(const char *, const char *);
extern void *memset(void *, int, size_t);
extern int usleep(unsigned);
extern int puts(const char *);

enum { ROUNDS = 6, THREADS = 3 };
static char area[THREADS][8192];

static void *work(void *arg) {
    long k = (long)arg;
    for (int i = 0; i < 200; i++) memset(area[k], (int)('a' + k), sizeof(area[k]));
    usleep(2000);
    return arg;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "wait";
    int p[2];
    if (pipe(p)) return 9;
    int pid = strcmp(mode, "nofork") ? fork() : 1;
    if (pid < 0) return 7;
    if (!pid) {
        close(p[1]);
        char c;
        if (strcmp(mode, "exit")) (void)read(p[0], &c, 1);
        _exit(0);
    }
    close(p[0]);
    for (int r = 0; r < ROUNDS; r++) {
        pthread_t t[THREADS];
        for (long k = 0; k < THREADS; k++)
            if (pthread_create(&t[k], 0, work, (void *)k)) {
                puts("x86threadrounds32: pthread_create failed");
                return 1;
            }
        for (int k = 0; k < THREADS; k++) pthread_join(t[k], 0);
    }
    close(p[1]);
    int status;
    if (strcmp(mode, "nofork") && (waitpid(pid, &status, 0) != pid || status)) return 8;
    puts("x86threadrounds32: ok");
    return 0;
}

// What crt1.o does for a program linked without it (glibc's sysdeps/i386/start.S, position dependent).
__asm__(".globl _start\n"
        "_start:\n"
        "  xorl %ebp, %ebp\n"
        "  popl %esi\n"
        "  movl %esp, %ecx\n"
        "  andl $-16, %esp\n"
        "  pushl %eax\n"
        "  pushl %esp\n"
        "  pushl %edx\n"
        "  pushl $0\n"
        "  pushl $0\n"
        "  pushl %ecx\n"
        "  pushl %esi\n"
        "  pushl $main\n"
        "  call __libc_start_main\n"
        "  hlt\n");
