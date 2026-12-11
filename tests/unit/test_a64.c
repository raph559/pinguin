#include "pinguin_test.h"
#include "a64.h"

static const struct { uint32_t word; a64_kind kind; } kinds[] = {
    {0xd4000001, A64_SVC},       {0xd53bd040, A64_MRS_TPIDR}, {0xd51bd041, A64_MSR_TPIDR},
    {0xb0000002, A64_ADRP},      {0x10000043, A64_ADR},       {0x58000084, A64_LDR_LIT},
    {0x9c000085, A64_LDR_LIT},   {0x17ffffff, A64_B},         {0x94000002, A64_BL},
    {0x54000041, A64_BCOND},     {0x35000046, A64_CBZ},       {0xb6080047, A64_TBZ},
    {0xd61f0200, A64_BR},        {0xd63f0100, A64_BLR},       {0xd65f03c0, A64_RET},
    {0x8b020020, A64_COPY},      {0xd5380000, A64_MRS_ID},    {0xd5380601, A64_MRS_ID},
    {0xd53b0021, A64_MRS_ID},    {0xd65f0bff, A64_RET},       {0xd73f0801, A64_BLR},  // CTR_EL0 traps on Darwin
    {0xd61f0a5f, A64_BR},        {0xd69f0bff, A64_UNDEFINED}, {0x18000061, A64_LDR_LIT},
    {0x98000061, A64_LDR_LIT},   {0xd8000040, A64_LDR_LIT},   {0x1c000022, A64_LDR_LIT},
    {0x5c000043, A64_LDR_LIT},   {0x371fffc2, A64_TBZ},       {0xb4000023, A64_CBZ},
    {0x54ffff80, A64_BCOND},     {0xd65f0240, A64_RET},       {0x00000000, A64_UNDEFINED},
    {0xd53b00e1, A64_MRS_ID},    {0xd50b7520, A64_IC_IVAU},   {0xd50b7531, A64_IC_IVAU},  // ic ivau, x0 / x17
    {0xd50b7b20, A64_COPY},  // dc cvau, x0
};

PINGUIN_TEST(a64_kinds) {
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        a64_insn insn = a64_decode(kinds[i].word);
        if (insn.kind != kinds[i].kind)
            fprintf(stderr, "  word 0x%08x\n", kinds[i].word);
        PINGUIN_EXPECT_EQ(insn.kind, kinds[i].kind);
    }
}

PINGUIN_TEST(a64_fields) {
    PINGUIN_EXPECT_EQ(a64_decode(0xd53bd040).rd, 0);
    PINGUIN_EXPECT_EQ(a64_decode(0xd51bd041).rt, 1);
    PINGUIN_EXPECT_EQ(a64_decode(0xb0000002).imm, 0x1000);
    PINGUIN_EXPECT_EQ(a64_decode(0x10000043).imm, 8);
    a64_insn lit = a64_decode(0x58000084);
    PINGUIN_EXPECT_EQ(lit.size, 8);
    PINGUIN_EXPECT_EQ(lit.imm, 16);
    PINGUIN_EXPECT_EQ(lit.is_simd, 0);
    a64_insn q = a64_decode(0x9c000085);
    PINGUIN_EXPECT_EQ(q.is_simd, 1);
    PINGUIN_EXPECT_EQ(q.size, 16);
    PINGUIN_EXPECT_EQ(a64_decode(0x18000061).size, 4);
    PINGUIN_EXPECT_EQ(a64_decode(0x98000061).signed_load, 1);
    PINGUIN_EXPECT_EQ(a64_decode(0xd8000040).prefetch, 1);
    PINGUIN_EXPECT_EQ(a64_decode(0x1c000022).size, 4);
    PINGUIN_EXPECT_EQ(a64_decode(0x5c000043).size, 8);
    PINGUIN_EXPECT_EQ(a64_decode(0x17ffffff).imm, -4);
    PINGUIN_EXPECT_EQ(a64_decode(0x94000002).imm, 8);
    a64_insn bne = a64_decode(0x54000041);
    PINGUIN_EXPECT_EQ(bne.cond, 1);
    PINGUIN_EXPECT_EQ(bne.imm, 8);
    PINGUIN_EXPECT_EQ(a64_decode(0x54ffff80).imm, -16);
    a64_insn cbnz = a64_decode(0x35000046);
    PINGUIN_EXPECT_EQ(cbnz.nonzero, 1);
    PINGUIN_EXPECT_EQ(cbnz.rt, 6);
    PINGUIN_EXPECT_EQ(cbnz.size, 4);
    a64_insn tbz = a64_decode(0xb6080047);
    PINGUIN_EXPECT_EQ(tbz.bit, 33);
    PINGUIN_EXPECT_EQ(tbz.nonzero, 0);
    PINGUIN_EXPECT_EQ(tbz.imm, 8);
    a64_insn tbnz = a64_decode(0x371fffc2);
    PINGUIN_EXPECT_EQ(tbnz.bit, 3);
    PINGUIN_EXPECT_EQ(tbnz.nonzero, 1);
    PINGUIN_EXPECT_EQ(tbnz.imm, -8);
    PINGUIN_EXPECT_EQ(a64_decode(0xd61f0200).rn, 16);
    PINGUIN_EXPECT_EQ(a64_decode(0xd65f03c0).rn, 30);
    a64_insn retaa = a64_decode(0xd65f0bff);
    PINGUIN_EXPECT_EQ(retaa.rn, 30);
    PINGUIN_EXPECT_EQ(retaa.auth, 1);
    PINGUIN_EXPECT_EQ(a64_decode(0xd61f0a5f).rn, 18);
}

