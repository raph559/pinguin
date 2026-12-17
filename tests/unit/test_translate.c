#include "pinguin_test.h"
#include "dispatch.h"
#include "translate.h"
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t last_nr, last_x0, calls;
static bool yield_in_syscall;

static long record_syscall(pinguin_ctx *ctx) {
    last_nr = ctx->x[8];
    last_x0 = ctx->x[0];
    calls++;
    if (yield_in_syscall)
        for (int i = 0; i < 1000; i++) sched_yield();
    if (ctx->x[8] == 93) ctx->terminate = 1;
    return (long)ctx->x[0];
}

// Guest code lives in an ordinary heap buffer: in the single address space guest addresses are host addresses.
static uint32_t *guest_code(const uint32_t *words, size_t count) {
    uint32_t *code = aligned_alloc(4096, 4096);
    memset(code, 0, 4096);
    memcpy(code, words, count * 4);
    return code;
}

static uint64_t guest_stack[4096] __attribute__((aligned(16)));

static pinguin_ctx *run(const uint32_t *code) {
    static pinguin_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pc = (uint64_t)(uintptr_t)code;
    ctx.sp = (uint64_t)(uintptr_t)&guest_stack[4096];
    calls = 0;
    pinguin_run_thread(&ctx, record_syscall);
    return &ctx;
}

static void setup_cache(int *pinguin_failed) {
    static bool ready;
    if (!ready) PINGUIN_EXPECT_EQ(pinguin_cache_init(16 << 20), 0);
    ready = true;
}
#define setup() setup_cache(pinguin_failed)

static const uint32_t loop_sum[] = {
    0xd2800000,  // mov x0, #0
    0xd2800c81,  // mov x1, #100
    0x8b010000,  // L: add x0, x0, x1
    0xf1000421,  // subs x1, x1, #1
    0x54ffffc1,  // b.ne L
    0xd2800ba8,  // mov x8, #93
    0xd4000001,  // svc #0
};

PINGUIN_TEST(loop_sum) {
    setup();
    uint32_t *code = guest_code(loop_sum, 7);
    run(code);
    PINGUIN_EXPECT_EQ(last_nr, 93);
    PINGUIN_EXPECT_EQ(last_x0, 5050);
}

PINGUIN_TEST(call_ret) {
    setup();
    static const uint32_t words[] = {
        0xd2800140,  // mov x0, #10
        0x94000003,  // bl f
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x91000400,  // f: add x0, x0, #1
        0xd65f03c0,  // ret
    };
    uint32_t *code = guest_code(words, 6);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(last_x0, 11);
    PINGUIN_EXPECT_EQ(ctx->x[30], (uint64_t)(uintptr_t)&code[2]);
}

// Returns enter the landing after the host bl of their call (pinguin_lookup_ret), not the block of the return address.
PINGUIN_TEST(returns_land_after_their_call) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  // mov x0, #0
        0xd2800c81,  // mov x1, #100
        0x94000005,  // L: bl f
        0xf1000421,  // subs x1, x1, #1
        0x54ffffc1,  // b.ne L
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x91000800,  // f: add x0, x0, #2
        0xd65f03c0,  // ret
    };
    uint32_t *code = guest_code(words, 9);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(last_x0, 200);
    PINGUIN_EXPECT_EQ(ctx->x[30], (uint64_t)(uintptr_t)&code[3]);
    const char *predict = getenv("PINGUIN_NATIVE_PREDICT_RETURNS");
    if (predict && !strcmp(predict, "0")) return;  // calls translated as before: no landing
    uint64_t landing = pinguin_cache_return_landing((uint64_t)(uintptr_t)&code[3]);
    PINGUIN_EXPECT(landing != 0);
    PINGUIN_EXPECT(landing != (uint64_t)(uintptr_t)pinguin_cache_lookup((uint64_t)(uintptr_t)&code[3]));
}

