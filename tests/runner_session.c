#include "pinguin.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

// Two sessions at once: pinguin_native_signal_session ends the first and everything it started, the second runs on.
struct run { pinguin_native_config cfg; int status; };

static void *run(void *arg) {
    struct run *r = arg;
    r->status = pinguin_native_run(&r->cfg);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *env[] = {"PATH=/usr/bin:/bin", NULL};
    const char *game[] = {"/usr/bin/bash", "-c", "sleep 600 & sleep 600 & wait", NULL};
    const char *other[] = {"/usr/bin/bash", "-c", "sleep 20; exit 5", NULL};
    int pid = 0;
    struct run a = {.cfg = {.root = argv[1], .argv = game, .envp = env, .stdio = {0, 1, 2}, .log_fd = 2, .pid = &pid}};
    struct run b = {.cfg = {.root = argv[1], .argv = other, .envp = env, .stdio = {0, 1, 2}, .log_fd = 2}};
    pthread_t ta, tb;
    if (pthread_create(&ta, NULL, run, &a) || pthread_create(&tb, NULL, run, &b)) return 3;
    for (int i = 0; i < 600 && !__atomic_load_n(&pid, __ATOMIC_ACQUIRE); i++) usleep(100 * 1000);
    if (!pid) return 4;
    sleep(8);  // the shell's two children have started
    int signalled = pinguin_native_signal_session(pid, SIGKILL);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    fprintf(stderr, "session %d: %d processes signalled, status %d; other session status %d\n", pid, signalled,
            a.status, b.status);
    if (signalled != 3) return 5;
    if (!WIFSIGNALED(a.status) || WTERMSIG(a.status) != SIGKILL) return 6;
    return WIFEXITED(b.status) && WEXITSTATUS(b.status) == 5 ? 0 : 7;
}