static const uint32_t with_x18[] = {
    0x9e660012, 0x9e670240, 0x9e620240, 0x0e0c3c32, 0x4e040e40, 0xf8216812, 0xf8320020, 0xc8b27c20,
    0xc8127c20, 0x9b010a40, 0x9a810012, 0xfa431a40, 0xf8408640, 0x4cd27a40, 0x9e780032, 0xd28000b2,
    0xf2a00032, 0xd3421012, 0x93c14a40, 0xdac00c12, 0x9ad20820, 0x9a010012, 0xc85ffe40, 0xc89ffc12,
    0xd51b4212, 0xd50b7432, 0xf8408c12, 0x4e0c1e40, 0x1e270240, 0x3cf27a40, 0x38401412, 0x1e7e0012,
    0x4e0a2c12, 0xf8bfc012, 0x48327c40, 0x91000652, 0xa9414e52, 0x910043f2, 0xd53b4212,
    0x9e43f640, 0x9e58f412,  // ucvtf d0, x18, #3; fcvtzs x18, d0, #3 (fixed point)
};
static const uint32_t without_x18[] = {
    0x3dc00012, 0x8b024820, 0xad404c12, 0x910003e0, 0xa9bf7bfd, 0x8b020020, 0xd65f03c0,
    0x6e010c32, 0x6e012c32, 0x6e011e40,  // mov v18.b[0], v1.b[1]; mov v18.b[0], v1.b[5]; mov v0.b[0], v18.b[3]
};

PINGUIN_TEST(a64_gpr_usage) {
    for (unsigned i = 0; i < sizeof(with_x18) / sizeof(with_x18[0]); i++) {
        if (!(a64_gpr_mask(with_x18[i]) & (1u << 18))) fprintf(stderr, "  missed x18 in 0x%08x\n", with_x18[i]);
        PINGUIN_EXPECT(a64_gpr_mask(with_x18[i]) & (1u << 18));
    }
    for (unsigned i = 0; i < sizeof(without_x18) / sizeof(without_x18[0]); i++) {
        if (a64_gpr_mask(without_x18[i]) & (1u << 18)) fprintf(stderr, "  false x18 in 0x%08x\n", without_x18[i]);
        PINGUIN_EXPECT(!(a64_gpr_mask(without_x18[i]) & (1u << 18)));
    }
    PINGUIN_EXPECT_EQ(a64_gpr_mask(0x8b020020), (1u << 0) | (1u << 1) | (1u << 2));
    PINGUIN_EXPECT_EQ(a64_gpr_mask(0xa9bf7bfd), (1u << 29) | (1u << 30));
}

PINGUIN_TEST(x18_rewrite) {
    uint32_t out = 0;
    PINGUIN_EXPECT(a64_uses_x18(0x91000652, &out, 9));
    PINGUIN_EXPECT_EQ(out, 0x91000529);
    PINGUIN_EXPECT(a64_uses_x18(0xa9414e52, &out, 9));
    PINGUIN_EXPECT_EQ(out, 0xa9414d29);
    PINGUIN_EXPECT(!a64_uses_x18(0x8b020020, &out, 9));
    PINGUIN_EXPECT(!a64_uses_x18(0x3dc00012, &out, 9));
}

