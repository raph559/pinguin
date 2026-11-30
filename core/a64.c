#include "a64.h"

static inline uint32_t bits(uint32_t w, unsigned hi, unsigned lo) {
    return (w >> lo) & ((1u << (hi - lo + 1)) - 1);
}

static inline int64_t sext(uint64_t v, unsigned width) {
    uint64_t m = 1ull << (width - 1);
    return (int64_t)((v ^ m) - m);
}

a64_insn a64_decode(uint32_t w) {
    a64_insn i = {.kind = A64_COPY};
    i.rd = bits(w, 4, 0);
    i.rt = bits(w, 4, 0);
    i.rn = bits(w, 9, 5);

    if (w == 0) {
        i.kind = A64_UNDEFINED;
    } else if ((w & 0x9f000000) == 0x10000000) {
        i.kind = A64_ADR;
        i.imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
    } else if ((w & 0x9f000000) == 0x90000000) {
        i.kind = A64_ADRP;
        i.imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21) * 4096;
    } else if ((w & 0x3b000000) == 0x18000000) {
        i.kind = A64_LDR_LIT;
        i.imm = sext(bits(w, 23, 5), 19) * 4;
        unsigned opc = bits(w, 31, 30);
        i.is_simd = bits(w, 26, 26);
        if (i.is_simd) {
            i.size = (uint8_t)(4u << opc);
            if (opc == 3) i.kind = A64_UNDEFINED;
        } else {
            i.size = opc == 0 ? 4 : 8;
            i.signed_load = opc == 2;
            i.prefetch = opc == 3;
        }
    } else if ((w & 0x7c000000) == 0x14000000) {
        i.kind = bits(w, 31, 31) ? A64_BL : A64_B;
        i.imm = sext(bits(w, 25, 0), 26) * 4;
    } else if ((w & 0xff000010) == 0x54000000) {
        i.kind = A64_BCOND;
        i.cond = bits(w, 3, 0);
        i.imm = sext(bits(w, 23, 5), 19) * 4;
    } else if ((w & 0x7e000000) == 0x34000000) {
        i.kind = A64_CBZ;
        i.nonzero = bits(w, 24, 24);
        i.size = bits(w, 31, 31) ? 8 : 4;
        i.imm = sext(bits(w, 23, 5), 19) * 4;
    } else if ((w & 0x7e000000) == 0x36000000) {
        i.kind = A64_TBZ;
        i.nonzero = bits(w, 24, 24);
        i.bit = (uint8_t)((bits(w, 31, 31) << 5) | bits(w, 23, 19));
        i.imm = sext(bits(w, 18, 5), 14) * 4;
    } else if ((w & 0xffe0001f) == 0xd4000001) {
        i.kind = A64_SVC;
        i.imm = bits(w, 20, 5);
    } else if ((w & 0xff000000) == 0xd4000000) {
        i.kind = A64_UNDEFINED;  // brk, hlt, hvc, smc: report as faults
        if ((w & 0xffe0001f) == 0xd4200000) i.kind = A64_UNDEFINED;
    } else if ((w & 0xfe000000) == 0xd6000000) {
        unsigned opc = bits(w, 24, 21), op2 = bits(w, 20, 16), op3 = bits(w, 15, 10), op4 = bits(w, 4, 0);
        if (op2 != 0x1f) {
            i.kind = A64_UNDEFINED;
        } else if (op3 == 0 && op4 == 0 && opc <= 2) {
            i.kind = opc == 0 ? A64_BR : opc == 1 ? A64_BLR : A64_RET;
        } else if ((op3 & 0x3e) == 2 && opc <= 2 && (opc == 2 ? (i.rn == 31 && op4 == 31) : op4 == 31)) {
            i.kind = opc == 0 ? A64_BR : opc == 1 ? A64_BLR : A64_RET;  // braaz/blraaz/retaa/retab
            i.auth = 1;
            if (opc == 2) i.rn = 30;
        } else if ((opc == 8 || opc == 9) && (op3 & 0x3e) == 2) {
            i.kind = opc == 8 ? A64_BR : A64_BLR;  // braa/brab/blraa/blrab with a modifier register
            i.auth = 1;
        } else {
            i.kind = A64_UNDEFINED;  // eret, drps and their authenticated forms
        }
    } else if ((w & 0xffffffe0) == 0xd50b7520) {
        i.kind = A64_IC_IVAU;  // ic ivau, xt: code at xt's cache line was written
        i.rt = (uint8_t)(w & 31);
    } else if ((w & 0xffd00000) == 0xd5100000) {
        // MRS (L=1) and MSR register (L=0); op0 is 2 or 3.
        bool read = bits(w, 21, 21);
        i.sysreg = bits(w, 20, 5);
        if (i.sysreg == 0xde82) {  // op0=3 op1=3 CRn=13 CRm=0 op2=2: TPIDR_EL0
            i.kind = read ? A64_MRS_TPIDR : A64_MSR_TPIDR;
        } else if (read && ((w & 0xfffff000) == 0xd5380000 || i.sysreg == 0xd807 || i.sysreg == 0xd801)) {
            // ID registers, DCZID_EL0, CTR_EL0 (Darwin traps EL0 reads of CTR_EL0; libgcc's __clear_cache reads it)
            i.kind = A64_MRS_ID;
        }
    }
    return i;
}

