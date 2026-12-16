#include "pinguin_test.h"
#include "jitpool.h"
#include "profile.h"
#include <string.h>

// FEX lays its blocks one after another: a JITCodeHeader (the offset of the tail), the code, the JITCodeTail (size of
// the whole block, x86 address of its entry, ..., number and offset of the RIP entries), the RIP entries (host and x86
// distances, vl64pair), aligned to 16. Writes one at at, its code `words` instructions long, two x86 instructions (the
// second 3 bytes on, its code at instruction 4); returns its size.
static size_t fex_block(uint8_t *at, uint64_t rip, unsigned words) {
    uint32_t nop = 0xd503201f;
    for (unsigned i = 0; i < words; i++) memcpy(at + 4 + i * 4, &nop, 4);
    uint32_t to_tail = (uint32_t)((4 + words * 4 + 7) & ~7u);
    memcpy(at, &to_tail, 4);
    uint8_t *tail = at + to_tail;
    memset(tail, 0, 48);
    uint64_t guest = 6;
    uint32_t entries = 2, entries_at = 48;
    memcpy(tail + 8, &rip, 8);
    memcpy(tail + 16, &guest, 8);
    memcpy(tail + 24, &entries, 4);
    memcpy(tail + 28, &entries_at, 4);
    uint8_t *e = tail + entries_at;
    e[0] = 0x80;  // vl16: x86 +0, host +1 word: the first instruction after the header
    e[1] = 1;
    e[2] = (2 << 4) | 3;  // vl8: x86 +3, host +4 words
    uint64_t size = ((uint64_t)(e + 3 - at) + 15) & ~15ull;
    memcpy(tail, &size, 8);
    return (size_t)size;
}

// A sample in FEX's code run as it is goes to the x86 instruction of the block around its pc, even when it is not the
// block FEX last entered (x28): on iPad build 355 17-24% of the samples of FMOD Ex's mixer thread were in theirs, the
// rest given the x86 address FEX had last stored. One in no block, FEX's own code (its dispatcher), goes to none.
PINGUIN_TEST(profile_places_a_sample_in_the_fex_block_around_it) {
    static _Alignas(16) uint8_t pool[4096];
    uint32_t nop = 0xd503201f;
    for (size_t i = 0; i < sizeof(pool); i += 4) memcpy(pool + i, &nop, 4);
    size_t first = fex_block(pool, 0x8048000, 8);
    size_t second = fex_block(pool + first, 0x9000000, 12);
    uint8_t *dispatcher = pool + first + second;  // FEX's own code after them: no block
    uint64_t lo = pinguin_native_lo, hi = pinguin_native_hi;
    pinguin_native_lo = (uint64_t)(uintptr_t)pool;
    pinguin_native_hi = (uint64_t)(uintptr_t)(pool + sizeof(pool));
    uint64_t rip = 0;
    PINGUIN_EXPECT(pinguin_profile_fex_rip((uint64_t)(uintptr_t)(pool + 8), &rip));
    PINGUIN_EXPECT_EQ(rip, 0x8048000);
    PINGUIN_EXPECT(pinguin_profile_fex_rip((uint64_t)(uintptr_t)(pool + 4 + 5 * 4), &rip));
    PINGUIN_EXPECT_EQ(rip, 0x8048003);
    PINGUIN_EXPECT(pinguin_profile_fex_rip((uint64_t)(uintptr_t)(pool + first + 4), &rip));
    PINGUIN_EXPECT_EQ(rip, 0x9000000);
    PINGUIN_EXPECT(pinguin_profile_fex_rip((uint64_t)(uintptr_t)(pool + first + 4 + 11 * 4), &rip));
    PINGUIN_EXPECT_EQ(rip, 0x9000003);
    PINGUIN_EXPECT(!pinguin_profile_fex_rip((uint64_t)(uintptr_t)(dispatcher + 64), &rip));
    PINGUIN_EXPECT(!pinguin_profile_fex_rip((uint64_t)(uintptr_t)(pool + sizeof(pool) - 4), &rip));
    pinguin_native_lo = lo;
    pinguin_native_hi = hi;
}
