// Processes forked without exec, all alive at once: a parent and three children that never exec, each child answering
// the parent's requests over its own pipes ROUNDS times, interleaved. Checks that each keeps its private memory, that a
// shared page written by all is seen by all, that timed waits end, that a signal reaches a waiting child and that ends
// are reaped with the right status. Child 1 forks a grandchild that answers too. Prints the round trip.
// famtest deadlock: parent and child each wait on a socket nobody writes (the CPU they burn is measured outside).
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { KIDS = 3, ROUNDS = 40 };
static char private_page[16384];
static volatile sig_atomic_t got_usr1;

static void on_usr1(int sig) { (void)sig; got_usr1 = 1; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void fail(const char *what, int code) {
    fprintf(stderr, "famtest: %s\n", what);
    _exit(code);
}

// A child (or grandchild) answering on req/rep: each answer carries its own private counter, kept in its private page.
static void answer(int id, int req, int rep, _Atomic int *shared) {
    memset(private_page, 'a' + id, sizeof(private_page));
    int count = 0;
    for (;;) {
        struct pollfd p = {req, POLLIN, 0};
        int ready = poll(&p, 1, 10);  // a timed wait that mostly times out
        if (ready < 0) continue;      // a signal
        if (!ready) continue;
        char c;
        if (read(req, &c, 1) != 1) fail("child read", 20 + id);
        if (c == 'q') break;
        if (private_page[0] != 'a' + id || private_page[sizeof(private_page) - 1] != 'a' + id) fail("child private page", 30 + id);
        count++;
        atomic_fetch_add(shared, 1);
        char out[2] = {(char)count, got_usr1 ? 'u' : '-'};
        if (write(rep, out, 2) != 2) fail("child write", 40 + id);
    }
    _exit(id == 1 ? 7 : 0);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "deadlock")) {  // host sockets: nothing in the layer can tell it is a deadlock
        int a[2], b[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) || socketpair(AF_UNIX, SOCK_STREAM, 0, b)) return 2;
        pid_t pid = fork();
        char c;
        if (!pid) { close(a[1]); return read(a[0], &c, 1) == 1; }  // waits for the parent forever
        close(b[1]);
        printf("deadlock: both wait\n");
        fflush(stdout);
        return read(b[0], &c, 1) == 1;  // and the parent waits for nobody
    }
    _Atomic int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 2;
    memset(private_page, 'p', sizeof(private_page));
    signal(SIGUSR1, on_usr1);
    int req[KIDS + 1][2], rep[KIDS + 1][2];
    pid_t kids[KIDS];
    for (int k = 0; k <= KIDS; k++)
        if (pipe(req[k]) || pipe(rep[k])) return 2;
    for (int k = 0; k < KIDS; k++) {
        pid_t pid = fork();
        if (pid < 0) return 3;
        if (!pid) {
            if (k == 1) {  // a grandchild answering on the last pair
                pid_t g = fork();
                if (g < 0) _exit(50);
                if (!g) answer(KIDS, req[KIDS][0], rep[KIDS][1], shared);
            }
            answer(k, req[k][0], rep[k][1], shared);
        }
        kids[k] = pid;
        memset(private_page, 'P', 64);  // the parent's write after each fork: no child sees it
    }
    double worst = 0, total = 0;
    int asked = 0;
    for (int r = 0; r < ROUNDS; r++) {
        if (r == ROUNDS / 2) kill(kids[0], SIGUSR1);
        for (int k = 0; k <= KIDS; k++) {
            double t = now_ms();
            if (write(req[k][1], "?", 1) != 1) fail("parent write", 4);
            char in[2];
            if (read(rep[k][0], in, 2) != 2) fail("parent read", 5);
            t = now_ms() - t;
            total += t;
            if (t > worst) worst = t;
            asked++;
            if (in[0] != (char)(r + 1)) fail("an answer carried another process's counter", 6);
            if (k == 0 && r > ROUNDS / 2 + 1 && in[1] != 'u') fail("child 0 never saw SIGUSR1", 7);
        }
        if (r % 8 == 3) usleep(5000);  // a timed wait of the parent
    }
    if (atomic_load(shared) != asked) fail("the shared page lost writes", 8);
    if (private_page[0] != 'P' || private_page[64] != 'p') fail("the parent's private page changed", 9);
    for (int k = 0; k <= KIDS; k++) if (k != 2 && write(req[k][1], "q", 1) != 1) fail("parent quit", 10);
    kill(kids[2], SIGTERM);  // child 2 has no handler: it ends by the signal
    int status;
    if (waitpid(kids[0], &status, 0) != kids[0] || !WIFEXITED(status) || WEXITSTATUS(status)) fail("child 0 status", 11);
    if (waitpid(kids[1], &status, 0) != kids[1] || !WIFEXITED(status) || WEXITSTATUS(status) != 7) fail("child 1 status", 12);
    if (waitpid(kids[2], &status, 0) != kids[2] || !WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("child 2 status", 13);
    printf("famtest ok: %d answers from %d processes, round trip %.3f ms on average, %.3f ms at worst\n", asked,
           KIDS + 1, total / asked, worst);
    return 0;
}
