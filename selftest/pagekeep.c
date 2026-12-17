// What giving back 4 KiB guest pages must leave of their neighbours: on iOS a 16 KiB host page holds four of them, and
// a munmap, MADV_DONTNEED, fixed mapping or mremap rounded to the host page, or file blocks punched out under live
// memory (core/filemem.c), would leave zeros in pages the program still uses: Tomb Raider uploaded DXT1 textures all
// zero on the iPhone (build 372). Each case maps private anonymous memory, gives each 4 KiB page a pattern of its own, gives
// back pages inside host pages others still use, and checks every page: its pattern, or zeros where given back. Run
// with 16 KiB pages (PINGUIN_NATIVE_PAGE_SIZE) and with the memory kept in a file (PINGUIN_NATIVE_FILE_MEMORY=always);
// the pages are checked again once the layer had time to punch out what was given back. It then asks the layer
// (PINGUIN_SYS_ZEROS, 0x4d47) about a page it gave back with MADV_DONTNEED, which the layer should name.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PAGE 4096
#define PAGES 64

enum { KEPT, ZERO, GONE };  // what a page should hold: its pattern, zeros, or nothing (unmapped)

static unsigned char pattern(int page, int i) { return (unsigned char)(page * 37 + i * 11 + 1); }

static void fill(unsigned char *base, int pages) {
    for (int p = 0; p < pages; p++)
        for (int i = 0; i < PAGE; i++) base[p * PAGE + i] = pattern(p, i);
}

// How many pages do not hold what `want` says.
static int wrong(const unsigned char *base, const unsigned char *want, int pages) {
    int bad = 0;
    for (int p = 0; p < pages; p++) {
        if (want[p] == GONE) continue;
        for (int i = 0; i < PAGE; i++) {
            unsigned char expected = want[p] == KEPT ? pattern(p, i) : 0;
            if (base[p * PAGE + i] != expected) {
                if (bad < 4)
                    printf("pagekeep:   page %d byte %d holds %u, not %u\n", p, i, base[p * PAGE + i], expected);
                bad++;
                break;
            }
        }
    }
    return bad;
}

static int failed;

static void expect(const char *what, const unsigned char *base, const unsigned char *want, int pages) {
    int bad = wrong(base, want, pages);
    printf("pagekeep: %s: %s\n", what, bad ? "NO" : "yes");
    if (bad) printf("pagekeep:   %d pages wrong\n", bad);
    failed |= bad != 0;
}

int main(void) {
    unsigned char want[PAGES];
    // 256 KiB: past the file memory's smallest mapping (128 KiB).
    unsigned char *base = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return puts("pagekeep: no memory"), 2;
    fill(base, PAGES);
    memset(want, KEPT, sizeof(want));
    // Page 5 alone (inside host page 4-7), unmapped.
    munmap(base + 5 * PAGE, PAGE);
    want[5] = GONE;
    // Page 9 alone, given back: it reads zeros.
    madvise(base + 9 * PAGE, PAGE, MADV_DONTNEED);
    want[9] = ZERO;
    // Page 13 alone, a fresh fixed mapping over it: zeros.
    if (mmap(base + 13 * PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
        MAP_FAILED)
        return puts("pagekeep: no fixed mapping"), 2;
    want[13] = ZERO;
    // Pages 17-22, unmapped: from inside host page 16-19 to inside 20-23.
    munmap(base + 17 * PAGE, 6 * PAGE);
    for (int p = 17; p < 23; p++) want[p] = GONE;
    // Pages 25-34, given back: from inside host page 24-27 to inside 32-35.
    madvise(base + 25 * PAGE, 10 * PAGE, MADV_DONTNEED);
    for (int p = 25; p < 35; p++) want[p] = ZERO;
    // Page 37 made inaccessible and accessible again: it keeps its bytes.
    mprotect(base + 37 * PAGE, PAGE, PROT_NONE);
    mprotect(base + 37 * PAGE, PAGE, PROT_READ | PROT_WRITE);
    // Pages 41-43 given back as MADV_FREE, then written again: they hold what was written.
    madvise(base + 41 * PAGE, 3 * PAGE, MADV_FREE);
    for (int p = 41; p < 44; p++)
        for (int i = 0; i < PAGE; i++) base[p * PAGE + i] = pattern(p, i);
    expect("pages given back inside host pages others use leave those others", base, want, PAGES);
    // The rest of host page 4-7 unmapped too: the host page can go; the pages around it stay.
    munmap(base + 4 * PAGE, PAGE);
    munmap(base + 6 * PAGE, 2 * PAGE);
    for (int p = 4; p < 8; p++) want[p] = GONE;
    expect("a host page whose last guest page goes leaves its neighbours", base, want, PAGES);
    // A mapping of 160 KiB shrunk in place to 116 KiB, ending inside a host page.
    unsigned char *other = mmap(NULL, 40 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (other == MAP_FAILED) return puts("pagekeep: no memory"), 2;
    fill(other, 40);
    unsigned char other_want[40];
    memset(other_want, KEPT, sizeof(other_want));
    if (mremap(other, 40 * PAGE, 29 * PAGE, 0) != other) return puts("pagekeep: no mremap"), 2;
    for (int p = 29; p < 40; p++) other_want[p] = GONE;
    expect("a mapping shrunk to inside a host page keeps what is left", other, other_want, 40);
    // What the layer punches out of the file, it does on a thread of its own: check again after it.
    usleep(1500 * 1000);
    expect("after the layer gave back the memory, every page left holds the same", base, want, PAGES);
    expect("after the layer gave back the memory, the shrunk mapping holds the same", other, other_want, 40);
    long asked = syscall(0x4d47, (long)(uintptr_t)(base + 9 * PAGE), (long)PAGE, (long)(64 | 64 << 16));
    printf("pagekeep: asked the layer about page 9: %ld\n", asked);
    printf("pagekeep: done: %s\n", failed ? "FAILED" : "correct");
    return failed;
}
