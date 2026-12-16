// tests/fixtures/chain.py in C, for hosts that cannot load the root's Python (the phone's low address space): a
// launcher P with IO threads, a launcher thread and a window thread from before its forks, forks a worker C1 that waits
// for the renderers, then starts a zygote Z (exec). P's launcher thread asks Z for RENDERERS renderers; Z forks each,
// never execing them, and answers with its pid. Each renderer talks to its own IO thread of P ROUNDS times and feeds
// C1. From the third round on, P's IO thread waits until the launcher has Z's answer; with two renderers, the second
// starts while the first waits for its fourth answer, and the first goes on only once the second has talked. WINDOW:
// each ping is drawn by P's window thread first. STOP: P ends the renderers with SIGTERM; Z reaps them.
// Environment: CHAIN_ZFD, CHAIN_STOP, CHAIN_RENDERERS, CHAIN_WINDOW, CHAIN_ZYGOTE. Prints "chain ok ..." and exits 0.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { ROUNDS = 5, MAX = 2 };
static int zfd, stop, renderers, window;
static const char *zygote;
static int pairs[MAX][2], s6[2], s7[2], win[2], ctl[2];
static char mine[65536];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, win_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int started, launched[MAX], talked[MAX], failed;
static pid_t renderer_pid[MAX];

static void fail(const char *what) {
    fprintf(stderr, "chain: %s\n", what);
    pthread_mutex_lock(&lock);
    failed = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}

static void set_flag(int *flag) {
    pthread_mutex_lock(&lock);
    *flag = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}

static int wait_flag(int *flag) {
    pthread_mutex_lock(&lock);
    while (!*flag && !failed) pthread_cond_wait(&changed, &lock);
    int ok = *flag;
    pthread_mutex_unlock(&lock);
    return ok;
}

static int expect(int fd, const char *want) {
    char buf[32];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    return n == (ssize_t)strlen(want) && !memcmp(buf, want, (size_t)n);
}

static void *io(void *arg) {
    int k = (int)(long)arg, fd = pairs[k][0];
    wait_flag(&started);
    for (int i = 0; i < ROUNDS; i++) {
        char want[16], out[16];
        snprintf(want, sizeof(want), "ping%d", i);
        if (!expect(fd, want)) return fail("io: wrong ping"), NULL;
        if (window) {
            pthread_mutex_lock(&win_lock);  // one drawing at a time: both IO threads share the window's socket
            int n = snprintf(out, sizeof(out), "%d", i);
            snprintf(want, sizeof(want), "drew %d", i);
            int ok = send(win[0], out, (size_t)n, 0) == n && expect(win[0], want);
            pthread_mutex_unlock(&win_lock);
            if (!ok) return fail("io: window"), NULL;
        }
        if (i == 2 && !wait_flag(&launched[k])) return fail("io: never launched"), NULL;
        if (k == 0 && i == 3 && renderers > 1 && !wait_flag(&talked[1])) return fail("io: second never talked"), NULL;
        int n = snprintf(out, sizeof(out), "pong%d", i);
        if (send(fd, out, (size_t)n, 0) != n) return fail("io: send"), NULL;
    }
    if (stop && !expect(fd, "stay")) return fail("io: no stay"), NULL;
    set_flag(&talked[k]);
    return NULL;
}

static void *drawing(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS * renderers; i++) {
        char buf[16], out[16];
        ssize_t n = recv(win[1], buf, sizeof(buf) - 1, 0);
        if (n <= 0) return fail("window: recv"), NULL;
        buf[n] = 0;
        int m = snprintf(out, sizeof(out), "drew %s", buf);
        if (send(win[1], out, (size_t)m, 0) != m) return fail("window: send"), NULL;
    }
    return NULL;
}

static void *launcher(void *arg) {
    (void)arg;
    wait_flag(&started);
    for (int k = 0; k < renderers; k++) {
        char buf[16];
        if (send(s7[0], "fork", 4, 0) != 4) return fail("launcher: send"), NULL;
        ssize_t n = recv(s7[0], buf, sizeof(buf) - 1, 0);
        if (n <= 0) return fail("launcher: recv"), NULL;
        buf[n] = 0;
        renderer_pid[k] = atoi(buf);
        set_flag(&launched[k]);
    }
    return NULL;
}