// Deeper than any return predictor: every return still goes where the guest's x30 says.
PINGUIN_TEST(deep_recursion_returns) {
    setup();
    static const uint32_t words[] = {
        0xd2800640,  // mov x0, #50
        0x94000003,  // bl f
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0xa9be7bfd,  // f: stp x29, x30, [sp, #-32]!
        0xf9000be0,  // str x0, [sp, #16]
        0xb40000a0,  // cbz x0, base
        0xd1000400,  // sub x0, x0, #1
        0x97fffffc,  // bl f
        0xf9400be1,  // ldr x1, [sp, #16]
        0x8b010000,  // add x0, x0, x1
        0xa8c27bfd,  // base: ldp x29, x30, [sp], #32
        0xd65f03c0,  // ret
    };
    uint32_t *code = guest_code(words, 13);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(last_x0, 1275);
    PINGUIN_EXPECT_EQ(ctx->x[30], (uint64_t)(uintptr_t)&code[2]);
}

PINGUIN_TEST(adrp_ldr_literal) {
    setup();
    static const uint32_t words[] = {
        0x58000100,  // ldr x0, lit64       (+32)
        0x9c000121,  // ldr q1, lit128      (+36: words[10])
        0x4e083c22,  // mov x2, v1.d[0]
        0x4e183c23,  // mov x3, v1.d[1]
        0x10000104,  // adr x4, +32         (&words[12])
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x00000000,
        0x89abcdef, 0x01234567,              // [8] lit64
        0x11111111, 0x22222222, 0x33333333, 0x44444444,  // [10] lit128
    };
    uint32_t *code = guest_code(words, 14);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(ctx->x[0], 0x0123456789abcdefull);
    PINGUIN_EXPECT_EQ(ctx->x[2], 0x2222222211111111ull);
    PINGUIN_EXPECT_EQ(ctx->x[3], 0x4444444433333333ull);
    PINGUIN_EXPECT_EQ(ctx->x[4], (uint64_t)(uintptr_t)&code[12]);
}

// CTR_EL0 traps at EL0 on Darwin (libgcc's __clear_cache reads it after writing code): the translator must emulate
// it rather than copy the instruction.
static bool saw_ctr_read;
static void spot_ctr_read(uint32_t w) { if ((w & 0xffffffe0u) == 0xd53b0020u) saw_ctr_read = true; }

PINGUIN_TEST(ctr_el0_is_emulated) {
    setup();
    static const uint32_t words[] = {
        0xd53b0020,  // mrs x0, ctr_el0
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    saw_ctr_read = false;
    pinguin_translate_emit_hook = spot_ctr_read;
    run(guest_code(words, 3));
    pinguin_translate_emit_hook = NULL;
    PINGUIN_EXPECT(!saw_ctr_read);
    PINGUIN_EXPECT(last_x0 != 0);
}

PINGUIN_TEST(adrp_page) {
    setup();
    static const uint32_t words[] = {
        0xb0000000,  // adrp x0, #0x1000
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 3);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(ctx->x[0], ((uint64_t)(uintptr_t)code & ~0xfffull) + 0x1000);
}

static uint64_t host_tpidr(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}

PINGUIN_TEST(tpidr_roundtrip) {
    setup();
    static const uint32_t words[] = {
        0xd2824681,  // mov x1, #0x1234
        0xd51bd041,  // msr tpidr_el0, x1
        0xd53bd042,  // mrs x2, tpidr_el0
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint64_t before = host_tpidr();
    uint32_t *code = guest_code(words, 5);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(ctx->x[2], 0x1234);
    PINGUIN_EXPECT_EQ(ctx->tpidr, 0x1234);
    PINGUIN_EXPECT_EQ(host_tpidr(), before);
}

PINGUIN_TEST(x18_preserved) {
    setup();
    static const uint32_t words[] = {
        0xd28000f2,  // mov x18, #7
        0xd2800028,  // mov x8, #1
        0xd4000001,  // svc #0
        0x91000240,  // add x0, x18, #0
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 6);
    yield_in_syscall = true;
    run(code);
    yield_in_syscall = false;
    PINGUIN_EXPECT_EQ(last_x0, 7);
}

PINGUIN_TEST(x18_with_sp) {
    setup();
    static const uint32_t words[] = {
        0xd2800552,  // mov x18, #42
        0xf81f0ff2,  // str x18, [sp, #-16]!
        0xd2800012,  // mov x18, #0
        0xf84107f2,  // ldr x18, [sp], #16
        0x91000240,  // add x0, x18, #0
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 7);
    pinguin_ctx *ctx = run(code);
    PINGUIN_EXPECT_EQ(last_x0, 42);
    PINGUIN_EXPECT_EQ(ctx->sp, (uint64_t)(uintptr_t)&guest_stack[4096]);
}

PINGUIN_TEST(flags_survive_exits) {
    setup();
    static const uint32_t words[] = {
        0xf100001f,  // cmp x0, #0        (Z set)
        0xd2800028,  // mov x8, #1
        0xd4000001,  // svc #0
        0x9a9f17e0,  // cset x0, eq
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 6);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 1);
}

PINGUIN_TEST(chaining) {
    setup();
    uint32_t *code = guest_code(loop_sum, 7);
    run(code);
    uint64_t before = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - before, 0);
    PINGUIN_EXPECT_EQ(last_x0, 5050);
}

