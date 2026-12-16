// FEX's code memory from the layer (0x4d46, core/jitpool.c) in a family: the parent gives back code memory a child it
// forked without exec still runs, then starts a program (fork and exec, outside the family) that takes code memory
// and runs code of its own there while the parent and the child take turns (tests/test_native_family.py). The layer
// must not give that program what the child still holds: a switch would write the child's code over its own. On an
// iPad, Garry's Mod's renderers ran code so written by the game's family and crashed.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { JIT = 0x4d46, SIZE = 2 << 20 };
static int64_t delta;  // where code is written, from where it runs

static long jit(long op, long a, long b) { return syscall(JIT, op, a, b); }

static void put(uint64_t rx, unsigned value) {  // mov w0, #value; ret
    uint32_t *at = (uint32_t *)(uintptr_t)(rx + delta);
    at[0] = 0x52800000u | (value << 5);
    at[1] = 0xd65f03c0u;
    __builtin___clear_cache((char *)(uintptr_t)rx, (char *)(uintptr_t)(rx + 8));
}

static unsigned run(uint64_t rx) { return ((unsigned (*)(void))(uintptr_t)rx)(); }

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// Runs the code at rx for `seconds`; returns how many runs gave another value than `want`.
static long runs_wrong(uint64_t rx, unsigned want, double seconds) {
    long wrong = 0;
    for (double end = now() + seconds; now() < end;)
        for (int i = 0; i < 2000; i++) wrong += run(rx) != want;
    return wrong;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (jit(0, (long)&delta, 0) < 0) {
        puts("famcode: no code memory from the layer");
        return 2;
    }
    if (argc > 1) {  // the program started afterwards
        long rx = jit(1, SIZE, 0);
        if (rx < 0) {
            printf("famcode: the program started afterwards got no code memory (%ld)\n", rx);
            return 3;
        }
        put((uint64_t)rx, 3);
        long wrong = runs_wrong((uint64_t)rx, 3, 3.0);
        printf("famcode: the program started afterwards took 0x%lx and %s\n", rx,
               wrong ? "ran code it did not write" : "ran its own code every time");
        jit(2, rx, SIZE);
        return wrong ? 4 : 0;
    }
    long rx = jit(1, SIZE, 0);
    if (rx < 0) {
        printf("famcode: no code memory (%ld)\n", rx);
        return 5;
    }
    put((uint64_t)rx, 1);
    if (run((uint64_t)rx) != 1) return 6;
    pid_t child = fork();
    if (child < 0) return 7;
    if (!child) {  // stays: runs the code memory as it was at the fork, its own copy
        long wrong = runs_wrong((uint64_t)rx, 1, 5.0);
        printf("famcode: the child %s\n", wrong ? "ran code it did not have" : "ran its code every time");
        _exit(wrong ? 8 : 0);
    }
    usleep(200000);
    if (jit(2, rx, SIZE)) {
        puts("famcode: the parent could not give its code memory back");
        return 9;
    }
    printf("famcode: the parent gave back 0x%lx\n", rx);
    pid_t later = fork();
    if (later < 0) return 10;
    if (!later) {
        execl(argv[0], argv[0], "afterwards", (char *)NULL);
        _exit(11);
    }
    // Busy, so that the parent and the child take turns with the memory while the program started afterwards runs.
    volatile unsigned long spin = 0;
    for (double end = now() + 4.0; now() < end;) spin++;
    int a = -1, b = -1;
    if (waitpid(child, &a, 0) != child || waitpid(later, &b, 0) != later) return 12;
    if (a || b) {
        printf("famcode: failed (child %d, the program started afterwards %d)\n", a, b);
        return 13;
    }
    puts("famcode ok");
    return 0;
}