// What the translator knows an instruction reads and writes (a register written before it is read is dead on entry to
// a block, and its check entry borrows it).
static const struct { uint32_t word; bool known; uint32_t reads, writes; } rw[] = {
    {0xd2800062, true, 0, 1u << 2},                                // mov x2, #3
    {0xf2a00022, true, 1u << 2, 1u << 2},                          // movk x2, #1, lsl #16
    {0x8b010000, true, 1u << 0 | 1u << 1, 1u << 0},                // add x0, x0, x1
    {0x91002023, true, 1u << 1, 1u << 3},                          // add x3, x1, #8
    {0xf9400425, true, 1u << 1, 1u << 5},                          // ldr x5, [x1, #8]
    {0xf8408425, true, 1u << 1, 1u << 5 | 1u << 1},                // ldr x5, [x1], #8
    {0xf9000425, true, 1u << 5 | 1u << 1, 0},                      // str x5, [x1, #8]
    {0xa8c11c26, true, 1u << 1, 1u << 6 | 1u << 7 | 1u << 1},      // ldp x6, x7, [x1], #16
    {0xa9be7bfd, true, 1u << 29 | 1u << 30, 0},                    // stp x29, x30, [sp, #-32]!
    {0x3dc00020, true, 1u << 1, 0},                                // ldr q0, [x1]
    {0xb3401c20, true, 1u << 1 | 1u << 0, 1u << 0},                // bfxil x0, x1, #0, #8
    {0x9a820020, true, 1u << 1 | 1u << 2, 1u << 0},                // csel x0, x1, x2, eq
    {0x9b020c20, true, 1u << 1 | 1u << 2 | 1u << 3, 1u << 0},      // madd x0, x1, x2, x3
    {0xfa421020, true, 1u << 1 | 1u << 2, 0},                      // ccmp x1, x2, #0, ne
    {0xf9800020, true, 1u << 1, 0},                                // prfm pldl1keep, [x1]
    {0xb9800420, true, 1u << 1, 1u << 0},                          // ldrsw x0, [x1, #4]
    {0xb8627820, true, 1u << 1 | 1u << 2, 1u << 0},                // ldr w0, [x1, x2, lsl #2]
    {0xf1000421, true, 1u << 1, 1u << 1},                          // subs x1, x1, #1
    {0xb8210062, false, 0, 0},                                     // ldadd w1, w2, [x3]
    {0xc85f7c20, false, 0, 0},                                     // ldxr x0, [x1]
    {0xdac10020, false, 0, 0},                                     // pacia x0, x1
    {0x4e083c22, false, 0, 0},                                     // mov x2, v1.d[0]
    {0xd4000001, false, 0, 0},                                     // svc #0
};

PINGUIN_TEST(a64_reads_writes) {
    for (unsigned i = 0; i < sizeof(rw) / sizeof(rw[0]); i++) {
        uint32_t reads = 0, writes = 0;
        bool known = a64_reads_writes(rw[i].word, &reads, &writes);
        if (known != rw[i].known || (known && (reads != rw[i].reads || writes != rw[i].writes)))
            fprintf(stderr, "  word 0x%08x: known %d reads 0x%x writes 0x%x\n", rw[i].word, known, reads, writes);
        PINGUIN_EXPECT_EQ(known, rw[i].known);
        if (!known) continue;
        PINGUIN_EXPECT_EQ(reads, rw[i].reads);
        PINGUIN_EXPECT_EQ(writes, rw[i].writes);
    }
    // Every register an understood instruction names is read or written: none is missed (a prefetch's operation field
    // is no register).
    const uint32_t *lists[] = {with_x18, without_x18};
    size_t sizes[] = {sizeof(with_x18) / 4, sizeof(without_x18) / 4};
    for (unsigned l = 0; l < 2; l++)
        for (size_t i = 0; i < sizes[l]; i++) {
            uint32_t reads, writes, w = lists[l][i];
            if (!a64_reads_writes(w, &reads, &writes)) continue;
            if ((reads | writes) != a64_gpr_mask(w))
                fprintf(stderr, "  word 0x%08x: reads 0x%x writes 0x%x, names 0x%x\n", w, reads, writes, a64_gpr_mask(w));
            PINGUIN_EXPECT_EQ(reads | writes, a64_gpr_mask(w));
        }
}