// Conditional branches leave the block where taken and the block goes on past them: tbz, b.cond and cbz, each taken
// and not, and chained on the second run.
PINGUIN_TEST(side_exits) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  // mov x0, #0
        0xd28000c1,  // mov x1, #6
        0x36000061,  // L: tbz w1, #0, even
        0x91002800,  // add x0, x0, #10
        0x14000002,  // b next
        0x91000400,  // even: add x0, x0, #1
        0xf1000421,  // next: subs x1, x1, #1
        0x54ffff61,  // b.ne L
        0xb4000060,  // cbz x0, bad
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0xd2800c60,  // bad: mov x0, #99
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 14);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 33);
    uint64_t before = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 33);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - before, 0);
}

// x2 is written past the loop's side exit, and read where that exit goes: it is live on entry, so the loop's check
// entry must not take it for the context (emit_fast_check).
PINGUIN_TEST(written_past_side_exit_is_live) {
    setup();
    static const uint32_t words[] = {
        0xd28000e2,  // mov x2, #7
        0xd2800061,  // mov x1, #3
        0xd2800000,  // mov x0, #0
        0xb40000a1,  // L: cbz x1, out
        0xd2800022,  // mov x2, #1
        0x8b020000,  // add x0, x0, x2
        0xd1000421,  // sub x1, x1, #1
        0x17fffffc,  // b L
        0x8b020000,  // out: add x0, x0, x2
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    uint32_t *code = guest_code(words, 11);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 4);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 4);
}

PINGUIN_TEST(indirect_calls) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  // mov x0, #0
        0x10000101,  // adr x1, f  (+32 -> words[9])
        0xd2800142,  // mov x2, #10
        0xd63f0020,  // L: blr x1
        0xf1000442,  // subs x2, x2, #1
        0x54ffffc1,  // b.ne L
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x00000000,
        0x91000800,  // f: add x0, x0, #2
        0xd65f03c0,  // ret
    };
    uint32_t *code = guest_code(words, 11);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 20);
}

PINGUIN_TEST(x18_branches) {
    setup();
    static const uint32_t words[] = {
        0x10000112,  // adr x18, f   (+32 -> words[8])
        0xd2800000,  // mov x0, #0
        0xd63f0240,  // blr x18
        0xd2800012,  // mov x18, #0
        0xb4000052,  // cbz x18, +8
        0xd2800020,  // mov x0, #1   (skipped)
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x91001400,  // f: add x0, x0, #5
        0xd65f03c0,  // ret
    };
    uint32_t *code = guest_code(words, 10);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 5);
}

// Real AArch64 hardware faults on a load or store through a misaligned sp, which guest code may leave (pixman's NEON
// functions run with sp 8 bytes off). qemu-user does not check, so these tests inspect what the translator emits:
// no added instruction may use sp as its base register.
static unsigned sp_based_words;

static void count_sp_based(uint32_t w) {
    bool load_store = (w & 0x0a000000u) == 0x08000000u;
    bool literal = (w & 0x3b000000u) == 0x18000000u;
    if (load_store && !literal && ((w >> 5) & 31) == 31) sp_based_words++;
}