int main(void) {
    zfd = getenv("CHAIN_ZFD") && !strcmp(getenv("CHAIN_ZFD"), "1");
    stop = getenv("CHAIN_STOP") && !strcmp(getenv("CHAIN_STOP"), "1");
    window = getenv("CHAIN_WINDOW") && !strcmp(getenv("CHAIN_WINDOW"), "1");
    renderers = getenv("CHAIN_RENDERERS") ? atoi(getenv("CHAIN_RENDERERS")) : 1;
    zygote = getenv("CHAIN_ZYGOTE") ? getenv("CHAIN_ZYGOTE") : "/tmp/chain-zygote";
    if (renderers < 1 || renderers > MAX) return 2;
    memset(mine, 'p', sizeof(mine));
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s6) || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s7) ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, win) || pipe2(ctl, O_CLOEXEC))
        return 2;
    for (int k = 0; k < renderers; k++)
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pairs[k])) return 2;
    pthread_t threads[MAX + 2];
    int nthreads = 0;
    for (int k = 0; k < renderers; k++) pthread_create(&threads[nthreads++], NULL, io, (void *)(long)k);
    pthread_create(&threads[nthreads++], NULL, launcher, NULL);
    if (window) pthread_create(&threads[nthreads++], NULL, drawing, NULL);
    pid_t c1 = fork();
    if (!c1) {  // the worker: a startup byte from P, then one byte per round from the renderers
        close(ctl[1]);
        memcpy(mine, "cccc", 4);
        char go[2];
        int code = read(ctl[0], go, 2) == 2 && !memcmp(go, "go", 2) ? 0 : 2;
        int got = 0;
        char piece[16];
        while (got < ROUNDS * renderers) {
            ssize_t n = recv(s6[0], piece, sizeof(piece), 0);
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; i++) got += piece[i] == 'm';
        }
        if (got != ROUNDS * renderers) code = 3;
        if (memcmp(mine, "cccc", 4) || memcmp(mine + 4, "pppp", 4)) code = 4;
        _exit(code);
    }
    close(ctl[0]);
    pid_t z = fork();
    if (!z) {  // the zygote gets its ends without close-on-exec
        char args[MAX + 6][16];
        char *argv[MAX + 8];
        int fds[MAX + 2] = {s7[1], s6[1]};
        for (int k = 0; k < renderers; k++) fds[2 + k] = pairs[k][1];
        for (int i = 0; i < 2 + renderers; i++) fcntl(fds[i], F_SETFD, 0);
        argv[0] = (char *)zygote;
        snprintf(args[0], 16, "%d", s7[1]);
        snprintf(args[1], 16, "%d", s6[1]);
        snprintf(args[2], 16, "%d", zfd);
        snprintf(args[3], 16, "%d", stop);
        snprintf(args[4], 16, "%d", ROUNDS);
        for (int k = 0; k < renderers; k++) snprintf(args[5 + k], 16, "%d", pairs[k][1]);
        for (int i = 0; i < 5 + renderers; i++) argv[1 + i] = args[i];
        argv[6 + renderers] = NULL;
        execv(zygote, argv);
        _exit(127);
    }
    close(s7[1]);
    close(s6[1]);
    for (int k = 0; k < renderers; k++) close(pairs[k][1]);
    memcpy(mine + 4, "PPPP", 4);
    set_flag(&started);
    if (write(ctl[1], "go", 2) != 2) return 3;
    for (int i = 0; i < nthreads; i++) pthread_join(threads[i], NULL);
    if (failed) return 3;
    if (stop)
        for (int k = 0; k < renderers; k++) kill(renderer_pid[k], SIGTERM);
    char reaped[64], want[64];
    ssize_t n = recv(s7[0], reaped, sizeof(reaped) - 1, 0);
    reaped[n > 0 ? n : 0] = 0;
    int m = snprintf(want, sizeof(want), "reaped");
    for (int k = 0; k < renderers; k++) m += snprintf(want + m, sizeof(want) - (size_t)m, stop ? " 15" : " 100");
    if (strcmp(reaped, want)) { fprintf(stderr, "chain: reaped '%s', wanted '%s'\n", reaped, want); return 4; }
    int status;
    if (waitpid(c1, &status, 0) != c1 || status) { fprintf(stderr, "chain: worker status 0x%x\n", status); return 5; }
    if (waitpid(z, &status, 0) != z || status) { fprintf(stderr, "chain: zygote status 0x%x\n", status); return 6; }
    if (memcmp(mine, "pppp", 4) || memcmp(mine + 4, "PPPP", 4)) return 7;
    printf("chain ok %d %d %d %d\n", zfd, stop, renderers, window);
    return 0;
}
