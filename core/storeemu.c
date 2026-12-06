#include "storeemu.h"
#include <string.h>

static inline uint32_t bits(uint32_t w, unsigned hi, unsigned lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
static inline int64_t sext(uint64_t v, unsigned width) { return (int64_t)(v << (64 - width)) >> (64 - width); }

static uint64_t base_of(unsigned rn, const uint64_t x[31], uint64_t sp) { return rn == 31 ? sp : x[rn]; }

// The bytes of a general-purpose register (xzr for 31), or of a vector register, little-endian.
static bool put_reg(struct pinguin_store *s, unsigned at, unsigned rt, unsigned len, bool simd, const uint64_t x[31],
                    const __uint128_t *v) {
    if (simd) {
        if (!v) return false;
        memcpy(s->data + at, &v[rt], len);
    } else {
        uint64_t value = rt == 31 ? 0 : x[rt];
        memcpy(s->data + at, &value, len);
    }
    return true;
}

static uint64_t extend(uint64_t value, unsigned option) {
    switch (option) {
    case 2: return (uint32_t)value;           // uxtw
    case 6: return (uint64_t)(int32_t)value;  // sxtw
    default: return value;                    // lsl (3) and sxtx (7)
    }
}

bool pinguin_store_decode(uint32_t w, const uint64_t x[31], uint64_t sp, const __uint128_t *v, struct pinguin_store *s) {
    memset(s, 0, sizeof(*s));
    s->writeback = -1;
    unsigned rt = bits(w, 4, 0), rn = bits(w, 9, 5);
    bool simd = bits(w, 26, 26);
    s->simd = simd;
    uint64_t base = base_of(rn, x, sp);

    // STLR, STLRB, STLRH: store-release, no offset.
    if ((w & 0x3ffffc00) == 0x089ffc00) {
        s->len = 1u << bits(w, 31, 30);
        s->addr = base;
        s->release = true;
        s->simd = false;
        return put_reg(s, 0, rt, s->len, false, x, v);
    }
    // STLURB, STLURH, STLUR (RCpc2): store-release, unscaled 9-bit offset.
    if ((w & 0x3fe00c00) == 0x19000000) {
        s->len = 1u << bits(w, 31, 30);
        s->addr = base + (uint64_t)sext(bits(w, 20, 12), 9);
        s->release = true;
        s->simd = false;
        return put_reg(s, 0, rt, s->len, false, x, v);
    }
    // Single register stores: size, V, opc pick the width; opc must name a store.
    if ((w & 0x3b000000) == 0x39000000 || (w & 0x3b200000) == 0x38000000 || (w & 0x3b200c00) == 0x38200800) {
        unsigned size = bits(w, 31, 30), opc = bits(w, 23, 22), scale;
        if (simd) {
            if (opc == 2 && size == 0) scale = 4;   // q
            else if (opc == 0) scale = size;        // b, h, s, d
            else return false;
        } else {
            if (opc != 0) return false;             // loads, prefetch, sign-extending loads
            scale = size;
        }
        s->len = 1u << scale;
        if ((w & 0x3b000000) == 0x39000000) {       // unsigned scaled 12-bit offset
            s->addr = base + ((uint64_t)bits(w, 21, 10) << scale);
        } else if ((w & 0x3b200000) == 0x38000000) {
            int64_t imm = sext(bits(w, 20, 12), 9);
            switch (bits(w, 11, 10)) {
            case 0: s->addr = base + (uint64_t)imm; break;   // stur
            case 1: s->addr = base; s->writeback = (int)rn; s->writeback_value = base + (uint64_t)imm; break;
            case 3: s->addr = base + (uint64_t)imm; s->writeback = (int)rn; s->writeback_value = s->addr; break;
            default: return false;                           // sttr: unprivileged, not expected
            }
        } else {                                    // register offset
            unsigned rm = bits(w, 20, 16), option = bits(w, 15, 13);
            if (!(option & 2)) return false;
            uint64_t offset = extend(rm == 31 ? 0 : x[rm], option) << (bits(w, 12, 12) ? scale : 0);
            s->addr = base + offset;
        }
        return put_reg(s, 0, rt, s->len, simd, x, v);
    }
    // STP, STNP: two registers.
    if ((w & 0x3a400000) == 0x28000000) {
        unsigned opc = bits(w, 31, 30), mode = bits(w, 25, 23), rt2 = bits(w, 14, 10), scale;
        if (simd) {
            if (opc == 3) return false;
            scale = 2 + opc;                        // s, d, q
        } else {
            if (opc == 0) scale = 2;
            else if (opc == 2) scale = 3;
            else return false;                      // stgp
        }
        if (mode > 3) return false;
        int64_t imm = sext(bits(w, 21, 15), 7) * (1 << scale);
        unsigned each = 1u << scale;
        s->len = 2 * each;
        switch (mode) {
        case 0: case 2: s->addr = base + (uint64_t)imm; break;                                         // stnp, offset
        case 1: s->addr = base; s->writeback = (int)rn; s->writeback_value = base + (uint64_t)imm; break;  // post
        case 3: s->addr = base + (uint64_t)imm; s->writeback = (int)rn; s->writeback_value = s->addr; break;  // pre
        }
        return put_reg(s, 0, rt, each, simd, x, v) && put_reg(s, each, rt2, each, simd, x, v);
    }
    return false;
}

bool pinguin_store_needs_vectors(uint32_t w) {
    if ((w & 0x3ffffc00) == 0x089ffc00 || (w & 0x3fe00c00) == 0x19000000) return false;
    if ((w & 0x3b000000) == 0x39000000 || (w & 0x3b200000) == 0x38000000 || (w & 0x3b200c00) == 0x38200800 ||
        (w & 0x3a400000) == 0x28000000)
        return bits(w, 26, 26);
    return false;
}