// Shift of each 5-bit general-purpose register field the encoding defines.
static unsigned gpr_fields(uint32_t w, unsigned shift[4]) {
    unsigned n = 0;
    unsigned op0 = bits(w, 28, 25);
#define FIELD(s) (shift[n++] = (s))
    if ((op0 & 0xe) == 0x8) {  // data processing, immediate
        unsigned op1 = bits(w, 25, 23);
        if (op1 <= 1) return 0;  // adr/adrp are rewritten separately
        FIELD(0);
        if (op1 != 5) FIELD(5);  // move wide has no source
        if (op1 == 7) FIELD(16);  // extr
    } else if ((op0 & 0xe) == 0xa) {  // branches, exception generation, system
        if ((w & 0xffc00000) == 0xd5000000) {  // system: hints/barriers encode Rt as 31
            FIELD(0);
        } else if ((w & 0x7e000000) == 0x34000000 || (w & 0x7e000000) == 0x36000000) {
            FIELD(0);  // cbz/tbz
        } else if ((w & 0xfe000000) == 0xd6000000) {
            FIELD(5);
            if (bits(w, 24, 21) >= 8) FIELD(0);  // braa/blraa modifier
        }
    } else if ((op0 & 0x5) == 0x4) {  // loads and stores
        bool v = bits(w, 26, 26);
        unsigned op = bits(w, 29, 27);
        if ((w & 0xbf800000) == 0x0c000000 || (w & 0xbf800000) == 0x0c800000 ||
            (w & 0xbf800000) == 0x0d000000 || (w & 0xbf800000) == 0x0d800000) {
            FIELD(5);  // AdvSIMD structures: Rt is a vector register
            if (bits(w, 23, 23)) FIELD(16);
        } else if (op == 1 && !v && bits(w, 24, 24) == 0) {  // exclusives, LDAR/STLR, CAS/CASP
            FIELD(0);
            FIELD(5);
            FIELD(10);
            FIELD(16);
        } else if (op == 3 && !bits(w, 24, 24) && (w & 0x3b000000) == 0x18000000) {
            return 0;  // literal loads are rewritten separately
        } else if (op == 5) {  // pairs
            FIELD(5);
            if (!v) { FIELD(0); FIELD(10); }
        } else if (op == 7) {  // single register
            FIELD(5);
            if (!v) FIELD(0);
            if (!bits(w, 24, 24) && bits(w, 21, 21)) {
                unsigned opt = bits(w, 11, 10);
                if (opt == 2 || (opt == 0 && !v)) FIELD(16);  // register offset; atomic memory op Rs
            }
        } else if (op == 3 && !v && bits(w, 24, 24) && bits(w, 21, 21) == 0) {
            FIELD(0);  // LDAPR/STLR unscaled (RCpc2)
            FIELD(5);
        }
    } else if ((op0 & 0x7) == 0x5) {  // data processing, register
        bool op1 = bits(w, 28, 28);
        unsigned op2 = bits(w, 24, 21);
        FIELD(0);
        FIELD(5);
        if (!op1) {
            FIELD(16);  // logical and add/sub, shifted or extended
        } else if (op2 == 6) {
            if (!bits(w, 30, 30)) FIELD(16);  // 2-source; 1-source has no Rm
        } else if (op2 == 0) {
            FIELD(16);  // add/sub with carry (rmif/setf leave Rm clear)
        } else if (op2 == 2) {
            n = 0;
            FIELD(5);
            if (!bits(w, 11, 11)) FIELD(16);  // conditional compare: Rd is the flags immediate
        } else if (op2 == 4) {
            FIELD(16);  // conditional select
        } else if (op2 >= 8) {
            FIELD(16);  // 3-source
            FIELD(10);
        }
    } else if ((op0 & 0x7) == 0x7) {  // SIMD and floating point
        if ((w & 0x5f20fc00) == 0x1e200000 && !bits(w, 30, 30)) {  // conversion with integer
            unsigned opcode = bits(w, 18, 16);
            FIELD(opcode == 2 || opcode == 3 || opcode == 7 ? 5 : 0);
        } else if ((w & 0x9fe08400) == 0x0e000400) {  // AdvSIMD copy
            unsigned imm4 = bits(w, 14, 11);
            if (imm4 == 1 || imm4 == 3) FIELD(5);
            else if (imm4 == 5 || imm4 == 7) FIELD(0);
        }
    }
#undef FIELD
    return n;
}

uint32_t a64_gpr_mask(uint32_t w) {
    unsigned shift[4];
    unsigned n = gpr_fields(w, shift);
    uint32_t mask = 0;
    a64_insn i = a64_decode(w);
    for (unsigned k = 0; k < n; k++) {
        unsigned r = bits(w, shift[k] + 4, shift[k]);
        if (r != 31) mask |= 1u << r;
    }
    if (i.kind == A64_ADR || i.kind == A64_ADRP || (i.kind == A64_LDR_LIT && !i.is_simd && !i.prefetch) ||
        i.kind == A64_MRS_TPIDR || i.kind == A64_MSR_TPIDR || i.kind == A64_MRS_ID) {
        mask |= 1u << i.rd;
    }
    if (i.kind == A64_BL || i.kind == A64_BLR) mask |= 1u << 30;
    return mask;
}

bool a64_uses_x18(uint32_t w, uint32_t *rewritten, unsigned scratch) {
    unsigned shift[4];
    unsigned n = gpr_fields(w, shift);
    uint32_t out = w;
    bool found = false;
    for (unsigned k = 0; k < n; k++) {
        if (bits(w, shift[k] + 4, shift[k]) == 18) {
            out = (out & ~(0x1fu << shift[k])) | (scratch << shift[k]);
            found = true;
        }
    }
    if (found) *rewritten = out;
    return found;
}
