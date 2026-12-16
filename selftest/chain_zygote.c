// chain.py's zygote, started with exec, as Garry's Mod's browser starts Awesomium's. It answers each "fork" request of
// the launcher with the pid of a renderer it forks; a renderer never execs. A renderer is three threads, as in build
// 306: its main thread and a "VC manager" thread wait on condition variables while its IO thread talks to the
// launcher's IO thread over its own stream, waiting in epoll without a timeout (with ZFD, also on a pipe the zygote can
// write), and feeds the worker one byte per round. Writes after the fork stay private to each side. STOP: the IO
// thread waits to be ended by a signal after its last round. The zygote answers "reaped" with each renderer's end.
// argv: fd7 fd6 ZFD STOP ROUNDS fd14 for each renderer (at most 4)
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static char page[65536];
static int g6, g14, zread, zfd, stop, rounds;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int io_done, io_code, quit;

static void finish_io(int code) {
    pthread_mutex_lock(&lock);
    io_done = 1;
    io_code = code;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
}

static void *io(void *argument) {
    (void)argument;
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN, .data.fd = g14};
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, g14, &e)) return finish_io(10), NULL;
    e.data.fd = zread;
    if (zfd && epoll_ctl(ep, EPOLL_CTL_ADD, zread, &e)) return finish_io(10), NULL;
    for (int i = 0; i < rounds; i++) {
        char buf[32], want[16];
        int n = snprintf(buf, sizeof(buf), "ping%d", i);
        if (send(g14, buf, n, 0) != n) return finish_io(11), NULL;
        struct epoll_event got;
        if (epoll_wait(ep, &got, 1, -1) != 1 || got.data.fd != g14) return finish_io(12), NULL;
        n = snprintf(want, sizeof(want), "pong%d", i);
        if (recv(g14, buf, sizeof(buf), 0) != n || memcmp(buf, want, n)) return finish_io(13), NULL;
        if (send(g6, "m", 1, 0) != 1) return finish_io(14), NULL;
        if (memcmp(page, "gggg", 4) || memcmp(page + 4, "zzzz", 4)) return finish_io(15), NULL;
    }
    if (stop) {
        if (send(g14, "stay", 4, 0) != 4) return finish_io(16), NULL;
        for (;;) pause();
    }
    finish_io(0);
    return NULL;
}

static void *vc_manager(void *argument) {
    (void)argument;
    pthread_mutex_lock(&lock);
    while (!quit) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void renderer(void) {
    memcpy(page, "gggg", 4);
    pthread_t threads[2];
    if (pthread_create(&threads[0], NULL, vc_manager, NULL) || pthread_create(&threads[1], NULL, io, NULL)) _exit(3);
    pthread_mutex_lock(&lock);
    while (!io_done) pthread_cond_wait(&cond, &lock);
    quit = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    _exit(io_code);
}

int main(int argc, char **argv) {
    if (argc < 7 || argc > 10) return 2;
    int z7 = atoi(argv[1]);
    g6 = atoi(argv[2]);
    zfd = atoi(argv[3]);
    stop = atoi(argv[4]);
    rounds = atoi(argv[5]);
    int renderers = argc - 6;
    memset(page, 'z', sizeof(page));
    int zp[2];
    if (pipe(zp)) return 2;
    char buf[64];
    pid_t kids[4];
    for (int k = 0; k < renderers; k++) {
        if (recv(z7, buf, sizeof(buf), 0) != 4 || memcmp(buf, "fork", 4)) return 2;
        pid_t g = fork();
        if (g < 0) return 2;
        if (!g) {
            close(z7);
            close(zp[1]);
            zread = zp[0];
            g14 = atoi(argv[6 + k]);
            renderer();
        }
        kids[k] = g;
        memcpy(page + 4, "Zzzz", 4);  // in the zygote after the fork: never seen by a renderer
        int n = snprintf(buf, sizeof(buf), "%d", g);
        if (send(z7, buf, n, 0) != n) return 3;
        memcpy(page + 4, "zzzz", 4);
    }
    close(zp[0]);
    int n = snprintf(buf, sizeof(buf), "reaped");
    for (int k = 0; k < renderers; k++) {
        int status;
        if (waitpid(kids[k], &status, 0) != kids[k]) return 3;
        n += snprintf(buf + n, sizeof(buf) - n, " %d",
                      WIFSIGNALED(status) ? WTERMSIG(status) : 100 + WEXITSTATUS(status));
    }
    if (memcmp(page, "zzzz", 4)) return 4;
    return send(z7, buf, n, 0) == n ? 0 : 3;
}
