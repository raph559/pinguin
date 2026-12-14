#include "pinguin_test.h"
#include "filemem.h"

#define MIB (1ull << 20)
#define SECOND 1000000000ull

PINGUIN_TEST(large_mappings_can_use_the_file_before_the_growth_sample) {
    uint64_t floor = 2048 * MIB;
    PINGUIN_EXPECT(pinguin_filemem_bulk(128 * MIB, 3658 * MIB, floor));
    PINGUIN_EXPECT(!pinguin_filemem_bulk(128 * MIB, 5000 * MIB, floor));
    PINGUIN_EXPECT(!pinguin_filemem_bulk(32 * MIB, 3658 * MIB, floor));
    PINGUIN_EXPECT(pinguin_filemem_bulk(32 * MIB, 2560 * MIB, floor));
    PINGUIN_EXPECT(!pinguin_filemem_bulk(8 * MIB, 2100 * MIB, floor));
    PINGUIN_EXPECT(!pinguin_filemem_bulk(1024 * MIB, 2100 * MIB, floor));
    PINGUIN_EXPECT(!pinguin_filemem_bulk(128 * MIB, 2100 * MIB, 0));
}

PINGUIN_TEST(memory_pressure_anticipates_the_floor_during_uploads) {
    struct pinguin_memory_trend t = {0};
    uint64_t rate;
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 0, 2820 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 2 * SECOND, 2540 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 140 * MIB);  // 18 s to exhaustion, only 3.5 s to the floor
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 4 * SECOND, 2420 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 6 * SECOND, 2420 * MIB, 2048 * MIB, &rate));
}

PINGUIN_TEST(memory_pressure_holds_the_file_across_small_rate_changes) {
    // At 2324 MiB left a change from 155 to 154 MiB/s crossed the 15 s threshold repeatedly on iPad.
    struct pinguin_memory_trend t = {0};
    uint64_t rate;
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 0, 2634 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, SECOND / 2, 2632 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 2 * SECOND, 2324 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 155 * MIB);
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 5 * SECOND / 2, 2324 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 154 * MIB);
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 4 * SECOND, 2324 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 0);
}

PINGUIN_TEST(memory_pressure_tracks_a_load_after_idle) {
    struct pinguin_memory_trend t = {0};
    uint64_t rate;
    for (unsigned i = 0; i <= 24; i++)
        PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, i * SECOND / 2, 2800 * MIB, 2048 * MIB, &rate));
    // The app still has 2400 MiB left. Two seconds at 200 MiB/s are enough to predict pressure.
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 13 * SECOND, 2600 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 14 * SECOND, 2400 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 200 * MIB);
    // Same headroom, now stable.
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 16 * SECOND, 2400 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 0);
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 17 * SECOND, 2800 * MIB, 2048 * MIB, &rate));
}

PINGUIN_TEST(memory_pressure_ignores_noise_and_stale_samples) {
    struct pinguin_memory_trend t = {0};
    uint64_t rate;
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 0, 4800 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, SECOND / 4, 4200 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 12 * SECOND, 2200 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 0);
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 12 * SECOND, 2000 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT(!pinguin_filemem_pressure(&t, 14 * SECOND, 4800 * MIB, 2048 * MIB, &rate));
    // Even with infrequent allocations a sustained fall is visible.
    PINGUIN_EXPECT(pinguin_filemem_pressure(&t, 20 * SECOND, 3000 * MIB, 2048 * MIB, &rate));
    PINGUIN_EXPECT_EQ(rate, 300 * MIB);
}

PINGUIN_TEST(memory_given_back_comes_back_in_ram_while_the_margin_holds) {
    uint64_t floor = 2048 * MIB;
    // The iPad's level after the burst: 1736 MB left under a 4096 MB limit, steady.
    PINGUIN_EXPECT(pinguin_filemem_reuse(64 * MIB, 128 * MIB, 1736 * MIB, floor, 0));
    // Only as much as was given back.
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 32 * MIB, 1736 * MIB, floor, 0));
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 0, 1736 * MIB, floor, 0));
    // Never below a quarter of the floor.
    PINGUIN_EXPECT(pinguin_filemem_reuse(64 * MIB, 64 * MIB, 576 * MIB, floor, 0));
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 64 * MIB, 575 * MIB, floor, 0));
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 64 * MIB, 100 * MIB, floor, 0));
    // The trough of the GPU burst, 805 MB left: allowed while the fall would not reach that quarter within 5 s.
    PINGUIN_EXPECT(pinguin_filemem_reuse(64 * MIB, 64 * MIB, 805 * MIB, floor, 45 * MIB));
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 64 * MIB, 805 * MIB, floor, 46 * MIB));
    // GPU mappings grew 1.4 GB in 10 s before that trough: at 140 MB/s, refused there, allowed with 2000 MB left.
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, 64 * MIB, 805 * MIB, floor, 140 * MIB));
    PINGUIN_EXPECT(pinguin_filemem_reuse(64 * MIB, 64 * MIB, 2000 * MIB, floor, 140 * MIB));
    PINGUIN_EXPECT(!pinguin_filemem_reuse(64 * MIB, UINT64_MAX, 2000 * MIB, floor, UINT64_MAX));
}

PINGUIN_TEST(memory_the_file_gave_back_comes_back_in_ram_above_the_largest_fall) {
    struct pinguin_memory_falls f = {0};
    // The iPad's GPU burst: 2353 MB left, then 1056 nine seconds later (the window holds ten one-second samples).
    for (unsigned s = 0; s <= 10; s++) PINGUIN_EXPECT_EQ(pinguin_filemem_fall(&f, s * SECOND, 2353 * MIB), 0);
    PINGUIN_EXPECT_EQ(pinguin_filemem_fall(&f, 15 * SECOND, 1700 * MIB), 653 * MIB);
    PINGUIN_EXPECT_EQ(pinguin_filemem_fall(&f, 19 * SECOND, 1056 * MIB), 1297 * MIB);
    // Kept once the level holds or recovers; a fall spread over more than ten seconds is not one burst.
    PINGUIN_EXPECT_EQ(pinguin_filemem_fall(&f, 60 * SECOND, 1736 * MIB), 1297 * MIB);
    struct pinguin_memory_falls slow = {0};
    for (unsigned s = 0; s <= 60; s++) pinguin_filemem_fall(&slow, s * SECOND, (2400 - 10 * s) * MIB);
    PINGUIN_EXPECT_EQ(slow.largest, 90 * MIB);
    // Steady at 1736 MB after that burst: 439 MB may come back in RAM, nothing at 1300 MB.
    PINGUIN_EXPECT(pinguin_filemem_reuse_above(64 * MIB, 64 * MIB, 1736 * MIB, 1297 * MIB, 0));
    PINGUIN_EXPECT(!pinguin_filemem_reuse_above(64 * MIB, 64 * MIB, 1300 * MIB, 1297 * MIB, 0));
    PINGUIN_EXPECT(!pinguin_filemem_reuse_above(64 * MIB, 64 * MIB, 1736 * MIB, 1297 * MIB, 80 * MIB));
}
