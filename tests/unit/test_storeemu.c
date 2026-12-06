#include "pinguin_test.h"
#include "storeemu.h"
#include <string.h>

static uint64_t regs[31];

static void reset_regs(void) {
    for (int i = 0; i < 31; i++) regs[i] = 0x1000u * (uint64_t)i + 0x11;
}

// The stores FEX's code faulted with on the phone (build 117's log).
PINGUIN_TEST(store_release_unscaled) {
    reset_regs();
    struct pinguin_store s;
    PINGUIN_EXPECT(pinguin_store_decode(0x190000f4, regs, 0, NULL, &s));  // stlurb w20, [x7]
    PINGUIN_EXPECT_EQ(s.addr, regs[7]);
    PINGUIN_EXPECT_EQ(s.len, 1);
    PINGUIN_EXPECT_EQ(s.data[0], (uint8_t)regs[20]);
    PINGUIN_EXPECT(s.release);
    PINGUIN_EXPECT(pinguin_store_decode(0xd900008c, regs, 0, NULL, &s));  // stlur x12, [x4]
    PINGUIN_EXPECT_EQ(s.len, 8);
    PINGUIN_EXPECT_EQ(s.addr, regs[4]);
    uint64_t value;
    memcpy(&value, s.data, 8);
    PINGUIN_EXPECT_EQ(value, regs[12]);
    PINGUIN_EXPECT(pinguin_store_decode(0x191ff0f4, regs, 0, NULL, &s));  // stlurb w20, [x7, #-1]
    PINGUIN_EXPECT_EQ(s.addr, regs[7] - 1);
}

PINGUIN_TEST(store_plain_forms) {
    reset_regs();
    struct pinguin_store s;
    PINGUIN_EXPECT(pinguin_store_decode(0xf800016a, regs, 0, NULL, &s));  // stur x10, [x11]
    PINGUIN_EXPECT_EQ(s.addr, regs[11]);
    PINGUIN_EXPECT_EQ(s.len, 8);
    PINGUIN_EXPECT(!s.release);
    PINGUIN_EXPECT(pinguin_store_decode(0xf9000841, regs, 0, NULL, &s));  // str x1, [x2, #16]
    PINGUIN_EXPECT_EQ(s.addr, regs[2] + 16);
    PINGUIN_EXPECT(pinguin_store_decode(0xb8004441, regs, 0, NULL, &s));  // str w1, [x2], #4
    PINGUIN_EXPECT_EQ(s.addr, regs[2]);
    PINGUIN_EXPECT_EQ(s.len, 4);
    PINGUIN_EXPECT_EQ(s.writeback, 2);
    PINGUIN_EXPECT_EQ(s.writeback_value, regs[2] + 4);
    PINGUIN_EXPECT(pinguin_store_decode(0xf81f8fe1, regs, 0x8000, NULL, &s));  // str x1, [sp, #-8]!
    PINGUIN_EXPECT_EQ(s.addr, 0x8000 - 8);
    PINGUIN_EXPECT_EQ(s.writeback, 31);
    PINGUIN_EXPECT_EQ(s.writeback_value, 0x8000 - 8);
    PINGUIN_EXPECT(pinguin_store_decode(0xf8237841, regs, 0, NULL, &s));  // str x1, [x2, x3, lsl #3]
    PINGUIN_EXPECT_EQ(s.addr, regs[2] + (regs[3] << 3));
    PINGUIN_EXPECT(pinguin_store_decode(0x3800145f, regs, 0, NULL, &s));  // strb wzr, [x2], #1
    PINGUIN_EXPECT_EQ(s.data[0], 0);
    PINGUIN_EXPECT(pinguin_store_decode(0xa9010c22, regs, 0, NULL, &s));  // stp x2, x3, [x1, #16]
    PINGUIN_EXPECT_EQ(s.addr, regs[1] + 16);
    PINGUIN_EXPECT_EQ(s.len, 16);
    uint64_t pair[2];
    memcpy(pair, s.data, 16);
    PINGUIN_EXPECT_EQ(pair[0], regs[2]);
    PINGUIN_EXPECT_EQ(pair[1], regs[3]);
}

PINGUIN_TEST(store_vectors) {
    reset_regs();
    __uint128_t v[32];
    for (int i = 0; i < 32; i++) v[i] = ((__uint128_t)(0xa0u + i) << 64) | (0xb0u + i);
    struct pinguin_store s;
    PINGUIN_EXPECT(pinguin_store_needs_vectors(0x3d800170));                // str q16, [x11]
    PINGUIN_EXPECT(!pinguin_store_decode(0x3d800170, regs, 0, NULL, &s));    // not without the registers
    PINGUIN_EXPECT(pinguin_store_decode(0x3d800170, regs, 0, v, &s));
    PINGUIN_EXPECT_EQ(s.addr, regs[11]);
    PINGUIN_EXPECT_EQ(s.len, 16);
    PINGUIN_EXPECT(!memcmp(s.data, &v[16], 16));
    PINGUIN_EXPECT(pinguin_store_decode(0xad000c22, regs, 0, v, &s));       // stp q2, q3, [x1]
    PINGUIN_EXPECT_EQ(s.len, 32);
    PINGUIN_EXPECT(!memcmp(s.data + 16, &v[3], 16));
    PINGUIN_EXPECT(!pinguin_store_needs_vectors(0xd900008c));
}

PINGUIN_TEST(store_refuses_others) {
    reset_regs();
    struct pinguin_store s;
    PINGUIN_EXPECT(!pinguin_store_decode(0xf9400841, regs, 0, NULL, &s));  // ldr x1, [x2, #16]
    PINGUIN_EXPECT(!pinguin_store_decode(0xc8dffc41, regs, 0, NULL, &s));  // ldar x1, [x2]
    PINGUIN_EXPECT(!pinguin_store_decode(0xc8037c41, regs, 0, NULL, &s));  // stxr w3, x1, [x2]
    PINGUIN_EXPECT(!pinguin_store_decode(0xc8e3fc41, regs, 0, NULL, &s));  // casal x3, x1, [x2]
    PINGUIN_EXPECT(!pinguin_store_decode(0xf8230041, regs, 0, NULL, &s));  // ldadd x3, x1, [x2]
    PINGUIN_EXPECT(!pinguin_store_decode(0xd50b7b20, regs, 0, NULL, &s));  // dc cvau, x0
    PINGUIN_EXPECT(!pinguin_store_decode(0x4c007041, regs, 0, NULL, &s));  // st1 {v1.16b}, [x2]
}
