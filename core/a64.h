#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    A64_COPY, A64_SVC, A64_MRS_TPIDR, A64_MSR_TPIDR, A64_MRS_ID, A64_ADR, A64_ADRP, A64_LDR_LIT,
    A64_B, A64_BL, A64_BCOND, A64_CBZ, A64_TBZ, A64_BR, A64_BLR, A64_RET, A64_UNDEFINED, A64_IC_IVAU
} a64_kind;

typedef struct {
    a64_kind kind;
    uint8_t rd, rn, rt;
    int64_t imm;
    uint8_t cond, bit, size, is_simd, nonzero, auth, signed_load, prefetch;
    uint32_t sysreg;  // op0:op1:CRn:CRm:op2 for MRS/MSR kinds
} a64_insn;

a64_insn a64_decode(uint32_t word);

// Bit n set when the instruction names general-purpose register xn (n < 31) as an operand.
uint32_t a64_gpr_mask(uint32_t word);

// When the instruction names x18, writes it with every x18 operand replaced by `scratch`.
bool a64_uses_x18(uint32_t word, uint32_t *rewritten, unsigned scratch);

// For the common integer instructions (arithmetic, logic, moves, bitfields, ordinary loads and stores), the general
// registers x0..x30 the instruction reads and those it writes whole, and true. False for every other instruction: its
// registers must then be taken as read (a64_gpr_mask).
bool a64_reads_writes(uint32_t word, uint32_t *reads, uint32_t *writes);
