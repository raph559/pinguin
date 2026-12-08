#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

int pinguin_cache_init(size_t jit_bytes);

// Returns the RX address of the block for guest_pc, translating it when needed.
// The returned entry loads guest x16/x17 from the context, which x16 holds on every way in (the dispatcher and lookup
// path).
void *pinguin_translate(uint64_t guest_pc);

// Tests: called with every instruction word the translator emits (not exit records or literals).
extern void (*pinguin_translate_emit_hook)(uint32_t word);

// Patches the exit at rec_rx to branch straight to the translated target; false when out of range.
bool pinguin_chain(uint64_t rec_rx, uint64_t guest_target, uint64_t generation);
uint64_t pinguin_cache_generation(void);
// The translated entry for guest_pc, or NULL, without the translator's lock; also refills pinguin_lookup's slot. The
// caller must be counted in pinguin_in_guest, so that no reset runs meanwhile.
void *pinguin_cache_lookup(uint64_t guest_pc);
// Bytes of the translation cache in use.
size_t pinguin_cache_used(void);
// The translation cache's executable and writable mappings (the same memory), and how much of the region after the
// cache is FEX's code memory.
void pinguin_cache_mappings(uint64_t *rx, uint64_t *rw, size_t *size, size_t *pool);

// Threads in translated code (the dispatcher counts them) and the reset barrier they wait on.
#include <stdatomic.h>
extern atomic_int pinguin_in_guest, pinguin_barrier;
// Asks every guest thread to leave translated code at its next check.
extern void (*pinguin_request_all_exits)(void);

void pinguin_cache_invalidate_all(void);
// Retires every block translated from the guest page; threads running them finish and then retranslate.
void pinguin_cache_invalidate_page(uint64_t page);
// Retires the blocks translated from guest code in [lo, hi), and only those (ic ivau from a program that keeps its own
// instruction cache coherent; pinguin_proc_trusts_ic).
// Returns how many retired.
uint64_t pinguin_cache_invalidate_range(uint64_t lo, uint64_t hi);
// Lets pinguin_lookup enter FEX's code, run as it is (core/jitpool.c), at pc.
void pinguin_cache_note_native(uint64_t pc);
// The landing a return to guest pc enters (after the host bl of the call before it), or 0. For tests.
uint64_t pinguin_cache_return_landing(uint64_t pc);
// The same as pinguin_cache_invalidate_page, then runs then(arg) still under the translator's lock, so nothing is translated from the page in between.
void pinguin_cache_invalidate_page_then(uint64_t page, void (*then)(void *), void *arg);

// True when host_pc lies in translated code.
bool pinguin_cache_contains(uint64_t host_pc);
// Guest pc of the block containing host_pc (its first instruction).
uint64_t pinguin_cache_guest_pc(uint64_t host_pc);
// For the profiler: how much of the translated word at host_pc is the translator's own addition, in thousandths. A word
// of a guest instruction that took n words counts (n - 1) / n; the prologue, check entries and exit stubs count whole.
unsigned pinguin_cache_added_share(uint64_t host_pc);
// Where the translator's words at host_pc come from: what the profiler splits added time by.
enum pinguin_added_kind {
    PINGUIN_ADDED_NONE,      // a guest instruction copied as it is
    PINGUIN_ADDED_CHECK,     // check entries (backward chains: a loop's way round)
    PINGUIN_ADDED_PROLOGUE,  // block entries and their retiring word
    PINGUIN_ADDED_STUBS,     // exit stubs, self-checks, after the body
    PINGUIN_ADDED_RETURN,    // ret
    PINGUIN_ADDED_INDIRECT,  // br, blr
    PINGUIN_ADDED_CALL,      // bl, its landing included
    PINGUIN_ADDED_BRANCH,    // b, b.cond, cbz, tbz
    PINGUIN_ADDED_X18,       // guest instructions using x18
    PINGUIN_ADDED_ADDRESS,   // adr, adrp, literal loads
    PINGUIN_ADDED_TPIDR,     // mrs/msr tpidr_el0
    PINGUIN_ADDED_SYSCALL,   // svc, host call stubs
    PINGUIN_ADDED_OTHER,     // every other exit (ic ivau, id registers, undefined)
    PINGUIN_ADDED_KINDS
};
extern const char *const pinguin_added_kind_name[PINGUIN_ADDED_KINDS];
// pinguin_cache_added_share's share at host_pc, and its kind.
enum pinguin_added_kind pinguin_cache_added_where(uint64_t host_pc, unsigned *share);
// For a fault at host_pc, before the registers x (x0 to x30) and sp are saved as the guest's: gives back what the
// translation of that instruction had borrowed. Safe in a fault handler.
void pinguin_cache_restore_borrowed(const void *ctx, uint64_t host_pc, uint64_t *x, uint64_t *sp);
// Entry (prologue) address of the block containing host_pc.
uint64_t pinguin_cache_block_entry(uint64_t host_pc);
// Checks, for tests (PINGUIN_NATIVE_VERIFY=1), that the block at entry still matches the guest code at guest_pc.
void pinguin_cache_verify(uint64_t guest_pc, uint64_t entry);
// A checking block found its guest code changed (PINGUIN_EXIT_STALE): retires it so the next lookup translates it again.
void pinguin_cache_retire_stale(uint64_t guest_pc);
// Temporarily arms the retiring word of the translated block containing host_pc so a thread looping there exits cleanly.
bool pinguin_cache_kick_pc(uint64_t host_pc);
// Restores any temporarily armed block retiring words back to nop (leaving genuinely retired blocks retired).
void pinguin_cache_disarm_kicks(void);

// Guest code pages already translated, for code-write detection. True: the page is not write-protected, and blocks
// from it check on entry that their guest code is unchanged.
typedef bool (*pinguin_page_note_fn)(uint64_t guest_page);
extern pinguin_page_note_fn pinguin_on_translated_page;
