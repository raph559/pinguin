// make build/linux/translation-index
// Run with the same qemu-aarch64 and -L as make check. Compare anonymous
// memory after touching the whole index, with a fixed set of translations.
#include "dispatch.h"
#include "translate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int main(void) {
    enum { BLOCKS = 315000, PASSES = 8 };
    uint32_t *code = aligned_alloc(16384, 2 << 20);
    void **entries = calloc(BLOCKS, sizeof(*entries));
    if (!code || !entries || pinguin_cache_init(112 << 20)) return 1;
    for (unsigned i = 0; i < BLOCKS; i++) code[i] = 0xd65f03c0;  // ret
    for (unsigned i = 0; i < BLOCKS; i++) entries[i] = pinguin_translate((uint64_t)&code[i]);
    atomic_fetch_add(&pinguin_in_guest, 1);
    clock_t start = clock();
    for (unsigned k = 0; k < PASSES; k++) {
        for (unsigned j = 0; j < BLOCKS; j++) {
            unsigned i = (uint64_t)j * 3919 % BLOCKS;
            if (!entries[i] || entries[i] != pinguin_cache_lookup((uint64_t)&code[i])) return 2;
        }
    }
    atomic_fetch_sub(&pinguin_in_guest, 1);
    printf("blocks %d probes %d time %.3f sec resets %llu\n", BLOCKS, BLOCKS * PASSES,
           (double)(clock() - start) / CLOCKS_PER_SEC, (unsigned long long)pinguin_stats.resets);
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 3;
    char line[256];
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "RssAnon:", 8) || !strncmp(line, "VmHWM:", 6)) fputs(line, stdout);
    fclose(f);
    free(entries);
    free(code);
    return 0;
}
