// FEX's code memory from the layer (0x4d46, core/jitpool.c), shared by a program and a child it forked without exec,
// as Garry's Mod and its Awesomium renderers share it (tests/test_native_family.py, a pool of 128 MiB). The child's
// first buffer is 4 MiB, where the program's can still grow in place; alone, the child may have a buffer past 32 MiB
// while the program keeps room to double its own, and not once that room is all the pool has, when a buffer of its
// share (4 MiB) is still given.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { JIT = 0x4d46, MIB = 1 << 20 };

static long jit(long op, long a, long b) {
    long r = syscall(JIT, op, a, b);
    return r == -1 ? -errno : r;
}

static int to_child[2], to_parent[2];

static void say_to(int fd, long v) {
    if (write(fd, &v, sizeof(v)) != sizeof(v)) _exit(20);
}

static long hear(int fd) {
    long v;
    if (read(fd, &v, sizeof(v)) != sizeof(v)) _exit(21);
    return v;
}

static int child(void) {
    long eight = jit(1, 8 * MIB, 0);  // its first buffer, while the program's is 16 MiB: held to 4 MiB
    long small = jit(1, 4 * MIB, 0);
    say_to(to_parent[1], eight);
    long roomy = jit(1, 40 * MIB, 0);  // past 32 MiB, with room for the program to double
    say_to(to_parent[1], small);
    say_to(to_parent[1], roomy);
    if (roomy > 0) jit(2, roomy, 40 * MIB);
    hear(to_child[0]);                   // the program has grown to 64 MiB
    long tight = jit(1, 40 * MIB, 0);  // past 32 MiB: the program could no longer double
    long under = jit(1, 4 * MIB, 0);  // its share: still given
    say_to(to_parent[1], tight);
    say_to(to_parent[1], under);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int64_t delta;
    if (jit(0, (long)&delta, 0) < 0) {
        puts("fampool: no code memory from the layer");
        return 2;
    }
    long mine = jit(1, 16 * MIB, 0);
    if (mine < 0) return 3;
    if (pipe(to_child) || pipe(to_parent)) return 4;
    pid_t pid = fork();
    if (pid < 0) return 5;
    if (!pid) _exit(child());
    long eight = hear(to_parent[0]), small = hear(to_parent[0]), roomy = hear(to_parent[0]);
    long grown = jit(6, mine, 64 * MIB);  // in place
    say_to(to_child[1], 1);
    long tight = hear(to_parent[0]), under = hear(to_parent[0]);
    int status = -1;
    if (waitpid(pid, &status, 0) != pid) return 6;
    printf("fampool: the child's first buffer of 8 MiB: %s\n", eight > 0 ? "given" : "refused");
    printf("fampool: the program's buffer at 0x%lx, the child's of 4 MiB at 0x%lx (%ld MiB above)\n", mine, small,
           small > mine ? (small - mine) / MIB : -1);
    printf("fampool: the child past 32 MiB with room: %s\n", roomy > 0 ? "given" : "refused");
    printf("fampool: the program doubles in place twice: %s (%ld)\n", grown == 0 ? "done" : "refused", grown);
    printf("fampool: the child past 32 MiB once the program needs the room: %s\n", tight > 0 ? "given" : "refused");
    printf("fampool: the child's share of 4 MiB then: %s\n", under > 0 ? "given" : "refused");
    int ok = status == 0 && eight == -ENOMEM && small > 0 && small - mine >= 64 * MIB && roomy > 0 && grown == 0 &&
             tight == -ENOMEM && under > 0;
    puts(ok ? "fampool ok" : "fampool failed");
    return ok ? 0 : 1;
}
