#include "pinguin_test.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "proc.h"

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