static void expect_no_sp_access(int *pinguin_failed, const uint32_t *words, size_t count) {
    pinguin_cache_invalidate_all();
    sp_based_words = 0;
    pinguin_translate_emit_hook = count_sp_based;
    run(guest_code(words, count));
    pinguin_translate_emit_hook = NULL;
    PINGUIN_EXPECT_EQ(sp_based_words, 0);
}

PINGUIN_TEST(emitted_code_never_uses_sp) {
    setup();
    static const uint32_t simd_literal[] = {
        0x9c000081,  // ldr q1, +16
        0xd51bd041,  // msr tpidr_el0, x1
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x11111111, 0x22222222, 0x33333333, 0x44444444,
    };
    expect_no_sp_access(pinguin_failed, loop_sum, 7);
    expect_no_sp_access(pinguin_failed, simd_literal, 8);
    static const uint32_t x18_and_calls[] = {
        0x10000112,  // adr x18, f   (+32 -> words[8])
        0xd2800000,  // mov x0, #0
        0xd63f0240,  // blr x18
        0xa93f4bf3,  // stp x19, x18, [sp, #-16]   (a guest access through sp, copied as is)
        0xb4000052,  // cbz x18, +8
        0xd2800020,  // mov x0, #1
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x91001400,  // f: add x0, x0, #5
        0xd65f03c0,  // ret
    };
    // The copied guest stp is the one expected sp access: its rewrite (x18 -> scratch) keeps its own base.
    pinguin_cache_invalidate_all();
    sp_based_words = 0;
    pinguin_translate_emit_hook = count_sp_based;
    run(guest_code(x18_and_calls, 10));
    pinguin_translate_emit_hook = NULL;
    PINGUIN_EXPECT_EQ(sp_based_words, 1);
    pinguin_cache_invalidate_all();
}

// Guest code that runs with sp 8 bytes off 16-byte alignment, as pixman's NEON functions do, across x18 use, a
// call, a loop back edge (the check entry) and a syscall.
PINGUIN_TEST(misaligned_sp) {
    setup();
    static const uint32_t words[] = {
        0xd10023ff,  // sub sp, sp, #8
        0xd2800072,  // mov x18, #3
        0xd2800000,  // mov x0, #0
        0x10000101,  // adr x1, f  (+32 -> words[11])
        0xd2800142,  // mov x2, #10
        0xd63f0020,  // L: blr x1
        0xf1000442,  // subs x2, x2, #1
        0x54ffffc1,  // b.ne L
        0x910023ff,  // add sp, sp, #8
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x8b120000,  // f: add x0, x0, x18
        0xd65f03c0,  // ret
    };
    pinguin_ctx *ctx = run(guest_code(words, 13));
    PINGUIN_EXPECT_EQ(last_x0, 30);
    PINGUIN_EXPECT_EQ(ctx->sp, (uint64_t)(uintptr_t)&guest_stack[4096]);
}

