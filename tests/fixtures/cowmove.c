// Switching the live image between MEMBERS processes of one address space without copying: at fork the image goes
// into one shared file (memfd), every process maps it privately (copy on write), and a switch moves the outgoing
// process's mapping away and the incoming one's into place with mremap, page tables and all. Checks that each process
// keeps its own writes, and reports the switch time, the copy-on-write fault cost and the private memory.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

enum { MAX_MEMBERS = 8 };
static size_t page, regions, per_region, stride;
static char *live, *stash[MAX_MEMBERS];
// MREMAP_DONTUNMAP: the range a mapping leaves stays mapped, so no address range is free during a switch.
static int keep_source;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static long private_kib(void) {
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    char line[256];
    long total = 0, v;
    while (f && fgets(line, sizeof(line), f))
        if (sscanf(line, "Anonymous: %ld kB", &v) == 1) total += v;  // copies made on write; the file's pages are not
    if (f) fclose(f);
    return total;
}

// Moves every region of the image at `from` to `to`.
static int move_image(char *from, char *to) {
    for (size_t g = 0; g < regions; g++) {
        size_t off = g * stride, len = per_region * page;
        if (mremap(from + off, len, len, MREMAP_MAYMOVE | MREMAP_FIXED | keep_source, to + off) == MAP_FAILED) return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    size_t mib = argc > 1 ? strtoul(argv[1], NULL, 10) : 256;
    regions = argc > 2 ? strtoul(argv[2], NULL, 10) : 1150;
    size_t written = argc > 3 ? strtoul(argv[3], NULL, 10) : 100;
    int members = argc > 4 ? atoi(argv[4]) : 3, rounds = 30;
    keep_source = argc > 5 && atoi(argv[5]) ? MREMAP_DONTUNMAP : 0;
    // fresh: each round a process writes pages it never wrote, which measures first writes and the memory they take.
    int fresh = argc > 6 && atoi(argv[6]);
    if (members < 2 || members > MAX_MEMBERS) return 2;
    page = (size_t)sysconf(_SC_PAGESIZE);
    size_t size = mib << 20, npages = size / page;
    per_region = npages / regions;
    stride = (per_region + 1) * page;  // a hole after each region keeps it a mapping of its own
    size_t window = regions * stride;

    long before = private_kib();
    int fd = memfd_create("image", 0);
    if (fd < 0 || ftruncate(fd, (off_t)size)) return 3;
    // What the parent held at fork, written into the file once (today's snapshot copy).
    char *fill = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (size_t i = 0; i < npages; i++) memset(fill + i * page, (int)(i & 0x7f), page);
    munmap(fill, size);

    // Each process's view: a private mapping of the file, region by region.
    char *views[MAX_MEMBERS + 1];
    for (int m = 0; m <= members; m++) {
        views[m] = mmap(NULL, window, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (views[m] == MAP_FAILED) return 4;
    }
    live = views[0];
    for (int m = 0; m < members; m++) stash[m] = views[m + 1];
    for (int m = 0; m < members; m++) {
        char *base = m == 0 ? live : stash[m];
        for (size_t g = 0; g < regions; g++)
            if (mmap(base + g * stride, per_region * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd,
                     (off_t)(g * per_region * page)) == MAP_FAILED)
                return 5;
    }
    long after_fork = private_kib();

    // Each process writes its own mark into `written` pages, the same pages for all, between switches.
    srand(1);
    size_t *targets = calloc(written, sizeof(*targets)), total = regions * per_region;
    if (fresh && (size_t)rounds * members * written > total) return 9;
    for (size_t k = 0; k < written; k++) {
        size_t p = (size_t)rand() % total;
        targets[k] = (p / per_region) * stride + (p % per_region) * page;
    }
    long peak = 0;
    int running = 0, errors = 0;
    unsigned char mark[MAX_MEMBERS] = {0};
    double switch_time = 0, write_time = 0;
    long switches = 0;
    for (int r = 0; r < rounds * members; r++) {
        // Fresh pages: what the process before wrote must not show here (it reads as the file did).
        for (size_t k = 0; k < written && fresh && r; k++)
            if (live[targets[k] + 8] != live[targets[k]]) errors++;
        if (fresh)  // pages no process wrote before: round r's block of the image, spread over every region
            for (size_t k = 0; k < written; k++) {
                size_t p = ((size_t)r * written + k) * (total / ((size_t)rounds * members * written));
                targets[k] = (p / per_region) * stride + (p % per_region) * page;
            }
        // The running process finds its last marks, then writes new ones (copy on write the first time).
        for (size_t k = 0; k < written && !fresh; k++)
            if ((unsigned char)live[targets[k] + 8] != (mark[running] ? (unsigned char)(0x80 | running << 4 | mark[running]) : (unsigned char)live[targets[k]]))
                errors++;
        double a = now();
        mark[running] = (unsigned char)(1 + r % 15);
        for (size_t k = 0; k < written; k++) live[targets[k] + 8] = (char)(0x80 | running << 4 | mark[running]);
        write_time += now() - a;
        int next = (running + 1) % members;
        a = now();
        if (move_image(live, stash[running]) || move_image(stash[next], live)) { perror("mremap"); return 6; }
        switch_time += now() - a;
        switches++;
        long now_private = private_kib();
        if (now_private > peak) peak = now_private;
        running = next;
    }

    // A fork from a process that already wrote into the image (the zygote forking its second renderer): the new view
    // maps the file and gets a copy of the pages the forking process wrote, which pagemap tells from the file's.
    char *from = live;  // the process running last, which wrote `written` pages
    char *child = mmap(NULL, window, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    double a = now();
    for (size_t g = 0; g < regions; g++)
        if (mmap(child + g * stride, per_region * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd,
                 (off_t)(g * per_region * page)) == MAP_FAILED)
            return 7;
    int pm = open("/proc/self/pagemap", O_RDONLY);
    size_t copied = 0, entries = window / page;
    uint64_t *map = malloc(entries * sizeof(*map));
    if (pm < 0 || !map || pread(pm, map, entries * sizeof(*map), (off_t)((uintptr_t)from / page * 8)) != (ssize_t)(entries * sizeof(*map)))
        return 8;
    for (size_t i = 0; i < entries; i++)
        // Written by `from`: an anonymous page in memory (present, not the file's) or swapped out. A page of the file
        // has no entry once the system took it back, and the child maps the same file.
        if (((map[i] >> 63 & 1) && !(map[i] >> 61 & 1)) || (map[i] >> 62 & 1)) {
            memcpy(child + i * page, from + i * page, page);
            copied++;
        }
    double fork_time = now() - a;
    int fork_errors = 0;
    for (size_t k = 0; k < written; k++) fork_errors += child[targets[k] + 8] != from[targets[k] + 8];
    for (size_t i = 0; i < entries; i += entries / 97 + 1)
        if ((map[i] >> 63 & 1) && memcmp(child + i * page, from + i * page, page)) fork_errors++;
    long end = private_kib();
    struct stat st;
    long file_kib = fstat(fd, &st) ? -1 : (long)(st.st_blocks / 2);
    printf("image %zu MiB in %zu regions, %zu KiB pages, %d processes, %zu pages written by each between switches:\n",
           mib, regions, page >> 10, members, written);
    printf("  switch %.3f ms (%zu mremap calls), writes %.2f us a page on average (copy on write the first time), %s\n",
           switch_time / switches * 1e3, 2 * regions, write_time / switches / written * 1e6,
           errors ? "ISOLATION BROKEN" : "each process kept its own writes");
    printf("  anonymous memory (copies on write): %ld MiB before, %ld MiB after fork, %ld MiB peak during the switches, %ld MiB at the end "
           "with the extra child; the file holds %ld MiB shared by all\n",
           before >> 10, after_fork >> 10, peak >> 10, end >> 10, file_kib >> 10);
    if (fresh) printf("  fresh pages each round: every write above is a first write (copy on write)\n");
    printf("  fork from a process that wrote: %.3f ms, %zu pages copied (%zu KiB), %s\n", fork_time * 1e3, copied,
           copied * page >> 10, fork_errors ? "CHILD DIFFERS" : "child sees what its parent wrote");
    printf("  moves %s\n", keep_source ? "keep the range they leave mapped (MREMAP_DONTUNMAP)" : "leave the range unmapped");
    return errors || fork_errors ? 1 : 0;
}
