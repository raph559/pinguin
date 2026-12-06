// For the app's FEX test: non-PIE x86-64 ET_EXEC loaded at 0x400000. Exercises .rodata/.data/.bss below 4 GiB,
// VDSO, heap, pthreads + futex mutex in .bss, signals, and fork+execv; exits 7 on pass.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char ro_msg[] = "nonpie-rodata-ok";
static int data_val = 12345;
static int bss_arr[2048];
static struct timespec bss_ts;
static pthread_mutex_t bss_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int bss_counter = 0;
static volatile sig_atomic_t sig_seen = 0;

static void on_usr1(int sig) {
    (void)sig;
    sig_seen = 1;
}

static void *worker(void *arg) {
    int n = *(int *)arg;
    for (int i = 0; i < n; i++) {
        pthread_mutex_lock(&bss_mtx);
        bss_counter++;
        pthread_mutex_unlock(&bss_mtx);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--child") == 0) {
        printf("x86 non-PIE child ok (%s)\n", ro_msg);
        return 42;
    }

    uintptr_t p_main = (uintptr_t)&main;
    uintptr_t p_ro = (uintptr_t)ro_msg;
    uintptr_t p_bss = (uintptr_t)bss_arr;
    printf("x86 non-PIE at main=0x%lx ro=0x%lx bss=0x%lx\n",
           (unsigned long)p_main, (unsigned long)p_ro, (unsigned long)p_bss);
    if (p_main >= (1ULL << 32) || p_ro >= (1ULL << 32) || p_bss >= (1ULL << 32)) {
        printf("FAIL: non-PIE addresses not < 4 GiB\n");
        return 1;
    }
    if (data_val != 12345) { printf("FAIL: data_val=%d\n", data_val); return 1; }
    for (int i = 0; i < 2048; i++) {
        if (bss_arr[i] != 0) { printf("FAIL: bss[%d]=%d\n", i, bss_arr[i]); return 1; }
    }

    char *heap = malloc(65536);
    if (!heap) { printf("FAIL: malloc\n"); return 1; }
    memset(heap, 0x5A, 65536);
    if ((unsigned char)heap[60000] != 0x5A) { printf("FAIL: heap\n"); return 1; }
    free(heap);

    if (clock_gettime(CLOCK_MONOTONIC, &bss_ts) != 0 || bss_ts.tv_sec < 0) {
        printf("FAIL: clock_gettime into .bss\n");
        return 1;
    }

    pthread_t th[4];
    int iters = 1000;
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&th[i], NULL, worker, &iters) != 0) { printf("FAIL: pthread_create\n"); return 1; }
    }
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    if (bss_counter != 4000) { printf("FAIL: bss_counter=%d\n", bss_counter); return 1; }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) { printf("FAIL: sigaction\n"); return 1; }
    raise(SIGUSR1);
    if (!sig_seen) { printf("FAIL: SIGUSR1 not delivered\n"); return 1; }

    pid_t pid = fork();
    if (pid < 0) { printf("FAIL: fork\n"); return 1; }
    if (pid == 0) {
        char *cargv[] = { argv[0], "--child", NULL };
        execv(argv[0], cargv);
        _exit(99);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 42) {
        printf("FAIL: child status=0x%x\n", status);
        return 1;
    }

    printf("x86 non-PIE ok (counter=%d sig=%d child=42)\n", bss_counter, (int)sig_seen);
    return 7;
}