PINGUIN_TEST(x18_raw_mode) {
    setup();
    static const uint32_t words[] = {
        0xd28000f2,  // mov x18, #7
        0xd2800028,  // mov x8, #1
        0xd4000001,  // svc #0
        0x91000240,  // add x0, x18, #0
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    pinguin_x18_raw = 1;
    uint32_t *code = guest_code(words, 6);
    run(code);
    pinguin_x18_raw = 0;
    pinguin_cache_invalidate_all();
    PINGUIN_EXPECT_EQ(last_x0, 7);
}

// ic ivau leaves translated code with PINGUIN_EXIT_ICACHE at its own pc, the line's address in its register.
static uint32_t ic_reason;
static uint64_t ic_pc, ic_x1;
static void record_ic(pinguin_ctx *ctx, uint32_t reason) {
    ic_reason = reason;
    ic_pc = ctx->pc;
    ic_x1 = ctx->x[1];
    ctx->pc += 4;
}

PINGUIN_TEST(ic_ivau_exits) {
    setup();
    static const uint32_t words[] = {
        0xd2800541,  // mov x1, #42
        0xd50b7521,  // ic ivau, x1
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    pinguin_fault_fn saved = pinguin_fault_handler;
    pinguin_fault_handler = record_ic;
    ic_reason = 0;
    uint32_t *code = guest_code(words, 4);
    run(code);
    pinguin_fault_handler = saved;
    PINGUIN_EXPECT_EQ(ic_reason, PINGUIN_EXIT_ICACHE);
    PINGUIN_EXPECT_EQ(ic_pc, (uint64_t)(uintptr_t)&code[1]);
    PINGUIN_EXPECT_EQ(ic_x1, 42);
    PINGUIN_EXPECT_EQ(calls, 1);  // went on after it to the exit call
}

PINGUIN_TEST(colliding_blocks_survive_retirement_and_slot_reuse) {
    setup();
    pinguin_cache_invalidate_all();
    // This stride shifts the multiplicative hash by less than half a
    // bucket. One of the two neighbours must share the middle bucket.
    const size_t stride = 2178309;
    uint32_t *code = calloc(2 * stride + 128, sizeof(*code));
    PINGUIN_EXPECT(code != NULL);
    if (!code) return;
    uint64_t pc[3];
    void *entry[3];
    for (int i = 0; i < 3; i++) {
        code[i * stride] = 0xd65f03c0;  // ret
        pc[i] = (uint64_t)(uintptr_t)&code[i * stride];
    }
    entry[1] = pinguin_translate(pc[1]);
    entry[0] = pinguin_translate(pc[0]);
    entry[2] = pinguin_translate(pc[2]);
    for (int n = 0; n < 8; n++) {
        PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(pc[1], pc[1] + 4), 1);
        PINGUIN_EXPECT(pinguin_cache_lookup(pc[1]) == NULL);
        PINGUIN_EXPECT(pinguin_cache_lookup(pc[0]) == entry[0]);
        PINGUIN_EXPECT(pinguin_cache_lookup(pc[2]) == entry[2]);
        void *next = pinguin_translate(pc[1]);
        PINGUIN_EXPECT(next && next != entry[1] && pinguin_cache_lookup(pc[1]) == next);
        entry[1] = next;
    }
    pinguin_cache_invalidate_all();
    for (int i = 0; i < 3; i++) PINGUIN_EXPECT(pinguin_cache_lookup(pc[i]) == NULL);
    free(code);
}

// A range retires the blocks whose guest code overlaps it, and no others.
PINGUIN_TEST(invalidate_range_retires_overlapping_blocks) {
    setup();
    static const uint32_t words[] = {
        0xd2800020,  // mov x0, #1
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = aligned_alloc(4096, 4096);
    memset(code, 0, 4096);
    memcpy(code, words, sizeof(words));            // a block at 0
    memcpy(code + 64, words, sizeof(words));       // another at 256
    PINGUIN_EXPECT(pinguin_translate((uint64_t)(uintptr_t)code) != NULL);
    PINGUIN_EXPECT(pinguin_translate((uint64_t)(uintptr_t)(code + 64)) != NULL);
    uint64_t base = (uint64_t)(uintptr_t)code;
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(base + 128, base + 192), 0);  // between them
    PINGUIN_EXPECT(pinguin_cache_lookup(base) != NULL);
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(base + 256, base + 320), 1);  // the second
    PINGUIN_EXPECT(pinguin_cache_lookup(base) != NULL);
    PINGUIN_EXPECT(pinguin_cache_lookup(base + 256) == NULL);
    pinguin_cache_invalidate_all();
    free(code);
}

// A range many regions wide still finds the blocks inside it, wherever they are, and one beside them retires nothing.
PINGUIN_TEST(invalidate_range_spanning_regions) {
    setup();
    static const uint32_t words[] = {
        0xd2800020,  // mov x0, #1
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = aligned_alloc(4096, 4096);
    memset(code, 0, 4096);
    memcpy(code + 512, words, sizeof(words));  // a block 2 KiB into the page
    uint64_t base = (uint64_t)(uintptr_t)(code + 512);
    PINGUIN_EXPECT(pinguin_translate(base) != NULL);
    uint64_t mib = 1 << 20;
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(base + 64 * mib, base + 128 * mib), 0);  // regions without code
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(base > 64 * mib ? base - 64 * mib : 0, base - 64), 0);
    PINGUIN_EXPECT(pinguin_cache_lookup(base) != NULL);
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(base > 9 * mib ? base - 9 * mib : 0, base + 9 * mib), 1);
    PINGUIN_EXPECT(pinguin_cache_lookup(base) == NULL);
    pinguin_cache_invalidate_all();
    free(code);
}

