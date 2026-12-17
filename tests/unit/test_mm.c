#define _GNU_SOURCE
#include "pinguin_test.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "proc.h"
#include <stdbool.h>
#include <sys/mman.h>

// A fixed mapping past the top of the address space is refused with ENOMEM, as on Linux past TASK_SIZE, whatever room
// the host has there. The top is the power of two at or above the host's (sys_mm.c, linux_va_top). Most hosts refuse
// these themselves; under qemu on an x86-64 host with 5-level paging, the host maps up to 2^48 above a top of 2^47.
PINGUIN_TEST(fixed_mappings_past_the_top_of_the_address_space_are_refused) {
    struct pinguin_proc *p = pinguin_proc_new(-1);
    PINGUIN_EXPECT(p != NULL);
    if (!p) return;
    uint64_t top = 1ull << 32;
    while (top < pinguin_host_va_top() && top < (1ull << 48)) top <<= 1;
    int anon = PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS;
    PINGUIN_EXPECT_EQ(pinguin_mm_map(p, top, 4096, 0, anon | PINGUIN_MAP_FIXED_NOREPLACE, -1, 0), -PINGUIN_ENOMEM);
    PINGUIN_EXPECT_EQ(pinguin_mm_map(p, top, 4096, 0, anon | PINGUIN_MAP_FIXED, -1, 0), -PINGUIN_ENOMEM);
    PINGUIN_EXPECT_EQ(pinguin_mm_map(p, top - 4096, 8192, 0, anon | PINGUIN_MAP_FIXED, -1, 0), -PINGUIN_ENOMEM);
    PINGUIN_EXPECT_EQ(pinguin_mm_map(p, 2 * top - 4096, 4096, 0, anon | PINGUIN_MAP_FIXED_NOREPLACE, -1, 0),
                      -PINGUIN_ENOMEM);
    pinguin_proc_unref(p);
}

static uint64_t sentinel_at;
static bool sentinel_placed;

// The host may place something at an address as soon as it is given back: a page of the host's own goes there, as a
// new thread's stack did.
static void place_sentinel(uint64_t start, uint64_t len) {
    if (sentinel_placed || sentinel_at < start || sentinel_at >= start + len) return;
    void *at = mmap((void *)(uintptr_t)sentinel_at, 4096, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    sentinel_placed = at == (void *)(uintptr_t)sentinel_at;
}

static bool host_mapped(uint64_t at) {
    unsigned char present;
    return mincore((void *)(uintptr_t)at, 4096, &present) == 0;
}

// Two ranges of a process in one host page (4 KiB guest pages on 16 KiB host pages) are given back with that page once,
// by munmap and when the process ends: given back for each, the page was unmapped again after the host had reused it.
PINGUIN_TEST(a_host_page_two_ranges_share_is_given_back_once) {
    uint64_t page = pinguin_mm_page();
    if (page <= 4096) return;  // no host page holds two ranges: make check at 16 KiB runs it
    struct pinguin_proc *p = pinguin_proc_new(-1);
    PINGUIN_EXPECT(p != NULL);
    if (!p) return;
    void *room = mmap(NULL, 4 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    PINGUIN_EXPECT(room != MAP_FAILED);
    if (room == MAP_FAILED) return;
    uint64_t base = ((uint64_t)(uintptr_t)room + page - 1) & ~(page - 1);
    munmap(room, 4 * page);
    int rw = PINGUIN_PROT_READ | PINGUIN_PROT_WRITE;
    int fixed = PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | PINGUIN_MAP_FIXED_NOREPLACE;
    pinguin_mm_released_hook = place_sentinel;
    for (int ending = 0; ending < 2; ending++) {
        // A in the host page's first 4 KiB, B from its third to the end of the next host page.
        PINGUIN_EXPECT_EQ(pinguin_mm_map(p, base, 4096, rw, fixed, -1, 0), base);
        PINGUIN_EXPECT_EQ(pinguin_mm_map(p, base + 8192, 2 * page - 8192, rw, fixed, -1, 0), base + 8192);
        sentinel_at = base, sentinel_placed = false;
        if (ending) pinguin_mm_release_own(p);
        else PINGUIN_EXPECT_EQ(pinguin_mm_unmap(p, base, 2 * page), 0);
        PINGUIN_EXPECT(sentinel_placed);
        PINGUIN_EXPECT(host_mapped(base));
        PINGUIN_EXPECT(!host_mapped(base + page));
        munmap((void *)(uintptr_t)base, 4096);
    }
    pinguin_mm_released_hook = NULL;
    pinguin_proc_unref(p);
}
