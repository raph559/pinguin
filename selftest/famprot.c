// Family mode (core/family.c), 16 KiB host pages: one host page holds a read-only range and a PROT_NONE reservation
// that the family shares as one mapping each, and a writable range (a view each). After a fork the parent gives the
// reservation write access: its host page becomes a view per member, and each range keeps its own protection for each
// member (the read-only range stays readable, the reservation stays closed in the child).
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static sigjmp_buf back;
static void on_segv(int sig) { siglongjmp(back, sig); }

// 1 if reading p faults.
static int read_faults(volatile char *p) {
    if (sigsetjmp(back, 1)) return 1;
    (void)*p;
    return 0;
}

int main(void) {
    struct sigaction sa = {0};
    sa.sa_handler = on_segv;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    char *area = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return 1;
    char *page = (char *)(((uintptr_t)area + 16383) & ~(uintptr_t)16383);
    memset(page, 'r', 4096);         // [0, 4K): read-only data
    memset(page + 8192, 'w', 8192);  // [8K, 16K): writable data
    if (mprotect(page, 4096, PROT_READ) || mprotect(page + 4096, 4096, PROT_NONE)) return 2;
    int go[2], done[2];
    if (pipe(go) || pipe(done)) return 3;
    pid_t child = fork();
    if (child < 0) return 4;
    if (!child) {
        char byte;
        if (read(go[0], &byte, 1) != 1) _exit(10);
        // The parent opened the reservation for itself only.
        int bad = read_faults(page) || page[0] != 'r' || page[8192] != 'w' || !read_faults(page + 4096);
        if (write(done[1], "x", 1) != 1) _exit(11);
        _exit(bad ? 12 : 0);
    }
    if (mprotect(page + 4096, 4096, PROT_READ | PROT_WRITE)) return 5;
    if (read_faults(page) || page[0] != 'r') {
        puts("famprot: the read-only range lost its access");
        return 6;
    }
    page[4096] = 'o';
    page[8192] = 'p';
    char byte;
    if (write(go[1], "x", 1) != 1 || read(done[0], &byte, 1) != 1) return 7;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("famprot: child status 0x%x\n", status);
        return 8;
    }
    if (page[4096] != 'o' || page[8192] != 'p') return 9;
    puts("famprot ok");
    return 0;
}
