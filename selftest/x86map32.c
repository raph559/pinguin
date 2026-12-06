// For the app's FEX test: asks for executable memory below 2 GiB (MAP_32BIT; Mono uses it for code),
// runs generated x86-64 code there, rewrites it (SMC), and exits 7 on pass.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

int main(void) {
    void *at = mmap(NULL, 65536, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (at == MAP_FAILED) {
        printf("x86 asking for memory below 2 GiB: refused (%s)\n", strerror(errno));
        return 1;
    }
    uintptr_t addr = (uintptr_t)at;
    long away = (long)((char *)at - (char *)(void *)&main);
    printf("x86 asking for memory below 2 GiB: given %p, %ld MiB from the caller\n", at, away >> 20);
    if (addr == 0 || addr >= (1ULL << 31)) {
        printf("FAIL: %p is not below 2 GiB\n", at);
        return 1;
    }

    volatile uint64_t *slot = (volatile uint64_t *)((char *)at + 4096);
    *slot = 0x1122334455667788ULL;
    __sync_fetch_and_add(slot, 0x10);
    if (*slot != 0x1122334455667798ULL) {
        printf("FAIL: rw/atomic mismatch in < 2 GiB\n");
        return 1;
    }

    // mov eax, edi; add eax, 42; ret
    uint8_t fn1[] = { 0x89, 0xf8, 0x83, 0xc0, 42, 0xc3 };
    memcpy(at, fn1, sizeof(fn1));
    int (*fn)(int) = (int (*)(int))at;
    int r1 = fn(100);
    if (r1 != 142) {
        printf("FAIL: jit1 returned %d (expected 142)\n", r1);
        return 1;
    }

    // Rewrite same code page (SMC): mov eax, edi; add eax, 99; ret
    uint8_t fn2[] = { 0x89, 0xf8, 0x83, 0xc0, 99, 0xc3 };
    memcpy(at, fn2, sizeof(fn2));
    int r2 = fn(100);
    if (r2 != 199) {
        printf("FAIL: smc returned %d (expected 199)\n", r2);
        return 1;
    }

    munmap(at, 65536);
    printf("x86 MAP_32BIT jit+smc ok (r1=%d r2=%d)\n", r1, r2);
    return 7;
}