// A loop chains its back edge straight to the target body (no per-iteration check entry) and runs with zero lookup
// exits on the second pass.
PINGUIN_TEST(fast_check_entry) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  // mov x0, #0
        0xd2800c81,  // mov x1, #100
        0xd2800062,  // L: mov x2, #3      (x2 is dead on entry)
        0x8b020000,  // add x0, x0, x2
        0xf1000421,  // subs x1, x1, #1
        0x54ffffa1,  // b.ne L
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = guest_code(words, 8);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 300);
    uint64_t exits = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 300);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - exits, 0);
    free(code);
}

// A thread asked to leave (signals, exit_group, resets) leaves a tight loop when its block is armed by the kicker,
// with guest x16 and x17 saved, and goes on with them after the block is disarmed.
static _Atomic int exits_served, loop_done;
static uint64_t loop_guest_pc;
static void count_exit(pinguin_ctx *ctx) { (void)ctx; exits_served++; }

static void *keep_asking(void *arg) {
    pinguin_ctx *ctx = arg;
    while (!loop_done) {
        pinguin_request_thread_exit(ctx);
        void *entry = pinguin_cache_lookup(loop_guest_pc);
        if (entry) pinguin_cache_kick_pc((uint64_t)(uintptr_t)entry + 8);
        struct timespec t = {0, 2000000};
        nanosleep(&t, NULL);
    }
    return NULL;
}

PINGUIN_TEST(fast_check_entry_leaves_on_request) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  // mov x0, #0
        0xd2896801,  // mov x1, #0x4b40
        0xf2a00261,  // movk x1, #0x13, lsl #16   (1264448 turns)
        0xd28000f0,  // mov x16, #7
        0xd2800171,  // mov x17, #11
        0xd2800062,  // L: mov x2, #3      (x2 is dead on entry)
        0x8b020000,  // add x0, x0, x2
        0x8b100000,  // add x0, x0, x16
        0xcb110000,  // sub x0, x0, x17
        0x91001000,  // add x0, x0, #4     (3 a turn in all)
        0xf1000421,  // subs x1, x1, #1
        0x54ffff41,  // b.ne L
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = guest_code(words, 14);
    loop_guest_pc = (uint64_t)(uintptr_t)&code[5];
    static pinguin_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.pc = (uint64_t)(uintptr_t)code;
    ctx.sp = (uint64_t)(uintptr_t)&guest_stack[4096];
    exits_served = 0;
    loop_done = 0;
    pinguin_after_exit = count_exit;
    pthread_t asker;
    PINGUIN_EXPECT_EQ(pthread_create(&asker, NULL, keep_asking, &ctx), 0);
    pinguin_run_thread(&ctx, record_syscall);
    loop_done = 1;
    pthread_join(asker, NULL);
    pinguin_after_exit = NULL;
    pinguin_cache_disarm_kicks();
    PINGUIN_EXPECT_EQ(last_x0, 3ull * 1264448);
    PINGUIN_EXPECT_EQ(ctx.x[16], 7);
    PINGUIN_EXPECT_EQ(ctx.x[17], 11);
    PINGUIN_EXPECT(exits_served > 0);
    free(code);
}

// Fast RET trampoline (no spill/prologue) and dead-register x18 ALU translations keep all registers, flags, and x18 exact.
PINGUIN_TEST(fast_ret_and_x18_liveness) {
    setup();
    static const uint32_t words[] = {
        0xd2800541,  // mov x1, #42
        0xaa0103f2,  // mov x18, x1          (fast write-only x18 with dead regs)
        0xd2800000,  // mov x0, #0
        0x94000004,  // bl f
        0x8b120000,  // add x0, x0, x18      (x18 still 42 across call/ret)
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        // f: read x18 into dead dest x2, modify x18 via ALU, return via fast ret trampoline with flags set
        0x91002242,  // add x2, x18, #8      (x2 = 50, dead dest fast path)
        0x8b020000,  // add x0, x0, x2       (x0 = 50)
        0xf100005f,  // cmp x2, #0           (flags must survive fast RET)
        0xd65f03c0,  // ret
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = guest_code(words, 11);
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 92);
    // Second run hits ret_table with zero lookup exits.
    uint64_t exits = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 92);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - exits, 0);
    free(code);
}

