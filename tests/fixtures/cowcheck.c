// What the copy-on-write views need from the host, checked one by one:
//   1. mremap with MREMAP_DONTUNMAP on a private file mapping: the pages move and the source range stays mapped, so no
//      address range is ever free between moving one image out and the next in;
//   2. whether one mremap moves a range that mprotect split into several mappings;
//   3. whether /proc/self/pagemap tells the pages a process wrote (anonymous copies) from those it only read (file).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

static size_t page;

static char *view(int fd, size_t pages, char *at) {
    return mmap(at, pages * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | (at ? MAP_FIXED : 0), fd, 0);
}

static char *reserve(size_t pages) {
    return mmap(NULL, pages * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static int mapped(char *at) {
    unsigned char v;
    return mincore(at, page, &v) == 0 || errno != ENOMEM;
}

int main(void) {
    page = (size_t)sysconf(_SC_PAGESIZE);
    enum { N = 16 };
    int fd = memfd_create("image", 0);
    if (fd < 0 || ftruncate(fd, N * page)) return 1;
    char *fill = mmap(NULL, N * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (int i = 0; i < N; i++) memset(fill + i * page, 'a' + i, page);

    // 1. DONTUNMAP
    char *live = view(fd, N, NULL), *stash = reserve(N);
    live[3 * page] = 'X';
    char *moved = mremap(live, N * page, N * page, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, stash);
    if (moved == MAP_FAILED) printf("1. DONTUNMAP on a private file mapping: failed, %s\n", strerror(errno));
    else
        printf("1. DONTUNMAP on a private file mapping: moved; the copy shows %c (X expected); the source %s and reads %c "
               "(d: the file again)\n", stash[3 * page], mapped(live) ? "is still mapped" : "IS UNMAPPED",
               mapped(live) ? live[3 * page] : '?');

    // 2. A range split by mprotect
    char *split = view(fd, N, NULL), *to = reserve(N);
    split[2 * page] = 'Y';
    mprotect(split + 5 * page, page, PROT_READ);
    char *r = mremap(split, N * page, N * page, MREMAP_MAYMOVE | MREMAP_FIXED, to);
    if (r == MAP_FAILED) printf("2. one mremap over a range split in three: failed, %s\n", strerror(errno));
    else printf("2. one mremap over a range split in three: moved (copy shows %c, Y expected)\n", to[2 * page]);
    mprotect(split + 5 * page, page, PROT_READ | PROT_WRITE);
    r = mremap(split, N * page, N * page, MREMAP_MAYMOVE | MREMAP_FIXED, to);
    printf("   after the protection is made whole again: %s\n", r == MAP_FAILED ? strerror(errno) : "moved");

    // 2b. the same with MREMAP_DONTUNMAP, and over two adjacent private views of different files offsets
    char *split2 = view(fd, N, NULL), *to2 = reserve(N);
    split2[2 * page] = 'W';
    mprotect(split2 + 5 * page, page, PROT_READ);
    r = mremap(split2, N * page, N * page, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, to2);
    printf("2b. with MREMAP_DONTUNMAP: %s\n", r == MAP_FAILED ? strerror(errno) : to2[2 * page] == 'W' ? "moved" : "moved, WRONG CONTENT");

    // 3. pagemap
    char *probe = view(fd, N, NULL);
    volatile char sink = probe[0];
    (void)sink;
    probe[page] = 'Z';  // page 1 written: an anonymous copy; page 0 read: the file's page; page 2 untouched
    int pm = open("/proc/self/pagemap", O_RDONLY);
    uint64_t e[3] = {0};
    if (pm < 0 || pread(pm, e, sizeof(e), (off_t)((uintptr_t)probe / page * 8)) != sizeof(e))
        printf("3. pagemap: unreadable, %s\n", strerror(errno));
    else
        for (int i = 0; i < 3; i++)
            printf("3. pagemap page %d (%s): present %d, file or shared %d, exclusive %d\n", i,
                   i == 0 ? "read" : i == 1 ? "written" : "untouched", (int)(e[i] >> 63 & 1), (int)(e[i] >> 61 & 1),
                   (int)(e[i] >> 56 & 1));
    return 0;
}
