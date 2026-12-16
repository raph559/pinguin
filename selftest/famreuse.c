// Family mode (core/family.c): a process forks a child, which checks its memory and ends, several times. Between forks
// the parent writes some pages, gives back a range (MADV_DONTNEED, which reads as zero), unmaps a range and maps fresh
// memory there, and shrinks its break then grows it back (fresh memory again). Each fork after the first reuses the
// views kept from the family before: every child must see exactly the parent's memory of the moment, and its own
// writes must stay its own.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGES = 2048, PAGE = 4096, ROUNDS = 6 };
static unsigned char expect[PAGES];  // the byte every page of the area should hold
static unsigned char data[64 * 1024];  // .data/.bss-like memory checked too
static unsigned char data_expect;
static unsigned char *brk_area;  // 64 KiB of break, reading as brk_expect
static unsigned char brk_expect;

static int check(const unsigned char *area) {
    for (int i = 0; i < PAGES; i++)
        for (int j = 0; j < PAGE; j += 512)
            if (area[(size_t)i * PAGE + j] != expect[i]) {
                printf("famreuse: page %d holds %d, not %d\n", i, area[(size_t)i * PAGE + j], expect[i]);
                return 1;
            }
    for (size_t j = 0; j < sizeof(data); j += 512)
        if (data[j] != data_expect) {
            printf("famreuse: data holds %d, not %d\n", data[j], data_expect);
            return 1;
        }
    for (size_t j = 0; j < 65536; j += 512)
        if (brk_area[j] != brk_expect) {
            printf("famreuse: the break holds %d, not %d\n", brk_area[j], brk_expect);
            return 1;
        }
    return 0;
}

static void fill(unsigned char *area, int from, int to, unsigned char value) {
    memset(area + (size_t)from * PAGE, value, (size_t)(to - from) * PAGE);
    for (int i = from; i < to; i++) expect[i] = value;
}

int main(void) {
    unsigned char *area = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return 1;
    fill(area, 0, PAGES, 1);
    memset(data, 7, sizeof(data));
    data_expect = 7;
    brk_area = sbrk(65536);
    if (brk_area == (void *)-1) return 1;
    memset(brk_area, 5, 65536);
    brk_expect = 5;
    for (int round = 0; round < ROUNDS; round++) {
        if (round > 0) {
            fill(area, round * 100, round * 100 + 37, (unsigned char)(10 + round));  // written since the last fork
            data_expect = (unsigned char)(20 + round);
            memset(data, data_expect, sizeof(data));
        }
        if (round == 2) {  // given back: reads as zero
            if (madvise(area + 512 * PAGE, 64 * PAGE, MADV_DONTNEED)) return 2;
            for (int i = 512; i < 576; i++) expect[i] = 0;
        }
        if (round == 4) {  // the break shrunk and grown back: fresh memory
            if (sbrk(-65536) == (void *)-1 || sbrk(65536) != brk_area) return 8;
            brk_expect = 0;
        }
        if (round == 3) {  // unmapped, then fresh memory in the same place
            if (munmap(area + 1024 * PAGE, 128 * PAGE)) return 3;
            void *again = mmap(area + 1024 * PAGE, 128 * PAGE, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (again != area + 1024 * PAGE)
                return 4;
            for (int i = 1024; i < 1152; i++) expect[i] = 0;
            fill(area, 1100, 1110, 99);
        }
        pid_t child = fork();
        if (child < 0) return 5;
        if (!child) {
            int bad = check(area);
            memset(area, 0xee, (size_t)PAGES * PAGE);  // the child's own
            memset(data, 0xee, sizeof(data));
            memset(brk_area, 0xee, 65536);
            _exit(bad ? 10 : 0);
        }
        int status = 0;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
            printf("famreuse: round %d child status 0x%x\n", round, status);
            return 6;
        }
        if (check(area)) {
            printf("famreuse: round %d parent changed by its child\n", round);
            return 7;
        }
    }
    puts("famreuse ok");
    return 0;
}
