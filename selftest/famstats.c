// FEX's compiler counters read by the host while a family takes turns (tests/test_native_family.py). The parent maps
// them and writes 1111; its fork child writes 4242 in its copy and registers them (0x4d46 op 4, as FEX does), then
// forks children that write 9999 in theirs and end, again and again, while the parent wakes up every 200 microseconds.
// The host reads the session's counters meanwhile (PINGUIN_TEST_SESSION_ACTIVITY): every value it reads must be the
// child's. On an iPhone the host read them while another member's memory was in place, and faulted (Tomb Raider's
// launcher, whose zygote forked a renderer that ended at once).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { JIT = 0x4d46, ROUNDS = 300 };

int main(void) {
    volatile uint64_t *stats = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stats == MAP_FAILED) return 1;
    stats[0] = 2;  // version 2: ten words
    stats[1] = 1111;
    pid_t child = fork();
    if (child < 0) return 2;
    if (child == 0) {
        stats[1] = 4242;
        if (syscall(JIT, 4, (long)stats, 0)) {
            printf("famstats: the counters were not registered\n");
            return 3;
        }
        for (int i = 0; i < ROUNDS; i++) {
            pid_t g = fork();
            if (g < 0) return 4;
            if (g == 0) {
                stats[1] = 9999;
                for (volatile int k = 0; k < 20000; k++) {}
                _exit(0);
            }
            int status;
            if (waitpid(g, &status, 0) != g || status) return 5;
        }
        return stats[1] == 4242 ? 0 : 6;
    }
    int status = -1;
    long wakes = 0;
    while (waitpid(child, &status, WNOHANG) == 0) {
        stats[2]++;
        struct timespec t = {0, 200000};
        nanosleep(&t, NULL);
        wakes++;
    }
    printf("famstats: the child ended with %d after %ld wakes of its parent, which still has %llu\n", status, wakes,
           (unsigned long long)stats[1]);
    if (status || stats[1] != 1111) return 7;
    printf("famstats ok\n");
    return 0;
}
