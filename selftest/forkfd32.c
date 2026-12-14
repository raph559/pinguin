// For tests/test_native_x86.py: a parent forks a child that receives descriptors over a socket at once, as Chromium's
// zygote hands a new renderer its channel, while both run their first x87 code, which makes FEX read their libraries'
// files to classify them (X87ReducedPrecisionLibraries). On build 321 Tomb Raider's zygote killed its renderer right
// after the fork ("FileDescriptorSet destroyed with unconsumed descriptors"). The child checks that each descriptor it
// received, a socket as Chromium's channels are, still reads what the parent wrote into it, before and after its
// x87 code ran:
//     forkfd32 CHILD-LIBRARY PARENT-LIBRARY
// It links to the Steam runtime's i386 libc, without i386 headers.
typedef __SIZE_TYPE__ size_t;
typedef int ssize_t;
struct iovec { void *base; size_t len; };
struct msghdr {
    void *name;
    unsigned namelen;
    struct iovec *iov;
    size_t iovlen;
    void *control;
    size_t controllen;
    int flags;
};
struct cmsghdr { size_t len; int level, type; };
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
extern int socketpair(int, int, int, int *);
extern ssize_t sendmsg(int, const struct msghdr *, int);
extern ssize_t recvmsg(int, struct msghdr *, int);
extern ssize_t write(int, const void *, size_t);
extern ssize_t read(int, void *, size_t);
extern int close(int);
extern int fork(void);
extern int waitpid(int, int *, int);
extern void _exit(int);
extern int *__errno_location(void);

enum { FDS = 3 };

// Sends or receives FDS descriptors and one byte.
static int pass(int sock, int *fds, int receive) {
    char byte = 'f';
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr h; char space[sizeof(struct cmsghdr) + FDS * sizeof(int)]; } control;
    struct msghdr m = {0, 0, &iov, 1, &control, sizeof(control), 0};
    if (!receive) {
        control.h.len = sizeof(control);
        control.h.level = 1;  // SOL_SOCKET
        control.h.type = 1;   // SCM_RIGHTS
        for (int i = 0; i < FDS; i++) ((int *)(&control.h + 1))[i] = fds[i];
        ssize_t n = sendmsg(sock, &m, 0);
        if (n != 1) printf("forkfd32: sendmsg gave %d, errno %d\n", n, *__errno_location());
        return n == 1;
    }
    ssize_t n = recvmsg(sock, &m, 0);
    if (n != 1 || control.h.len != sizeof(control) || control.h.type != 1) {
        printf("forkfd32: recvmsg gave %d, errno %d, control %u bytes, type %d\n", n, *__errno_location(),
               (unsigned)control.h.len, control.h.type);
        return 0;
    }
    for (int i = 0; i < FDS; i++) fds[i] = ((int *)(&control.h + 1))[i];
    return 1;
}

// Reads what the parent wrote into channel i: "chan i, part p".
static int reads_back(int fd, int i, int part) {
    char got[16], want[16] = "chan ?, part ?";
    want[5] = (char)('0' + i);
    want[13] = (char)('0' + part);
    for (size_t at = 0; at < 14;) {
        ssize_t n = read(fd, got + at, 14 - at);
        if (n <= 0) return 0;
        at += (size_t)n;
    }
    for (int k = 0; k < 14; k++)
        if (got[k] != want[k]) return 0;
    return 1;
}

static void (*tiny_of(const char *path))(double *) {
    void *h = dlopen(path, 2 /* RTLD_NOW */);
    if (!h) {
        printf("forkfd32: no %s: %s\n", path, dlerror());
        return 0;
    }
    return (void (*)(double *))dlsym(h, "tiny");
}

int main(int argc, char **argv) {
    void (*child_x87)(double *) = argc > 2 ? tiny_of(argv[1]) : 0;
    void (*parent_x87)(double *) = argc > 2 ? tiny_of(argv[2]) : 0;
    int sv[2], channels[FDS][2], sent[FDS];
    if (!child_x87 || !parent_x87 || socketpair(1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, sv)) return 2;
    for (int i = 0; i < FDS; i++) {
        if (socketpair(1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, channels[i])) return 2;
        sent[i] = channels[i][0];
    }
    int pid = fork();
    if (pid < 0) return 2;
    if (pid == 0) {
        int fds[FDS];
        close(sv[0]);
        if (!pass(sv[1], fds, 1)) _exit(10);
        for (int i = 0; i < FDS; i++)
            if (!reads_back(fds[i], i, 1)) _exit(20 + i);
        double r = -1;
        child_x87(&r);  // this library's first x87 code: FEX reads its file now
        for (int i = 0; i < FDS; i++)
            if (!reads_back(fds[i], i, 2)) _exit(30 + i);
        _exit(0);
    }
    close(sv[1]);
    char line[16] = "chan ?, part ?";
    for (int part = 1; part <= 2; part++) {
        for (int i = 0; i < FDS; i++) {
            line[5] = (char)('0' + i);
            line[13] = (char)('0' + part);
            if (write(channels[i][1], line, 14) != 14) return 2;
        }
        if (part == 1) {
            if (!pass(sv[0], sent, 0)) return 3;
            double r = -1;
            parent_x87(&r);  // the parent's first x87 code at the same time
        }
    }
    int status = -1;
    if (waitpid(pid, &status, 0) != pid) return 4;
    printf("forkfd32: child exit status %d\n", status);
    printf("forkfd32: %s\n", status == 0 ? "ok" : "FAIL");
    return status != 0;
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
