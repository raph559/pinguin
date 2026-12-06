#pragma once
// Plain stores the fault handler can perform itself: a write next to x86 code FEX protects, which shares a host page
// with it (4 KiB guest pages on 16 KiB host pages), is done in place rather than reported to FEX as a write to its
// code (core/sys_mm.c).
#include <stdbool.h>
#include <stdint.h>

struct pinguin_store {
    uint64_t addr;
    unsigned len;            // bytes, at most 32 (a pair of q registers)
    uint8_t data[32];
    bool release, simd;      // store-release (stlr, stlur); data from vector registers
    int writeback;           // base register updated by a pre- or post-indexed form (31: sp), -1 for none
    uint64_t writeback_value;
};

// Decodes the store `word` with the registers it was about to run with: x0 to x30, sp, and the vector registers v
// (NULL when the caller has not read them; a vector store then fails). False for anything else: loads, exclusives,
// atomics, structure stores, cache maintenance.
bool pinguin_store_decode(uint32_t word, const uint64_t x[31], uint64_t sp, const __uint128_t *v, struct pinguin_store *out);
// Whether decoding `word` needs the vector registers.
bool pinguin_store_needs_vectors(uint32_t word);
