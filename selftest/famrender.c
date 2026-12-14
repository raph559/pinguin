// FEX's code memory from the layer (0x4d46, core/jitpool.c) shared by a program and the processes it forks without exec,
// as Garry's Mod's game and its renderers share it (tests/test_native_family.py: a pool of 272 MiB, as on an iPhone).
// Each fork asks for code memory as FEX does: a new buffer of 16 MiB, then half when refused, down to 4 MiB; a full
// buffer grows in place (twice its size, then less) or is replaced by one twice its size, its code thrown away. As on
// the iPhone: the program holds 64 MiB; two forks come that compile nearly nothing, then a renderer that needs 64 MiB and
// compiles 2 MiB more each round; the program grows to 128 MiB in place; then two renderers come, one after the other,
// that need 12 MiB each. There the late renderers got 4 to 12 MiB, and FEX replaced their buffers every 0.3 to 1 s.
// Here each must end with 12 MiB and no buffer replaced in its last ten rounds; the heavy one may be replaced, held to
// its share.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { JIT = 0x4d46, MIB = 1 << 20, MAX_SIZE = 192 * MIB, FORKS = 5, IDLE = 2, HEAVY = 2 };
static const char *const names[FORKS] = {"idle fork 1", "idle fork 2", "heavy renderer", "renderer 1", "renderer 2"};
static const long working[FORKS] = {0, 0, 64 * MIB, 12 * MIB, 12 * MIB};

struct result { volatile long first, size, rounds, replaced, recent[10], failed; };
static struct result *res;
static volatile int *stop;

static long jit(long op, long a, long b) {
    long r = syscall(JIT, op, a, b);
    return r == -1 ? -errno : r;
}

static void nap(long ms) {
    struct timespec t = {0, ms * 1000000};
    nanosleep(&t, NULL);
}

// CodeBuffer's constructor: the size asked, then half, down to 4 MiB.
static long take(long size, long *got) {
    for (long t = size; t >= 4 * MIB; t /= 2) {
        long rx = jit(1, t, 0);
        if (rx > 0) {
            *got = t;
            return rx;
        }
    }
    return -1;  // FEX would fall back to memory of its own
}

struct buffer { long rx, size, used; };

// CodeBuffer::TryGrowInPlace.
static int grow(struct buffer *b, long needed) {
    if (b->size >= MAX_SIZE) return 0;
    long target = 2 * b->size > needed ? 2 * b->size : (needed + 4 * MIB - 1) / (4 * MIB) * (4 * MIB);
    if (target > MAX_SIZE) target = MAX_SIZE;
    while (target >= needed && target > b->size) {
        if (jit(6, b->rx, target) == 0) {
            b->size = target;
            return 1;
        }
        long delta = target - b->size;
        if (delta <= 4 * MIB) break;
        target = b->size + (delta / 2 + 4 * MIB - 1) / (4 * MIB) * (4 * MIB);
    }
    return 0;
}

// A round: the fork compiles again what its buffer lost of what it needs, and churn more; a full buffer grows or is
// replaced (StartLargerCodeBuffer), its code thrown away. Returns how many buffers were replaced.
static int round_of(struct buffer *b, long need, long churn, volatile long *failed) {
    int replaced = 0;
    long goal = (b->used > need ? b->used : need) + churn;
    while (b->used < goal) {
        if (b->used + MIB > b->size && !grow(b, b->used + MIB)) {
            long got = 0, rx = take(2 * b->size < MAX_SIZE ? 2 * b->size : MAX_SIZE, &got);
            if (rx < 0) {
                (*failed)++;
                return replaced;
            }
            jit(2, b->rx, 0);
            *b = (struct buffer){rx, got, 0};
            goal = need;
            if (++replaced >= 6) return replaced;  // it never fits
            continue;
        }
        b->used += MIB;
    }
    return replaced;
}

static void fork_body(int k) {
    struct result *r = &res[k];
    struct buffer b = {0, 0, 0};
    long got = 0;
    b.rx = take(16 * MIB, &got);  // FEX's fresh buffer after a fork (forkbuffer.patch)
    b.size = got;
    r->first = got;
    if (b.rx < 0) r->failed++;
    while (!*stop) {
        int replaced = b.rx > 0 && working[k] ? round_of(&b, working[k], k == HEAVY ? 2 * MIB : 0, &r->failed) : 0;
        r->replaced += replaced;
        r->recent[r->rounds % 10] = replaced;
        r->size = b.size;
        r->rounds++;
        nap(20);
    }
    _exit(0);
}

static int wait_rounds(int k, long rounds) {
    for (int i = 0; i < 1500 && res[k].rounds < rounds; i++) nap(10);
    return res[k].rounds >= rounds;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int64_t delta;
    if (jit(0, (long)&delta, 0) < 0) {
        puts("famrender: no code memory from the layer");
        return 2;
    }
    long mine = jit(1, 16 * MIB, 0);
    if (mine < 0 || jit(6, mine, 32 * MIB) || jit(6, mine, 64 * MIB)) {
        puts("famrender: the program could not have 64 MiB");
        return 3;
    }
    void *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 4;
    stop = shared;
    res = (struct result *)((char *)shared + 64);
    pid_t pids[FORKS];
    int arrived = 1, grew = 0;
    for (int k = 0; k < FORKS && arrived; k++) {
        if (k == HEAVY + 1) grew = jit(6, mine, 128 * MIB) == 0;  // the program grows past what the forks took
        pids[k] = fork();
        if (pids[k] < 0) return 5;
        if (!pids[k]) fork_body(k);
        arrived = wait_rounds(k, 3);  // one after another, each once it runs
    }
    arrived = arrived && wait_rounds(FORKS - 1, 33);
    *stop = 1;
    for (int k = 0; k < FORKS; k++) waitpid(pids[k], NULL, 0);
    printf("famrender: the program grew from 64 to 128 MiB in place: %s\n", grew ? "yes" : "no");
    int ok = arrived && grew;
    for (int k = 0; k < FORKS; k++) {
        long recent = 0;
        for (int i = 0; i < 10; i++) recent += res[k].recent[i];
        printf("famrender: %s took %ld MiB first, holds %ld MiB after %ld rounds, %ld buffers replaced (%ld in its "
               "last ten rounds)%s\n", names[k], res[k].first / MIB, res[k].size / MIB, res[k].rounds, res[k].replaced,
               recent, res[k].failed ? ", short of host code memory" : "");
        if (k < IDLE) ok &= res[k].first == 4 * MIB;
        if (k > HEAVY) ok &= res[k].size >= working[k] && recent == 0 && !res[k].failed;
    }
    puts(ok ? "famrender ok" : "famrender failed");
    return ok ? 0 : 1;
}