// Literal loads of every size, aligned or not for an adrp + ldr pair, and one to the zero register, which must not
// become an access through sp.
PINGUIN_TEST(literal_loads) {
    setup();
    static const uint32_t words[] = {
        0x580000e0,  // ldr x0, +28     (words[7], 4 bytes off 8-byte alignment)
        0x180000e1,  // ldr w1, +28     (words[8])
        0x980000e2,  // ldrsw x2, +28   (words[9])
        0x5800009f,  // ldr xzr, +16    (words[7])
        0xd2800ba8,  // mov x8, #93
        0xd4000001,  // svc #0
        0x00000000,
        0x89abcdef, 0x01234567, 0x80000000,
    };
    pinguin_cache_invalidate_all();
    sp_based_words = 0;
    pinguin_translate_emit_hook = count_sp_based;
    pinguin_ctx *ctx = run(guest_code(words, 10));
    pinguin_translate_emit_hook = NULL;
    PINGUIN_EXPECT_EQ(sp_based_words, 0);
    PINGUIN_EXPECT_EQ(ctx->x[0], 0x0123456789abcdefull);
    PINGUIN_EXPECT_EQ(ctx->x[1], 0x01234567);
    PINGUIN_EXPECT_EQ(ctx->x[2], 0xffffffff80000000ull);
}

// Monomorphic and polymorphic BLR inline cache: preserves x16/x17/NZCV, chains monomorphic sites with zero lookup
// exits, handles polymorphic alternation without repeated dispatcher exits, and retires cleanly on SMC invalidation.
PINGUIN_TEST(blr_inline_cache_and_invalidation) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  //  0: mov x0, #0
        0x10000203,  //  1: adr x3, f1  (+64 -> words[17])
        0x10000244,  //  2: adr x4, f2  (+72 -> words[20])
        0xd2800102,  //  3: mov x2, #8
        // Loop alternating polymorphic BLR x5 between f1 and f2, plus monomorphic BLR x16 to f1:
        0x36000062,  //  4: L: tbz w2, #0, even
        0xaa0303e5,  //  5: mov x5, x3
        0x14000002,  //  6: b call_poly
        0xaa0403e5,  //  7: even: mov x5, x4
        0xd2800291,  //  8: call_poly: mov x17, #20  (live x17 across BLR entry on both hit & miss; RET clobbers IP0/IP1)
        0xd63f00a0,  //  9: blr x5                   (polymorphic BLR)
        0xaa0303f0,  // 10: mov x16, x3
        0xd2800291,  // 11: mov x17, #20             (live x17 across monomorphic BLR x16 entry)
        0xd63f0200,  // 12: blr x16                  (monomorphic BLR via x16!)
        0xf1000442,  // 13: subs x2, x2, #1
        0x54fffec1,  // 14: b.ne L                   (-10 words -> words[4])
        0xd2800ba8,  // 15: mov x8, #93
        0xd4000001,  // 16: svc #0
        // 17: f1: adds 3 + x17 (verifies x17 == 20 survived entering f1)
        0x91000c00,  // 17: add x0, x0, #3
        0x8b110000,  // 18: add x0, x0, x17
        0xd65f03c0,  // 19: ret
        // 20: f2: adds 7
        0x91001c00,  // 20: add x0, x0, #7
        0xd65f03c0,  // 21: ret
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = guest_code(words, 22);
    sp_based_words = 0;
    pinguin_translate_emit_hook = count_sp_based;
    run(code);
    pinguin_translate_emit_hook = NULL;
    PINGUIN_EXPECT_EQ(sp_based_words, 0);
    // 4 odd turns: f1 (23) + f1 (23) = 46 -> 184; 4 even turns: f2 (7) + f1 (23) = 30 -> 120; total = 304.
    PINGUIN_EXPECT_EQ(last_x0, 304);
    uint64_t exits = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 304);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - exits, 0);
    // Self-modifying code: rewrite f1[0] from `add x0, x0, #3` to `add x0, x0, #5`, retire f1's range, and re-run.
    code[17] = 0x91001400;  // add x0, x0, #5
    uint64_t f1_pc = (uint64_t)(uintptr_t)&code[17];
    PINGUIN_EXPECT_EQ(pinguin_cache_invalidate_range(f1_pc, f1_pc + 12), 1);
    run(code);
    // f1 now adds 25 instead of 23 across 12 calls (+24): 304 + 24 = 328.
    PINGUIN_EXPECT_EQ(last_x0, 328);
    free(code);
}

