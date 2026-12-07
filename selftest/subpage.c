// What FEX relies on to notice a PC program rewriting its code: it write-protects one 4 KiB page of memory that was
// writable and executable, and on the next write there unprotects that page in its SIGSEGV handler. With larger host
// pages the protection covers the neighbouring pages too, so a write to a neighbour must be reported as one to a
// protected page (core/sys_mm.c). Run with 16 KiB pages (PINGUIN_NATIVE_PAGE_SIZE) and PINGUIN_NATIVE_SUBPAGE_FAULTS=1.
// With the argument `burst`, stores beside protected pages are done in place (core/storeemu.c): a few go through
// without a fault, and a long run of them is reported to the protected pages, as Mono writing a method would be.
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define SMALL 4096
#define LARGE 16384

static volatile int faults;
static volatile uintptr_t reported[8];

static void release(int signal, siginfo_t *info, void *context) {
    uintptr_t page = (uintptr_t)info->si_addr & ~(uintptr_t)(SMALL - 1);
    if (faults < 8) reported[faults] = page;
    if (++faults > 8 || mprotect((void *)page, SMALL, PROT_READ | PROT_WRITE)) _Exit(3);
}

static int expect(const char *what, int ok) {
    printf("subpage: %s: %s\n", what, ok ? "yes" : "NO");
    return !ok;
}

static int burst(volatile uint8_t *at) {
    int failed = 0;
    mprotect((void *)at, SMALL, PROT_READ);
    mprotect((void *)(at + 2 * SMALL), SMALL, PROT_READ);
    for (int i = 0; i < 8; i++) at[SMALL + i] = (uint8_t)i;
    failed |= expect("a few stores beside protected pages go through without a fault", faults == 0 && at[SMALL + 7] == 7);
    int wrong = 0;
    for (int i = 0; i < SMALL; i++) at[SMALL + i] = (uint8_t)(i * 7);
    for (int i = 0; i < SMALL; i++) wrong += at[SMALL + i] != (uint8_t)(i * 7);
    failed |= expect("a long run of them is reported to each protected page once, then goes through",
                     wrong == 0 && faults == 2 && reported[0] == (uintptr_t)at &&
                         reported[1] == (uintptr_t)(at + 2 * SMALL));
    return failed;
}

int main(int argc, char **argv) {
    uint8_t *area = mmap(NULL, 2 * LARGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return 2;
    volatile uint8_t *at = (volatile uint8_t *)(((uintptr_t)area + LARGE - 1) & ~(uintptr_t)(LARGE - 1));
    struct sigaction action = {.sa_sigaction = release, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    for (int i = 0; i < 4; i++) at[i * SMALL] = 1;
    if (argc > 1 && !strcmp(argv[1], "burst")) return burst(at);
    int failed = 0;

    mprotect((void *)at, SMALL, PROT_READ);
    mprotect((void *)(at + 2 * SMALL), SMALL, PROT_READ);
    at[SMALL] = 7;  // an unprotected neighbour of both
    failed |= expect("a write beside protected pages reports each of them once, then goes through",
                     at[SMALL] == 7 && faults == 2 && reported[0] == (uintptr_t)at &&
                         reported[1] == (uintptr_t)(at + 2 * SMALL));

    faults = 0;
    at[3 * SMALL] = 9;
    failed |= expect("once released, writes there fault no more", at[3 * SMALL] == 9 && faults == 0);

    mprotect((void *)(at + SMALL), SMALL, PROT_READ);
    faults = 0;
    at[SMALL] = 5;
    failed |= expect("a write to a protected page reports that page",
                     at[SMALL] == 5 && faults == 1 && reported[0] == (uintptr_t)(at + SMALL));
    return failed;
}
