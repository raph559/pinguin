#include "pinguin_test.h"
#include "hostcall.h"
#include <string.h>

// Linux callers leave the upper bits of narrow arguments unspecified; Darwin callees expect them extended to 32 bits.
PINGUIN_TEST(hostcall_registers_extend_narrow_integers) {
    uint64_t gx[8] = {0x12345634, 0xabcdefff, 0x55558001, 0x9999fffe, 0xdeadbeef00000007, 0x1122334455667788, 3, 4};
    uint64_t gd[8] = {0};
    struct pinguin_call_frame f;
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame("vbchHillp", gx, gd, NULL, true, &f), 0);
    PINGUIN_EXPECT_EQ(f.x[0], 0x34);
    PINGUIN_EXPECT_EQ(f.x[1], 0xffffffff);
    PINGUIN_EXPECT_EQ(f.x[2], 0xffff8001);
    PINGUIN_EXPECT_EQ(f.x[3], 0xfffe);
    PINGUIN_EXPECT_EQ(f.x[4], 7);
    PINGUIN_EXPECT_EQ(f.x[5], 0x1122334455667788);
    PINGUIN_EXPECT_EQ(f.stack_bytes, 0);
}

// Beyond x7, Linux passes each argument in an 8-byte slot; Darwin packs them at their natural size and alignment.
PINGUIN_TEST(hostcall_darwin_packs_stack_integers) {
    uint64_t gx[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint64_t gd[8] = {0};
    uint64_t stack[4] = {0xffffff01, 0xabcd8001, 0x7777777712345678, 0x0102030405060708};
    struct pinguin_call_frame f;
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame("liiiiiiiibhil", gx, gd, (const uint8_t *)stack, true, &f), 0);
    for (int i = 0; i < 8; i++) PINGUIN_EXPECT_EQ(f.x[i], (uint64_t)(i + 1));
    PINGUIN_EXPECT_EQ(f.stack_bytes, 16);
    static const uint8_t expected[16] = {0x01, 0, 0x01, 0x80, 0x78, 0x56, 0x34, 0x12, 8, 7, 6, 5, 4, 3, 2, 1};
    PINGUIN_EXPECT_EQ(memcmp(f.stack, expected, 16), 0);
}

PINGUIN_TEST(hostcall_darwin_packs_stack_floats) {
    uint64_t gx[8] = {42};
    uint64_t gd[8];
    for (int i = 0; i < 8; i++) gd[i] = 0xaaaaaaaa00000000ull | (uint32_t)(i + 1);
    float f8 = 9.5f;
    double d9 = 10.25;
    uint64_t stack[2] = {0, 0};
    memcpy(&stack[0], &f8, 4);
    memcpy(&stack[1], &d9, 8);
    struct pinguin_call_frame f;
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame("dffffffffifd", gx, gd, (const uint8_t *)stack, true, &f), 0);
    for (int i = 0; i < 8; i++) PINGUIN_EXPECT_EQ(f.d[i], (uint64_t)(i + 1));
    PINGUIN_EXPECT_EQ(f.x[0], 42);
    PINGUIN_EXPECT_EQ(f.stack_bytes, 16);
    float got_f;
    double got_d;
    memcpy(&got_f, f.stack, 4);
    memcpy(&got_d, f.stack + 8, 8);
    PINGUIN_EXPECT_EQ(got_f == 9.5f, 1);
    PINGUIN_EXPECT_EQ(got_d == 10.25, 1);
}

// A Linux callee takes the guest's 8-byte slots unchanged.
PINGUIN_TEST(hostcall_linux_keeps_slots) {
    uint64_t gx[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint64_t gd[8] = {0};
    uint64_t stack[2] = {0x41, 0x0102030405060708};
    struct pinguin_call_frame f;
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame("viiiiiiiibl", gx, gd, (const uint8_t *)stack, false, &f), 0);
    PINGUIN_EXPECT_EQ(f.stack_bytes, 16);
    uint64_t got[2];
    memcpy(got, f.stack, 16);
    PINGUIN_EXPECT_EQ(got[0], 0x41);
    PINGUIN_EXPECT_EQ(got[1], 0x0102030405060708);
}

static double mixed(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f, int64_t g, int8_t h, int16_t i,
                    float j, double k) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + (double)f * 6 + (double)g * 7 + h * 8 + i * 9 + j * 10 + k * 11;
}

// The frame for this host's own ABI calls a real function correctly.
PINGUIN_TEST(hostcall_invoke_calls_host_function) {
    uint64_t gx[8] = {0xffffff9c, 200, 0xffff8000, 65535, 0xfffffff6, 4000000000u, 0xfffffffffffffff0ull, 0x7f};
    uint64_t gd[8] = {0};
    float j = 1.5f;
    double k = -2.25;
    memcpy(&gd[0], &j, 4);
    memcpy(&gd[1], &k, 8);
    uint64_t stack[1] = {0xabcdffffffff9000ull};
    struct pinguin_call_frame f;
#ifdef __APPLE__
    bool darwin = true;
#else
    bool darwin = false;
#endif
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame("dcbhHiulchfd", gx, gd, (const uint8_t *)stack, darwin, &f), 0);
    uint64_t ret[2];
    pinguin_hostcall_invoke((const void *)mixed, &f, ret);
    double got;
    memcpy(&got, &ret[1], 8);
    double want = mixed(-100, 200, -32768, 65535, -10, 4000000000u, -16, 0x7f, -28672, 1.5f, -2.25);
    PINGUIN_EXPECT_EQ(got == want, 1);
}

PINGUIN_TEST(hostcall_rejects_oversized_stack) {
    char sig[80] = "v";
    for (int i = 1; i < 60; i++) sig[i] = 'l';
    uint64_t gx[8] = {0}, gd[8] = {0}, stack[64] = {0};
    struct pinguin_call_frame f;
    PINGUIN_EXPECT_EQ(pinguin_hostcall_frame(sig, gx, gd, (const uint8_t *)stack, true, &f), -1);
}