// A br looks its target up in its own block's code, with a br of its own: one routine shared by every br had a
// single indirect branch for all their targets, which the host mispredicted most of the time. Both br sites here
// alternate between two targets, with guest x17 live across them.
PINGUIN_TEST(each_br_looks_up_with_a_branch_of_its_own) {
    setup();
    static const uint32_t words[] = {
        0xd2800000,  //  0: mov x0, #0
        0x10000123,  //  1: adr x3, t1  (+36 -> words[10])
        0x10000164,  //  2: adr x4, t2  (+44 -> words[13])
        0xd2800102,  //  3: mov x2, #8
        0x36000062,  //  4: L: tbz w2, #0, even
        0xaa0303e5,  //  5: mov x5, x3
        0x14000002,  //  6: b go
        0xaa0403e5,  //  7: even: mov x5, x4
        0xd2800291,  //  8: go: mov x17, #20
        0xd61f00a0,  //  9: br x5
        0x8b110000,  // 10: t1: add x0, x0, x17
        0x100000a6,  // 11: adr x6, back  (+20 -> words[16])
        0xd61f00c0,  // 12: br x6
        0x91001c00,  // 13: t2: add x0, x0, #7
        0x10000046,  // 14: adr x6, back  (+8 -> words[16])
        0xd61f00c0,  // 15: br x6
        0xf1000442,  // 16: back: subs x2, x2, #1
        0x54fffe61,  // 17: b.ne L  (-13 words -> words[4])
        0xd2800ba8,  // 18: mov x8, #93
        0xd4000001,  // 19: svc #0
    };
    pinguin_cache_invalidate_all();
    uint32_t *code = guest_code(words, 20);
    run(code);
    // 4 odd turns through t1 (+20), 4 even ones through t2 (+7).
    PINGUIN_EXPECT_EQ(last_x0, 108);
    uint64_t exits = pinguin_stats.lookup_exits;
    run(code);
    PINGUIN_EXPECT_EQ(last_x0, 108);
    PINGUIN_EXPECT_EQ(pinguin_stats.lookup_exits - exits, 0);
    // t1's and t2's blocks end in br x6: each one's site branches to a lookup of its own, whose hit leaves by its own
    // br x17 (the lookup's 16th word).
    const uint32_t *lookup[2] = {NULL, NULL};
    for (int k = 0; k < 2; k++) {
        const uint32_t *w = pinguin_cache_lookup((uint64_t)(uintptr_t)&code[k ? 13 : 10]);
        PINGUIN_EXPECT(w != NULL);
        if (!w) break;
        for (unsigned i = 3; i < 64 && !lookup[k]; i++)  // past the prologue and the retiring word
            if ((w[i] & 0xfc000000u) == 0x14000000u) lookup[k] = w + i + ((int32_t)(w[i] << 6) >> 6);
        PINGUIN_EXPECT(lookup[k] != NULL);
        if (!lookup[k]) break;
        PINGUIN_EXPECT_EQ(lookup[k][0], 0xa9000600u);   // stp x0, x1, [x16]
        PINGUIN_EXPECT_EQ(lookup[k][15], 0xd61f0220u);  // br x17
    }
    PINGUIN_EXPECT(lookup[0] != lookup[1]);
    free(code);
}
