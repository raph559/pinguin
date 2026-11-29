// A JIT's memory across a fork, as FEX's: another thread emits and runs code throughout, the child writes and
// runs code in the parent's area, starts a program or frees the area, and the parent then writes again. Every
// write and call must work, under 16 KiB host pages (tests/test_native_mm.py).
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SMALL 4096
static uint8_t *area;
static const char *step = "start";

static void crashed(int sig, siginfo_t *info, void *context) {
    printf("jitfork: fault at offset 0x%lx during: %s\n", (unsigned long)((uint8_t *)info->si_addr - area), step);
    fflush(stdout);
    _exit(3);
}

// mov w0, #value; ret
static void put_code(long offset, unsigned value) {
    uint32_t *at = (uint32_t *)(area + offset);
    at[0] = 0x52800000u | (value << 5);
    at[1] = 0xd65f03c0u;
    __builtin___clear_cache((char *)at, (char *)(at + 2));
}

static unsigned run(long offset) { return ((unsigned (*)(void))(area + offset))(); }
static volatile int stop;
// Another thread of the parent emits and runs code of its own all along, as a JIT compiler thread does.
static void *busy(void *unused) {
    for (unsigned i = 0; !stop; i++) {
        uint32_t *at = (uint32_t *)(area + 40 * SMALL + (i % 256) * 16);
        at[0] = 0x52800000u | ((i & 0xff) << 5); at[1] = 0xd65f03c0u;
        __builtin___clear_cache((char *)at, (char *)(at + 2));
        if (((unsigned (*)(void))at)() != (i & 0xff)) { puts("jitfork: busy thread ran wrong code"); _exit(7); }
    }
    return unused;
}

static void check(const char *what, long offset, unsigned value) {
    step = what;
    put_code(offset, value);
    if (run(offset) != value) {
        printf("jitfork: %s: wrong code ran\n", what);
        exit(4);
    }
}

int main(int argc, char **argv) {
    struct sigaction action = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    long size = 64 * SMALL;
    area = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return 2;
    pthread_t thread;
    pthread_create(&thread, NULL, busy, NULL);
    for (int round = 0; round < 12; round++) {
        long used = (round % 6) * 3 * SMALL, fresh = used + 8 * SMALL + 256, beside = used + 64;
        check("parent: first write", used, 10);
        pid_t child = fork();
        if (!child) {
            if (run(used) != 10) _exit(9);
            check("child: beside the parent's code", beside, 20);
            check("child: in a page nothing used", fresh, 21);
            check("child: over the parent's code", used, 22);
            if (round % 3 == 2) munmap(area, size);
            if (round & 1) execl("/usr/bin/true", "true", (char *)NULL);
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        if (status) {
            printf("jitfork: child ended with 0x%x\n", status);
            return 5;
        }
        step = "parent: run after the fork";
        if (run(used) != 10) {
            printf("jitfork: the child's code stayed\n");
            return 6;
        }
        check("parent: over its code after the fork", used, 30);
        check("parent: beside", beside, 31);
        check("parent: where the child wrote in an unused page", fresh, 32);
        check("parent: same page, other place", used + 2048, 33);
    }
    stop = 1;
    pthread_join(thread, NULL);
    puts("jitfork: all writes and calls worked");
    return 0;
}
