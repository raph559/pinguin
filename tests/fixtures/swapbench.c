// What switching the live memory image between two processes of one address space costs, three ways, for an image of
// REGIONS mappings and MIB mebibytes of which DIRTY pages changed since the last switch:
//   scan:  compare every saved page with the live one and swap those that differ (Pinguin's exchange today);
//   track: keep the live image write-protected after a switch, note each page on its first write (a fault), and swap
//          only the noted pages at the next switch;
//   remap: give each process its own backing (memfd) and map the other one's over the same addresses.
// Native on the PC: the ratios matter, not the absolute times (the device has 16 KiB pages and its own fault cost).
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static size_t page;
static char *live, *saved;
static size_t size;
static unsigned char *dirty;  // one byte per page: written since the last switch
static size_t ndirty, *dirty_list;
static long faults;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void on_fault(int sig, siginfo_t *info, void *ctx) {
    (void)sig;
    (void)ctx;
    char *at = (char *)((uintptr_t)info->si_addr & ~(page - 1));
    if (at < live || at >= live + size) abort();
    size_t i = (size_t)(at - live) / page;
    if (!dirty[i]) {
        dirty[i] = 1;
        dirty_list[ndirty++] = i;
    }
    mprotect(at, page, PROT_READ | PROT_WRITE);
    faults++;
}

static void swap_page(size_t i) {
    char tmp[16384];
    char *a = live + i * page, *b = saved + i * page;
    memcpy(tmp, a, page);
    memcpy(a, b, page);
    memcpy(b, tmp, page);
}

int main(int argc, char **argv) {
    size_t mib = argc > 1 ? strtoul(argv[1], NULL, 10) : 256;
    size_t regions = argc > 2 ? strtoul(argv[2], NULL, 10) : 1150;
    size_t dirty_pages = argc > 3 ? strtoul(argv[3], NULL, 10) : 100;
    int rounds = 20;
    page = (size_t)sysconf(_SC_PAGESIZE);
    size = mib << 20;
    size_t npages = size / page, per_region = npages / regions;
    live = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    saved = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    dirty = calloc(npages, 1);
    dirty_list = calloc(npages, sizeof(*dirty_list));
    if (live == MAP_FAILED || saved == MAP_FAILED || !dirty || !dirty_list) return 1;
    for (size_t i = 0; i < size; i += page) live[i] = saved[i] = (char)(i / page);
    srand(1);
    size_t *targets = calloc(dirty_pages, sizeof(*targets));
    for (size_t k = 0; k < dirty_pages; k++) targets[k] = (size_t)rand() % (regions * per_region);

    // scan: what each exchange does today
    double t0 = now();
    for (int r = 0; r < rounds; r++) {
        for (size_t k = 0; k < dirty_pages; k++) live[targets[k] * page + 8]++;
        for (size_t i = 0; i < npages; i++)
            if (memcmp(live + i * page, saved + i * page, page)) swap_page(i);
    }
    double scan = (now() - t0) / rounds;

    // track: write-protect each region after the switch, fault in the pages written, swap only those
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &sa, NULL);
    double protect_time = 0, write_time = 0, swap_time = 0;
    for (int r = 0; r < rounds; r++) {
        double a = now();
        for (size_t g = 0; g < regions; g++)
            mprotect(live + g * per_region * page, per_region * page, PROT_READ);
        double b = now();
        for (size_t k = 0; k < dirty_pages; k++) live[targets[k] * page + 8]++;
        double c = now();
        for (size_t k = 0; k < ndirty; k++) {
            swap_page(dirty_list[k]);
            dirty[dirty_list[k]] = 0;
        }
        ndirty = 0;
        double d = now();
        protect_time += b - a;
        write_time += c - b;
        swap_time += d - c;
    }
    mprotect(live, size, PROT_READ | PROT_WRITE);

    // remap: two backings, map one or the other over the same addresses, region by region
    int fd[2] = {memfd_create("a", 0), memfd_create("b", 0)};
    if (fd[0] < 0 || fd[1] < 0 || ftruncate(fd[0], (off_t)size) || ftruncate(fd[1], (off_t)size)) return 1;
    char *window = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double remap_time = 0;
    for (int r = 0; r < rounds; r++) {
        double a = now();
        for (size_t g = 0; g < regions; g++) {
            size_t off = g * per_region * page;
            if (mmap(window + off, per_region * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd[r & 1],
                     (off_t)off) == MAP_FAILED)
                return 1;
        }
        remap_time += now() - a;
        for (size_t k = 0; k < dirty_pages; k++) window[targets[k] * page + 8]++;  // first touch after the remap
    }

    printf("image %zu MiB in %zu regions, %zu KiB pages, %zu pages written between switches:\n", mib, regions,
           page >> 10, dirty_pages);
    printf("  scan  %8.3f ms a switch (%zu MiB compared)\n", scan * 1e3, mib);
    printf("  track %8.3f ms a switch: protect %.3f ms, %ld faults %.2f us each, swap %.3f ms\n",
           (protect_time + write_time + swap_time) / rounds * 1e3, protect_time / rounds * 1e3, faults / rounds,
           faults ? write_time / faults * 1e6 : 0.0, swap_time / rounds * 1e3);
    printf("  remap %8.3f ms a switch (%zu mmap calls)\n", remap_time / rounds * 1e3, regions);
    return 0;
}
