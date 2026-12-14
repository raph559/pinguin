// Threads busy in their own code while the main thread forks, three times (tests/test_native_threads.py): each fork
// must succeed even when the threads are slow to stop for it (PINGUIN_NATIVE_TEST_SLOW_PARK, as under heavy load).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { THREADS = 4, FORKS = 3 };
static volatile int stop;
static volatile unsigned long work[THREADS];

static void *spin(void *arg) {
    long k = (long)arg;
    while (!stop) work[k]++;
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_t t[THREADS];
    for (long k = 0; k < THREADS; k++)
        if (pthread_create(&t[k], NULL, spin, (void *)k)) return 3;
    usleep(100000);
    int failed = 0;
    for (int i = 0; i < FORKS && !failed; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("forkbusy: fork %d failed: %s\n", i, strerror(errno));
            failed = 1;
            break;
        }
        if (!pid) _exit(7);
        int status = -1;
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 7) {
            printf("forkbusy: child %d ended with status 0x%x\n", i, status);
            failed = 1;
        }
    }
    stop = 1;
    for (int k = 0; k < THREADS; k++) pthread_join(t[k], NULL);
    for (int k = 0; k < THREADS; k++)
        if (!work[k]) failed = 1;
    puts(failed ? "forkbusy failed" : "forkbusy ok");
    return failed;
}
