// For the app's FEX test: asks for memory below 2 GiB the way x86-64 programs do (MAP_32BIT; Mono uses it for code),
// prints the answer and exits 7.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

int main(void) {
    void *at = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    long away = (long)((char *)at - (char *)(void *)&main);
    if (at == MAP_FAILED) printf("x86 asking for memory below 2 GiB: refused (%s)\n", strerror(errno));
    else printf("x86 asking for memory below 2 GiB: given %p, %ld MiB from the caller\n", at, away >> 20);
    return 7;
}
