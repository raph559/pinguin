#include "translate.h"
#include "a64.h"
#include "dispatch.h"
#include "host.h"
#include "jitpool.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

void pinguin_common_exit(void);
void pinguin_lookup(void);
void pinguin_lookup_br(void);
void pinguin_lookup_ret(void);
void pinguin_fast_hostcall(void);

struct pinguin_lookup_entry { uint64_t guest_pc; uint64_t entry; };
// Indirect branches and returns probe this table in pinguin_lookup (entry_*.S); a miss leaves translated code through
// the dispatcher, which saves every register. It used to have 4096 slots indexed by pc bits 2-13, the offset within
// 16 KiB: code at the same offset in different pages shared a slot, and Steam's web helper missed 1 to 3 million
// times a second. The slot now mixes in the higher bits, and there are 65536.
// 2^20 slots (16 MiB): with 2^16, FEX's code (hundreds of thousands of blocks in a Java program) missed so often that
// threads spent a third of their time leaving translated code for the dispatcher.
enum { LOOKUP_BITS = 20 };
struct pinguin_lookup_entry pinguin_lookup_table[1 << LOOKUP_BITS] __attribute__((aligned(16)));
static inline struct pinguin_lookup_entry *lookup_slot(uint64_t pc) {
    return &pinguin_lookup_table[((pc ^ (pc >> 20)) >> 2) & ((1u << LOOKUP_BITS) - 1)];
}
// Compact return lookup table (2^18 slots, 4 MiB): maps guest return pc -> landing (or body for non-checked blocks,
// or native FEX pc). Probed directly by the JIT-resident ret trampoline without spilling registers or reading TPIDR;
// a collision probes landings[] next (independent hash) before falling back to pinguin_lookup_ret.
enum { RET_BITS = 18 };
static struct pinguin_lookup_entry ret_table[1 << RET_BITS] __attribute__((aligned(16)));
static inline struct pinguin_lookup_entry *ret_slot(uint64_t pc) {
    return &ret_table[((pc ^ (pc >> RET_BITS)) >> 2) & ((1u << RET_BITS) - 1)];
}
// Guest return address -> its landing (landing_for).
enum { LANDING_BITS = 18 };
static struct pinguin_lookup_entry landings[1 << LANDING_BITS] __attribute__((aligned(16)));
static inline struct pinguin_lookup_entry *landing_slot(uint64_t pc) {
    return &landings[((pc ^ (pc >> 20)) >> 2) & ((1u << LANDING_BITS) - 1)];
}
uint64_t pinguin_lookup_miss_rec[REC_SIZE / 8] = {0, PINGUIN_EXIT_LOOKUP, ~0ull, 0, 0};
// pinguin_lookup_br's exit: every register is the guest's (dispatch.c then enters FEX's code run as it is exactly).
uint64_t pinguin_lookup_exact_rec[REC_SIZE / 8] = {0, PINGUIN_EXIT_LOOKUP, ~0ull, 0, 0};
uint64_t pinguin_fault_rec[REC_SIZE / 8] = {0, PINGUIN_EXIT_FAULT, ~0ull, 0, 0};

// Safepoint for full resets: threads count themselves while in translated code and wait at the barrier.
atomic_int pinguin_in_guest, pinguin_barrier;
void (*pinguin_request_all_exits)(void);

// Translated blocks in allocation order (increasing rx), to map a host pc back to its guest instruction. `counts`
// is stored outside the executable JIT buffer in ordinary RW memory chunks so hot code stays dense in L1 I-cache.
static struct block_record {
    uint64_t rx, guest_pc, self_stub, checked_entry;
    const uint8_t *counts;
    uint32_t insns, hot_words;
    uint64_t words;
} *block_order;
static _Atomic size_t block_order_len;
static size_t block_order_cap;

pinguin_page_note_fn pinguin_on_translated_page;

// A block starts directly at its prologue (PROLOGUE_WORDS, the entry point), followed by the retiring nop (body) and
// the hot translated instructions. Cold exit stubs, self_stub, self-checks and lookup literals live in the cold portion
// of the same 1 MiB slab (within +-1 MiB so b.cond, cbz and adr reach directly). Backward branches chain straight to
// body with zero per-loop check instructions; when an exit is requested, the kicker temporarily arms the running
// block's retiring nop to branch to self_stub and restores it once exits are served.
enum { MAX_BLOCK_INSNS = 128, MAP_BITS = 21, PROLOGUE_WORDS = 2, TRAMP_BYTES = 192 };

void (*pinguin_translate_emit_hook)(uint32_t word);

// How far a patched direct branch may reach (B: +-128 MiB). PINGUIN_NATIVE_BRANCH_RANGE lowers it so tests send
// chains the far way.
static int64_t branch_range = 1ll << 27;

static pinguin_jit_region jit;
static size_t jit_pool;  // FEX's code memory, after the cache in the same region
// Hot/cold slab allocator within jit.size: each slab is at most 1 MiB (first quarter hot, rest cold).
static size_t slab_size, hot_cap, cold_cap, hot_reserve, cold_reserve;
static size_t slab_base, hot_used, cold_used;
static uint64_t generation;
static _Atomic uint32_t *block_map;  // zero, TOMBSTONE or a one-based index in block_order
static size_t block_count, tombstones;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

// Out-of-JIT metadata storage for block instruction counts & kinds.
struct count_chunk { struct count_chunk *next; size_t used, cap; uint8_t data[]; };
static struct count_chunk *count_chunks;

static uint8_t *alloc_counts(size_t bytes) {
    if (!count_chunks || count_chunks->used + bytes > count_chunks->cap) {
        size_t cap = 256 * 1024;
        if (bytes > cap) cap = bytes;
        struct count_chunk *c = malloc(sizeof(*c) + cap);
        if (!c) return NULL;
        c->next = count_chunks;
        c->used = 0;
        c->cap = cap;
        count_chunks = c;
    }
    uint8_t *p = count_chunks->data + count_chunks->used;
    count_chunks->used += bytes;
    return p;
}

static void free_count_chunks(void) {
    for (struct count_chunk *c = count_chunks, *next; c; c = next) { next = c->next; free(c); }
    count_chunks = NULL;
}

// Temporarily armed retiring words for threads kicked out of direct-branch loops (restored by pinguin_cache_disarm_kicks).
enum { MAX_ARMED_KICKS = 64 };
static struct { uint64_t body, guest_pc, entry, gen; } armed_kicks[MAX_ARMED_KICKS];
static size_t narmed_kicks;

// Blocks translated from each guest page, so that a write to the page can retire them.
// guard: for a block that checks its guest code, the word its check passes first (0 for the others), and guard_word
// the branch to its exit that replaces it when the block is retired, so that a retired block no longer reads guest
// memory that may be gone.
struct page_block { uint64_t page, guest_pc, end, entry, self_stub, guard; uint32_t guard_word; struct page_block *next; };
enum { PAGE_BUCKETS = 1 << 16 };
static struct page_block *page_index[PAGE_BUCKETS];
// Both shifts: with 16 KiB host pages, page >> 12 alone left three buckets in four empty.
static inline size_t page_bucket(uint64_t page) { return ((page >> 12) ^ (page >> 14)) & (PAGE_BUCKETS - 1); }

// The 2 MiB regions that hold guest code with translations (a hash of the region picks the bit; regions sharing one
// only cost a walk), so that pinguin_cache_invalidate_range passes over the rest without looking up each page. FEX
// zeroes its 4 MiB return stack with madvise each time a write retires x86 code, and walking each of its pages here
// cost 0.4 ms a time: a quarter of a core while a Unity game's JIT wrote its code. Under the translator's lock.
enum { REGION_SHIFT = 21, REGIONS = 1 << 18 };
static uint64_t code_regions[REGIONS / 64];
static inline size_t region_of(uint64_t addr) { return (addr >> REGION_SHIFT) & (REGIONS - 1); }
static inline bool region_has_code(uint64_t addr) { return code_regions[region_of(addr) / 64] >> (region_of(addr) % 64) & 1; }
#define TOMBSTONE UINT32_MAX

// The body of the latest retired block of each guest pc (a hash of the pc picks the slot; a collision only loses one).
// Direct jumps chained into a retired block stay as they are, and its body leaves for the dispatcher: a hot loop whose
// next block was retired once left translated code on every pass (113 million times in a 140 s Java run, nearly all
// its lookup exits). When the pc is translated again, that body jumps to the new one instead.
enum { FORWARD_BITS = 18 };
static struct forward { uint64_t pc, body; } *forwards;
static inline struct forward *forward_of(uint64_t pc) {
    return &forwards[((pc >> 2) * 0x9e3779b97f4a7c15ull) >> (64 - FORWARD_BITS)];
}

static inline uint8_t *rw_of(uint64_t rx) { return (uint8_t *)jit.rw + (rx - (uint64_t)(uintptr_t)jit.rx); }
static inline uint64_t hot_rx_now(void) { return (uint64_t)(uintptr_t)jit.rx + slab_base + hot_used; }
static inline uint64_t cold_rx_now(void) { return (uint64_t)(uintptr_t)jit.rx + slab_base + hot_cap + cold_used; }
static inline uint64_t ret_trampoline_rx(void) { return (uint64_t)(uintptr_t)jit.rx; }

// Calls translated with a host bl over a landing, returns through the fast ret trampoline / pinguin_lookup_ret.
static bool predict_returns = true;
// Guest addresses (adr, adrp, literals, return addresses) made with adrp from the translation's own pc when within its
// 4 GiB reach, else with a mov sequence. PINGUIN_NATIVE_FAR_ADDRESSES=1 always takes the mov sequence (tests).
static bool near_addresses = true;

// Shared fast-return stub at jit.rx + 0 (TRAMP_BYTES): probes ret_table (and landings[] on collision, with an
// independent shift) using x16/x17 only (dead across RET per AAPCS64), zero spills, zero TPIDR read, zero NZCV touch.
// Misses (or pending exit requests) fall through to pinguin_lookup_ret.
static void emit_ret_trampoline(void) {
    uint32_t *w = (uint32_t *)jit.rw;
    unsigned n = 0;
    enum { LIT_EXIT = 38, LIT_TABLE = 40, LIT_LANDINGS = 42, LIT_SLOW = 44 };  // 8-byte aligned literals at bytes 152..184
    w[n] = 0x58000000u | (((LIT_EXIT - n) & 0x7ffffu) << 5) | 16; n++;         // ldr x16, lit_exit
    w[n++] = 0xb9400000u | (16u << 5) | 16;                                    // ldr w16, [x16]
    unsigned br_exit = n++;                                                    // cbnz w16, .Lslow
    w[n] = 0x58000000u | (((LIT_TABLE - n) & 0x7ffffu) << 5) | 16; n++;        // ldr x16, lit_table
    w[n++] = 0xca400000u | (30u << 16) | (RET_BITS << 10) | (30u << 5) | 17;   // eor x17, x30, x30, lsr #RET_BITS
    w[n++] = 0xd3400000u | (2u << 16) | ((2u + RET_BITS - 1u) << 10) | (17u << 5) | 17;  // ubfx x17, x17, #2, #RET_BITS
    w[n++] = 0x8b000000u | (17u << 16) | (4u << 10) | (16u << 5) | 16;         // add x16, x16, x17, lsl #4
    w[n++] = 0xa9400000u | (17u << 10) | (16u << 5) | 16;                      // ldp x16, x17, [x16]
    w[n++] = 0xca000000u | (30u << 16) | (16u << 5) | 16;                      // eor x16, x16, x30
    unsigned br_miss1 = n++;                                                   // cbnz x16, .Lnext
    unsigned br_null1 = n++;                                                   // cbz  x17, .Lnext
    w[n++] = predict_returns ? 0xd65f0220u : 0xd61f0220u;                      // ret x17 / br x17
    unsigned next = n;
    unsigned br_miss2 = 0, br_null2 = 0;
    if (predict_returns) {
        w[n] = 0x58000000u | (((LIT_LANDINGS - n) & 0x7ffffu) << 5) | 16; n++; // ldr x16, lit_landings
        w[n++] = 0xca400000u | (30u << 16) | (20u << 10) | (30u << 5) | 17;    // eor x17, x30, x30, lsr #20
        w[n++] = 0xd3400000u | (2u << 16) | ((2u + LANDING_BITS - 1u) << 10) | (17u << 5) | 17;  // ubfx x17, x17, #2, #LANDING_BITS
        w[n++] = 0x8b000000u | (17u << 16) | (4u << 10) | (16u << 5) | 16;     // add x16, x16, x17, lsl #4
        w[n++] = 0xa9400000u | (17u << 10) | (16u << 5) | 16;                  // ldp x16, x17, [x16]
        w[n++] = 0xca000000u | (30u << 16) | (16u << 5) | 16;                  // eor x16, x16, x30
        br_miss2 = n++;                                                        // cbnz x16, .Lslow
        br_null2 = n++;                                                        // cbz  x17, .Lslow
        w[n++] = 0xd65f0220u;                                                  // ret x17
    }
    unsigned slow = n;
    w[br_exit] = 0x35000000u | (((slow - br_exit) & 0x7ffffu) << 5) | 16;      // cbnz w16, .Lslow
    w[br_miss1] = 0xb5000000u | (((next - br_miss1) & 0x7ffffu) << 5) | 16;    // cbnz x16, .Lnext
    w[br_null1] = 0xb4000000u | (((next - br_null1) & 0x7ffffu) << 5) | 17;    // cbz  x17, .Lnext
    if (predict_returns) {
        w[br_miss2] = 0xb5000000u | (((slow - br_miss2) & 0x7ffffu) << 5) | 16;
        w[br_null2] = 0xb4000000u | (((slow - br_null2) & 0x7ffffu) << 5) | 17;
    }
    if (pinguin_host_ctx_register_ro) {
        w[n++] = 0xd53bd060u | 16;                                             // mrs x16, tpidrro_el0
        w[n++] = 0x927df000u | (16u << 5) | 16;                                // and x16, x16, #~7
        w[n++] = 0xf9400000u | (((unsigned)pinguin_host_ctx_offset / 8u) << 10) | (16u << 5) | 16;  // ldr x16, [x16, #off]
    } else {
        w[n++] = 0xd53bd040u | 16;                                             // mrs x16, tpidr_el0
        if (pinguin_host_ctx_offset)
            w[n++] = 0xf9400000u | (((unsigned)pinguin_host_ctx_offset / 8u) << 10) | (16u << 5) | 16;
    }
    w[n++] = 0xf9000000u | ((CTX_PC / 8u) << 10) | (16u << 5) | 30;            // str x30, [x16, #CTX_PC]
    w[n] = 0x58000000u | (((LIT_SLOW - n) & 0x7ffffu) << 5) | 17; n++;         // ldr x17, lit_slow
    w[n++] = 0xd61f0220u;                                                      // br x17
    if (n > LIT_EXIT) abort();
    while (n < LIT_EXIT) w[n++] = 0xd503201fu;
    *(uint64_t *)&w[LIT_EXIT] = (uint64_t)(uintptr_t)&pinguin_exit_pending;
    *(uint64_t *)&w[LIT_TABLE] = (uint64_t)(uintptr_t)ret_table;
    *(uint64_t *)&w[LIT_LANDINGS] = (uint64_t)(uintptr_t)landings;
    *(uint64_t *)&w[LIT_SLOW] = (uint64_t)(uintptr_t)(predict_returns ? pinguin_lookup_ret : pinguin_lookup);
    pinguin_host_jit_flush(jit.rx, TRAMP_BYTES);
}

int pinguin_cache_init(size_t jit_bytes) {
    const char *predict = getenv("PINGUIN_NATIVE_PREDICT_RETURNS");
    predict_returns = !predict || strcmp(predict, "0");
    const char *far = getenv("PINGUIN_NATIVE_FAR_ADDRESSES");
    near_addresses = !far || !strcmp(far, "0");
    const char *kib = getenv("PINGUIN_NATIVE_JIT_KB");  // a small cache makes tests reset it often
    if (kib && strtoull(kib, NULL, 0)) jit_bytes = (size_t)strtoull(kib, NULL, 0) << 10;
    // FEX's code memory (core/jitpool.c) is the end of the same region: on iOS the debugger authorises one region per
    // launch, and then leaves.
    jit_bytes = (jit_bytes + 0xffff) & ~(size_t)0xffff;
    size_t pool = pinguin_jit_pool_bytes();
    uint64_t available = pinguin_host_memory_available();
    size_t wanted = jit_bytes + pool;
    if (available != UINT64_MAX && wanted > available / 8) {
        const size_t minimum_cache = 32u << 20, minimum_pool = 128u << 20;
        size_t cache_floor = jit_bytes < minimum_cache ? jit_bytes : minimum_cache;
        size_t pool_floor = pool < minimum_pool ? pool : minimum_pool;
        size_t floor = cache_floor + pool_floor;
        if (floor > available / 2) return -PINGUIN_ENOMEM;
        // The iOS debugger touches every page of the code region. Budget both caches together.
        size_t budget = (size_t)(available / 8) & ~(size_t)0xffff;
        if (budget < floor) budget = floor;
        size_t extra = budget - floor;
        size_t cache_extra = extra ? (size_t)((__uint128_t)extra * (jit_bytes - cache_floor) / (wanted - floor)) : 0;
        jit_bytes = cache_floor + (cache_extra & ~(size_t)0xffff);
        pool = budget - jit_bytes;
    }
    int r = pinguin_host_jit_reserve(jit_bytes + pool, &jit);
    if (r) return r;
    jit.size = jit_bytes;
    jit_pool = pool;
    if (pool)
        pinguin_jit_adopt(&(pinguin_jit_region){(uint8_t *)jit.rw + jit_bytes, (uint8_t *)jit.rx + jit_bytes, pool});
    slab_size = jit.size < (1u << 20) ? jit.size : (1u << 20);
    hot_cap = (slab_size / 4) & ~(size_t)15;
    cold_cap = slab_size - hot_cap;
    hot_reserve = hot_cap < 16384 ? hot_cap / 2 : 8192;
    cold_reserve = cold_cap < (96u << 10) ? cold_cap / 2 : (48u << 10);
    slab_base = 0;
    hot_used = TRAMP_BYTES;
    cold_used = 0;
    block_map = calloc((size_t)1 << MAP_BITS, sizeof(*block_map));
    if (!block_map) return -PINGUIN_ENOMEM;
    forwards = calloc((size_t)1 << FORWARD_BITS, sizeof(*forwards));
    if (!forwards) return -PINGUIN_ENOMEM;
    // Hot blocks are ~40 bytes; untouched pages of the array cost nothing.
    block_order_cap = jit.size / 64 + 64;
    if (block_order_cap >= TOMBSTONE) return -PINGUIN_ENOMEM;
    block_order = calloc(block_order_cap, sizeof(*block_order));
    if (!block_order) return -PINGUIN_ENOMEM;
    pinguin_lookup_miss_rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
    pinguin_fault_rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
    const char *range = getenv("PINGUIN_NATIVE_BRANCH_RANGE");
    if (range) branch_range = strtoll(range, NULL, 0);
    emit_ret_trampoline();
    return 0;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void reset_locked(void) {
    for (size_t i = 0; i < PAGE_BUCKETS; i++) {
        for (struct page_block *b = page_index[i], *next; b; b = next) { next = b->next; free(b); }
        page_index[i] = NULL;
    }
    free_count_chunks();
    memset(code_regions, 0, sizeof(code_regions));
    slab_base = 0;
    hot_used = TRAMP_BYTES;
    cold_used = 0;
    narmed_kicks = 0;
    block_count = 0;
    tombstones = 0;
    atomic_store(&block_order_len, 0);
    pinguin_stats.resets++;
    pinguin_stats.reset_at_ms = now_ns() / 1000000;
    generation++;
    memset(block_map, 0, ((size_t)1 << MAP_BITS) * sizeof(*block_map));
    memset(forwards, 0, ((size_t)1 << FORWARD_BITS) * sizeof(*forwards));
    memset(pinguin_lookup_table, 0, sizeof(pinguin_lookup_table));
    memset(ret_table, 0, sizeof(ret_table));
    memset(landings, 0, sizeof(landings));
}

static bool has_slab_room_locked(void) {
    if (hot_used + hot_reserve <= hot_cap && cold_used + cold_reserve <= cold_cap) return true;
    return slab_base + slab_size + slab_size <= jit.size;
}

static bool needs_reset_locked(void) {
    return !has_slab_room_locked() || (block_count + tombstones) * 2 > ((size_t)1 << MAP_BITS) ||
           atomic_load_explicit(&block_order_len, memory_order_relaxed) == block_order_cap;
}

static void ensure_slab_locked(void) {
    if (hot_used + hot_reserve <= hot_cap && cold_used + cold_reserve <= cold_cap) return;
    slab_base += slab_size;
    hot_used = 0;
    cold_used = 0;
}

// Resets the cache once no thread runs translated code: every thread leaves at its next check and parks.
static void safepoint_reset(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&pinguin_barrier, &expected, 1)) {
        while (atomic_load(&pinguin_barrier)) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
        return;
    }
    uint64_t began = now_ns();
    if (pinguin_request_all_exits) pinguin_request_all_exits();
    while (atomic_load(&pinguin_in_guest) > 0) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
    pthread_mutex_lock(&cache_lock);
    reset_locked();
    pthread_mutex_unlock(&cache_lock);
    pinguin_stats.reset_wait_us = (now_ns() - began) / 1000;
    atomic_store(&pinguin_barrier, 0);
}

void pinguin_cache_invalidate_all(void) {
    safepoint_reset();
}

void pinguin_cache_mappings(uint64_t *rx, uint64_t *rw, size_t *size, size_t *pool) {
    *rx = (uint64_t)(uintptr_t)jit.rx;
    *rw = (uint64_t)(uintptr_t)jit.rw;
    *size = jit.size;
    *pool = jit_pool;
}

size_t pinguin_cache_used(void) {
    return __atomic_load_n(&slab_base, __ATOMIC_RELAXED) + __atomic_load_n(&hot_used, __ATOMIC_RELAXED) +
           __atomic_load_n(&cold_used, __ATOMIC_RELAXED);
}

uint64_t pinguin_cache_generation(void) {
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

// Writers may run without the translator's lock: one claims the slot (BUSY matches no guest pc, so pinguin_lookup
// misses meanwhile) and the others leave it, which only means a later miss fills it.
#define BUSY 1ull
static void fill_slot(uint64_t pc, uint64_t entry) {
    struct pinguin_lookup_entry *slot = lookup_slot(pc);
    uint64_t old = __atomic_load_n(&slot->guest_pc, __ATOMIC_RELAXED);
    if (old == BUSY || (old == pc && __atomic_load_n(&slot->entry, __ATOMIC_RELAXED) == entry)) return;
    if (!__atomic_compare_exchange_n(&slot->guest_pc, &old, BUSY, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&slot->entry, entry, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->guest_pc, pc, __ATOMIC_RELEASE);
}

static void fill_ret_slot(uint64_t pc, uint64_t target) {
    struct pinguin_lookup_entry *slot = ret_slot(pc);
    uint64_t old = __atomic_load_n(&slot->guest_pc, __ATOMIC_RELAXED);
    if (old == BUSY || (old == pc && __atomic_load_n(&slot->entry, __ATOMIC_RELAXED) == target)) return;
    if (!__atomic_compare_exchange_n(&slot->guest_pc, &old, BUSY, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&slot->entry, target, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->guest_pc, pc, __ATOMIC_RELEASE);
}

// A pc's first slot. Mixed: nearby pcs (FEX's blocks lie next to each other) used to fill runs of neighbouring slots, and
// a lookup walked them.
static inline size_t map_home(uint64_t pc) {
    return (size_t)(((pc >> 2) * 0x9e3779b97f4a7c15ull) >> (64 - MAP_BITS));
}

// The block record is immutable until a full reset. Readers hold the cache
// lock or participate in the reset barrier. Publishing one index saves
// 24 MiB over repeating the guest pc and entry in every hash slot.
static uint64_t map_find(uint64_t pc) {
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = map_home(pc);; i = (i + 1) & mask) {
        uint32_t at = atomic_load_explicit(&block_map[i], memory_order_acquire);
        if (!at) return 0;
        if (at != TOMBSTONE && block_order[at - 1].guest_pc == pc)
            return block_order[at - 1].rx;
    }
}

// FEX's code run as it is (core/jitpool.c): pinguin_lookup and ret_table jump straight to it, as to a block.
void pinguin_cache_note_native(uint64_t pc) {
    fill_slot(pc, pc);
    fill_ret_slot(pc, pc);
}

// Where a return to a guest pc lands: the 1-instruction landing (`b body`) that follows the host bl of the call before
// it (emit_call). ret_table holds the landing (or body when no landing exists) so the ret trampoline's ret goes where
// the host's return predictor expects it, skipping the prologue altogether. pinguin_lookup_table always holds entry
// (with its prologue) for br/blr and slow-path return misses.
static uint64_t landing_for(uint64_t pc) {
    struct pinguin_lookup_entry *slot = landing_slot(pc);
    if (__atomic_load_n(&slot->guest_pc, __ATOMIC_ACQUIRE) != pc) return 0;
    uint64_t landing = __atomic_load_n(&slot->entry, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&slot->guest_pc, __ATOMIC_ACQUIRE) == pc ? landing : 0;  // any landing of pc will do
}

// Under the translator's lock; BUSY prevents a concurrent ret trampoline probe from pairing old guest_pc with new entry.
static void landing_put(uint64_t pc, uint64_t landing) {
    struct pinguin_lookup_entry *slot = landing_slot(pc);
    __atomic_store_n(&slot->guest_pc, BUSY, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->entry, landing, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->guest_pc, pc, __ATOMIC_RELEASE);
}

uint64_t pinguin_cache_return_landing(uint64_t pc) { return landing_for(pc); }

static inline bool checks(uint64_t entry);

// Refills both pinguin_lookup_table (always entry, for br/blr/slow ret) and ret_table (landing or body, for fast ret).
static void fill_block_slot(uint64_t pc, uint64_t entry) {
    fill_slot(pc, entry);
    if (!checks(entry)) {
        uint64_t landing = landing_for(pc);
        fill_ret_slot(pc, landing ? landing : entry + PROLOGUE_WORDS * 4);
    }
}

void *pinguin_cache_lookup(uint64_t guest_pc) {
    uint64_t entry = map_find(guest_pc);
    if (entry) fill_block_slot(guest_pc, entry);
    return (void *)(uintptr_t)entry;
}

// Takes the first retired slot on pc's way, or the empty slot that ends it. FEX's ic ivau retires thousands of blocks a
// second; with retired slots kept until a reset, lookups walked ever longer runs of them (half of a busy thread's time).
static void map_insert(uint32_t index) {
    uint64_t pc = block_order[index - 1].guest_pc;
    size_t mask = ((size_t)1 << MAP_BITS) - 1, i = map_home(pc), reuse = SIZE_MAX;
    for (;; i = (i + 1) & mask) {
        uint32_t at = atomic_load_explicit(&block_map[i], memory_order_relaxed);
        if (!at) {
            if (reuse != SIZE_MAX) { i = reuse; tombstones--; }
            block_count++;
            break;
        }
        if (at == TOMBSTONE) {
            if (reuse == SIZE_MAX) reuse = i;
        } else if (block_order[at - 1].guest_pc == pc) break;
    }
    atomic_store_explicit(&block_map[i], index, memory_order_release);
    fill_block_slot(pc, block_order[index - 1].rx);
}

// ---- emitter ----

enum { LOOKUP_RET_SLOW = 0, LOOKUP_BR = 1, LOOKUP_RET_TRAMP = 2 };

typedef struct {
    uint64_t hot_rx;       // hot block start in slab
    uint64_t cold_rx;      // cold stubs start in same slab
    uint64_t start_rx;     // active emit base (hot_rx while emitting body, cold_rx in finish_block/self_check)
    uint32_t n;            // words emitted into active buffer
    uint32_t hot_words;    // hot words emitted before switching to cold
    bool in_cold;
    struct { uint32_t site; uint32_t reason; uint64_t pc; bool cold; } stubs[MAX_BLOCK_INSNS * 2 + 3];
    unsigned nstubs;
    uint32_t lookup_literals[MAX_BLOCK_INSNS + 1];
    uint8_t lookup_kind[MAX_BLOCK_INSNS + 1];
    unsigned nlookups;
    uint64_t landing_pc;   // the return address of the call that ends the block (emit_call), or 0
    uint32_t landing_at;   // its landing's first word (in hot_rx)
    uint64_t self_stub;        // exit used once the block is retired or kicked
    uint64_t self_stub_saved;  // the same exit past its spill, for callers that already saved x16/x17
    uint64_t checked_entry;    // cold entry (with spill) for direct chains to checked blocks
    uint64_t guest_pc;         // first guest instruction of the block
    bool checked;              // from a page left writable: the block checks its guest code on entry
    uint64_t guard;            // the check's first word that retiring replaces (checked blocks)
    unsigned side_exits;       // conditional branches the block went on past
    bool has_blr_ic;           // monomorphic inline cache for BLR xN (rn < 30, unauthenticated)
    uint8_t blr_rn;
    uint64_t blr_ret_pc;
    uint32_t blr_ldr_at, blr_cbnz_at, blr_b_at;
} emitter;

static void switch_to_cold(emitter *e) {
    e->hot_words = e->n;
    e->start_rx = e->cold_rx;
    e->n = 0;
    e->in_cold = true;
}

// Instructions go through put(); exit records and literals are data written in place.
static inline void put(emitter *e, uint32_t w) {
    ((uint32_t *)rw_of(e->start_rx))[e->n] = w;
    if (pinguin_translate_emit_hook) pinguin_translate_emit_hook(w);
    e->n++;
}

static inline uint64_t here(emitter *e) { return e->start_rx + (uint64_t)e->n * 4; }

static void emit_mov(emitter *e, unsigned rd, uint64_t value) {
    bool first = true;
    for (unsigned hw = 0; hw < 4; hw++) {
        uint32_t chunk = (value >> (16 * hw)) & 0xffff;
        if (!chunk && !(first && hw == 3)) continue;
        put(e, (first ? 0xd2800000u : 0xf2800000u) | (hw << 21) | (chunk << 5) | rd);
        first = false;
    }
    if (first) put(e, 0xd2800000u | rd);
}

static inline uint32_t ldr_x_imm(unsigned rt, unsigned rn, unsigned off) { return 0xf9400000u | ((off / 8) << 10) | (rn << 5) | rt; }
static inline uint32_t str_x_imm(unsigned rt, unsigned rn, unsigned off) { return 0xf9000000u | ((off / 8) << 10) | (rn << 5) | rt; }
static inline uint32_t b_to(uint64_t from, uint64_t to) { return 0x14000000u | (uint32_t)(((int64_t)(to - from) >> 2) & 0x3ffffff); }

// Exit sites are a b, or a b.cond or cbz/cbnz (a side exit, whose 19-bit offset reaches 1 MiB either way).
static inline bool conditional_site(uint32_t w) { return (w & 0xfc000000u) != 0x14000000u; }

static inline bool site_reaches(uint32_t w, uint64_t from, uint64_t to) {
    int64_t off = (int64_t)(to - from), reach = conditional_site(w) ? 1ll << 20 : branch_range;
    return off > -reach && off < reach;
}

// The site's word sent from `from` to `to`, its kind and condition kept.
static inline uint32_t site_to(uint32_t w, uint64_t from, uint64_t to) {
    if (!conditional_site(w)) return b_to(from, to);
    return (w & ~(0x7ffffu << 5)) | (uint32_t)((((int64_t)(to - from) >> 2) & 0x7ffff) << 5);
}

// Where a conditional site's word branches.
static inline uint64_t site_target(uint32_t w, uint64_t at) {
    return at + (uint64_t)(((int64_t)(int32_t)(w << 8) >> 13) * 4);
}

// Loads the guest context pointer into reg.
static void emit_ctx(emitter *e, unsigned reg) {
    if (pinguin_host_ctx_register_ro) {
        put(e, 0xd53bd060u | reg);                          // mrs reg, tpidrro_el0
        put(e, 0x927df000u | (reg << 5) | reg);              // and reg, reg, #~7 (Darwin keeps the CPU number in the low bits)
        put(e, ldr_x_imm(reg, reg, (unsigned)pinguin_host_ctx_offset));
    } else {
        put(e, 0xd53bd040u | reg);                          // mrs reg, tpidr_el0
        if (pinguin_host_ctx_offset) put(e, ldr_x_imm(reg, reg, (unsigned)pinguin_host_ctx_offset));
    }
}

// Picks a register in x0..x15 that the mask does not name.
static unsigned pick(uint32_t mask, unsigned avoid) {
    for (unsigned r = 9; r < 16; r++)
        if (!(mask & (1u << r)) && r != avoid) return r;
    for (unsigned r = 0; r < 9; r++)
        if (!(mask & (1u << r)) && r != avoid) return r;
    return 15;
}

// Makes A the context pointer and saves guest A in the context at `slot`; B keeps its guest value. Every guest
// register is live and sp may be misaligned, so A is freed without memory first: ADD/SUB (extended register) accept
// sp, which swaps sp and A. Guest B is parked below the guest sp through A, a general register, so no access uses sp
// as its base. While sp holds a guest value, no host signal frame lands on it: the layer only handles synchronous
// faults, on an alternate signal stack (Linux) or a Mach exception thread (Darwin), and ignores SIGPIPE.
static void emit_free(emitter *e, unsigned a, unsigned b, unsigned slot) {
    put(e, 0x8b2063ffu | (a << 16));                  // add sp, sp, xA       sp = S + a
    put(e, 0xcb2063e0u | (a << 16) | a);              // sub xA, sp, xA       xA = S
    put(e, 0xcb2063ffu | (a << 16));                  // sub sp, sp, xA       sp = a
    put(e, 0xf81f8000u | (a << 5) | b);               // stur xB, [xA, #-8]   [S - 8] = b
    put(e, 0x910003e0u | b);                          // mov xB, sp           xB = a
    put(e, 0x9100001fu | (a << 5));                   // mov sp, xA           sp = S
    emit_ctx(e, a);
    put(e, str_x_imm(b, a, slot));
    put(e, 0x910003e0u | b);                          // mov xB, sp
    put(e, 0xf85f8000u | (b << 5) | b);               // ldur xB, [xB, #-8]   xB = b
}

// Saves guest x16/x17 in the context and leaves x16 holding the context pointer.
static void emit_spill16(emitter *e) {
    emit_free(e, 16, 17, CTX_X16);
    put(e, str_x_imm(17, 16, CTX_X16 + 8));
}

// Block entry, with the context in x16: guest x16/x17 come back from it, x16 last as it is the base.
static void emit_prologue(emitter *e) {
    uint32_t start = e->n;
    put(e, ldr_x_imm(17, 16, CTX_X16 + 8));
    put(e, ldr_x_imm(16, 16, CTX_X16));
    if (e->n - start != PROLOGUE_WORDS) abort();
}

// rd = value, a guest address: adrp from this word's page (and an add for the low 12 bits) when value's page is within
// adrp's 4 GiB, as guest code and its translation share the address space; a mov sequence otherwise (up to four words).
// rd must not be 31 (an add there would be to sp).
static void emit_addr(emitter *e, unsigned rd, uint64_t value) {
    int64_t pages = (int64_t)(value >> 12) - (int64_t)(here(e) >> 12);
    if (!near_addresses || pages < -(1ll << 20) || pages >= (1ll << 20)) {
        pinguin_stats.far_addresses++;
        emit_mov(e, rd, value);
        return;
    }
    pinguin_stats.near_addresses++;
    put(e, 0x90000000u | ((uint32_t)(pages & 3) << 29) | ((uint32_t)((pages >> 2) & 0x7ffff) << 5) | rd);  // adrp
    if (value & 0xfff) put(e, 0x91000000u | ((uint32_t)(value & 0xfff) << 10) | (rd << 5) | rd);  // add rd, rd, #lo12
}

// A literal load: rt = [addr], as an ldr of the given unsigned-offset opcode (8-byte or 4-byte, scaled by size).
static void emit_literal_load(emitter *e, uint32_t op, unsigned rt, uint64_t addr, unsigned size) {
    int64_t pages = (int64_t)(addr >> 12) - (int64_t)(here(e) >> 12);
    if (near_addresses && !(addr & (size - 1)) && pages >= -(1ll << 20) && pages < (1ll << 20)) {
        pinguin_stats.near_addresses++;
        put(e, 0x90000000u | ((uint32_t)(pages & 3) << 29) | ((uint32_t)((pages >> 2) & 0x7ffff) << 5) | rt);
        put(e, op | ((uint32_t)((addr & 0xfff) / size) << 10) | (rt << 5) | rt);  // ldr rt, [rt, #lo12]
        return;
    }
    emit_addr(e, rt, addr);
    put(e, op | (rt << 5) | rt);
}

// Makes C the context pointer and S guest x18, with every other register and sp exact.
static void x18_begin(emitter *e, unsigned s, unsigned c) {
    pinguin_stats.x18_insns++;
    emit_free(e, c, s, CTX_TMP_C);
    put(e, str_x_imm(s, c, CTX_TMP_S));
    put(e, ldr_x_imm(s, c, CTX_X18));
}

static void x18_end(emitter *e, unsigned s, unsigned c, bool write_x18) {
    if (write_x18) put(e, str_x_imm(s, c, CTX_X18));
    put(e, ldr_x_imm(s, c, CTX_TMP_S));
    put(e, ldr_x_imm(c, c, CTX_TMP_C));
}

// An exit through a stub: word is the site's branch (b, or a b.cond or cbz/cbnz for a side exit), patched in
// finish_block to reach the stub in the cold slab.
static void stub_site(emitter *e, uint32_t reason, uint64_t pc, uint32_t word) {
    e->stubs[e->nstubs].site = e->n;
    e->stubs[e->nstubs].reason = reason;
    e->stubs[e->nstubs].pc = pc;
    e->stubs[e->nstubs].cold = e->in_cold;
    e->nstubs++;
    put(e, word);
}

static void stub_ref(emitter *e, uint32_t reason, uint64_t pc) { stub_site(e, reason, pc, 0x14000000u); }

// A guest call (bl, blr) returning to ret_pc, before x30 gets ret_pc: a host bl over a 1-instruction landing (`b body`),
// so the host's return predictor expects the callee's return there, where the fast ret trampoline's ret goes.
// Because x16/x17 are dead across RET, the landing needs no prologue at all.
static void emit_call(emitter *e, uint64_t ret_pc) {
    if (!predict_returns) return;
    uint32_t bl_at = e->n;
    put(e, 0x94000000u);  // bl past the 1-word landing (patched below)
    e->landing_pc = ret_pc;
    e->landing_at = e->n;
    stub_ref(e, PINGUIN_EXIT_LOOKUP, ret_pc);
    *((uint32_t *)rw_of(e->start_rx) + bl_at) = 0x94000000u | ((e->n - bl_at) & 0x3ffffffu);
}

// The svc of a generated host call stub (`mov x8, #0x4d44; svc #0`, then ret): pinguin_fast_hostcall makes the call from
// here when the host marked it fast, then the block goes on to the stub's ret; otherwise the block exits as for any
// svc. Guest x30 waits in the context meanwhile.
static void emit_fast_hostcall(emitter *e, uint64_t pc) {
    enum { X30 = 30 * 8 };  // pinguin_ctx's x[30]
    uint32_t ldp16 = 0xa9400000u | ((CTX_X16 / 8) << 15) | (17 << 10) | (16 << 5) | 16;  // ldp x16, x17, [x16, #x16]
    emit_spill16(e);
    put(e, str_x_imm(30, 16, X30));
    emit_mov(e, 17, (uint64_t)(uintptr_t)pinguin_fast_hostcall);
    put(e, 0xd63f0220u);                  // blr x17
    put(e, 0x35000000u | (4u << 5) | 17);  // cbnz w17, made by the dispatcher (four words ahead)
    put(e, ldr_x_imm(30, 16, X30));
    put(e, ldp16);
    stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + 4);
    put(e, ldr_x_imm(30, 16, X30));
    put(e, ldp16);
    stub_ref(e, PINGUIN_EXIT_SYSCALL, pc + 4);
}

// The lookup of an indirect branch's guest target (x17, also in the context's pc; x16 the context), in its block's cold
// code, as pinguin_lookup_br does it but with a br of its own: the host predicts each such branch apart, as it does
// native code's. One routine for every br and every blr that missed its inline cache had a single indirect branch for
// all their targets, mispredicted most of the time, and its cost showed on the first words of the blocks it reached
// ("prologues" in the profile: 55-70% of the translator's added words in FEX's own code, which compiles x86 at a
// game's loads). A miss, an entry a code run as it is, or a requested exit goes on to pinguin_lookup_br. 19
// instructions and two literals; the hit's br is the 16th word.
static void emit_site_lookup(emitter *e) {
    uint32_t miss_at[4];
    put(e, 0xa9000600u);  // stp x0, x1, [x16]
    uint32_t table_at = e->n;
    put(e, 0x58000000u);  // ldr x0, =pinguin_lookup_table (patched)
    put(e, 0xca400000u | (17u << 16) | (20u << 10) | (17u << 5) | 1u);  // eor x1, x17, x17, lsr #20
    put(e, 0xd3400000u | (2u << 16) | ((2u + LOOKUP_BITS - 1u) << 10) | (1u << 5) | 1u);  // ubfx x1, x1, #2, #20
    put(e, 0x8b000000u | (1u << 16) | (4u << 10));  // add x0, x0, x1, lsl #4
    put(e, 0xa9400001u);  // ldp x1, x0, [x0]
    put(e, 0xca000000u | (17u << 16) | (1u << 5) | 1u);  // eor x1, x1, x17
    miss_at[0] = e->n;
    put(e, 0xb5000001u);  // cbnz x1, miss
    miss_at[1] = e->n;
    put(e, 0xb4000000u);  // cbz x0, miss
    put(e, 0xca000000u | (17u << 16) | 1u);  // eor x1, x0, x17
    miss_at[2] = e->n;
    put(e, 0xb4000001u);  // cbz x1, miss
    put(e, 0xb9400000u | ((CTX_EXIT_REQUEST / 4u) << 10) | (16u << 5) | 1u);  // ldr w1, [x16, #exit_request]
    miss_at[3] = e->n;
    put(e, 0x35000001u);  // cbnz w1, miss
    put(e, 0xaa0003f1u);  // mov x17, x0
    put(e, 0xa9400600u);  // ldp x0, x1, [x16]
    put(e, 0xd61f0220u);  // br x17
    uint32_t miss = e->n;
    put(e, 0xa9400600u);  // ldp x0, x1, [x16]
    uint32_t br_at = e->n;
    put(e, 0x58000011u);  // ldr x17, =pinguin_lookup_br (patched)
    put(e, 0xd61f0220u);  // br x17
    if (e->n & 1) put(e, 0xd503201fu);
    uint32_t lit = e->n;
    *(uint64_t *)rw_of(here(e)) = (uint64_t)(uintptr_t)pinguin_lookup_table;
    *(uint64_t *)rw_of(here(e) + 8) = (uint64_t)(uintptr_t)pinguin_lookup_br;
    e->n += 4;
    uint32_t *w = (uint32_t *)rw_of(e->start_rx);
    w[table_at] |= ((lit - table_at) & 0x7ffffu) << 5;
    w[br_at] |= ((lit + 2u - br_at) & 0x7ffffu) << 5;
    for (unsigned k = 0; k < 4; k++) w[miss_at[k]] |= ((miss - miss_at[k]) & 0x7ffffu) << 5;
}

// Indirect branch: standard RET (x30, unauthenticated) jumps directly to the shared JIT-resident ret trampoline
// without spilling x16/x17 (dead across RET per AAPCS64). Unauthenticated BLR xN (rn < 30, not emulated x18) probes a
// per-site 1-target inline cache using dead x30 before x30 receives pc + 4: on a hit it branches straight to the
// callee's body with zero register spills, zero TPIDR read, zero NZCV touch and no prologue; on a miss it branches to
// the cold slab, spills x16/x17, binds the IC on first run, and looks its polymorphic targets up there with a branch
// of its own (emit_site_lookup). BR and the other blrs spill x16/x17 and look up likewise in their block's cold code;
// the other rets go through pinguin_lookup_ret.
static void emit_indirect(emitter *e, const a64_insn *i, uint64_t pc) {
    if (i->kind == A64_RET && i->rn == 30 && !i->auth) {
        uint64_t tramp = ret_trampoline_rx();
        int64_t off = (int64_t)(tramp - here(e));
        if (off > -branch_range && off < branch_range) {
            put(e, b_to(here(e), tramp));
        } else {
            e->lookup_kind[e->nlookups] = LOOKUP_RET_TRAMP;
            e->lookup_literals[e->nlookups++] = e->n;
            put(e, 0x10000011u);  // adr x17, literal (patched)
            put(e, 0xf9400231u);  // ldr x17, [x17]
            put(e, 0xd61f0220u);  // br x17
        }
        return;
    }
    if (i->kind == A64_BLR && predict_returns && !i->auth && i->rn < 30 && (pinguin_x18_raw || i->rn != 18)) {
        emit_call(e, pc + 4);  // host bl pushes landing onto RSB; x30 is dead until emit_addr below
        e->has_blr_ic = true;
        e->blr_rn = (uint8_t)i->rn;
        e->blr_ret_pc = pc + 4;
        e->blr_ldr_at = e->n;
        put(e, 0x5800001eu);                                      // ldr x30, .Lcold_ic_pc (patched in finish_block)
        put(e, 0xca1e001eu | ((uint32_t)i->rn << 5));             // eor x30, xRn, x30 (no flags touched)
        e->blr_cbnz_at = e->n;
        put(e, 0xb500001eu);                                      // cbnz x30, .Lcold_ic_miss (patched in finish_block)
        emit_addr(e, 30, pc + 4);
        e->blr_b_at = e->n;
        put(e, 0x14000000u);                                      // b target_body (patched in finish_block / pinguin_chain)
        return;
    }
    emit_spill16(e);
    if (i->rn == 16) put(e, ldr_x_imm(17, 16, CTX_X16));
    else if (i->rn == 17) put(e, ldr_x_imm(17, 16, CTX_X16 + 8));
    else if (i->rn == 18 && !pinguin_x18_raw) put(e, ldr_x_imm(17, 16, CTX_X18));
    else put(e, 0xaa0003f1u | ((uint32_t)i->rn << 16));  // mov x17, xn
    if (i->kind == A64_BLR) {
        emit_call(e, pc + 4);
        emit_addr(e, 30, pc + 4);
    }
    if (i->auth) put(e, 0xdac143f1u);  // xpaci x17
    put(e, str_x_imm(17, 16, CTX_PC));
    // A br, or a blr (FEX's code calls its dispatcher's routines so, x86 registers still in x16/x17), must reach FEX's
    // code run as it is exactly. A ret need not: x16/x17 hold nothing across a return.
    bool br = i->kind == A64_BR || i->kind == A64_BLR;
    e->lookup_kind[e->nlookups] = br ? LOOKUP_BR : LOOKUP_RET_SLOW;
    e->lookup_literals[e->nlookups++] = e->n;
    if (br) {
        put(e, 0x14000000u);  // b to this site's own lookup (emit_site_lookup, placed and patched in finish_block)
        return;
    }
    put(e, 0x10000011u);  // adr x17, literal (patched)
    put(e, 0xf9400231u);  // ldr x17, [x17]
    put(e, 0xd61f0220u);  // br x17
}

// The general registers an instruction reads, and those it writes whole, as far as the translator knows; one it does
// not know reads every register it names.
static void reads_writes(uint32_t w, uint32_t *reads, uint32_t *writes) {
    a64_insn i = a64_decode(w);
    *writes = 0;
    switch (i.kind) {
    case A64_COPY:
        if (a64_reads_writes(w, reads, writes)) return;
        break;
    case A64_ADR:
    case A64_ADRP:
    case A64_MRS_TPIDR:
        *reads = 0;
        *writes = i.rd == 31 ? 0 : 1u << i.rd;
        return;
    case A64_LDR_LIT:
        *reads = 0;
        *writes = i.is_simd || i.prefetch || i.rt == 31 ? 0 : 1u << i.rt;
        return;
    default:
        break;
    }
    *reads = a64_gpr_mask(w);
}

static uint8_t insn_kind(uint32_t w) {
    a64_insn i = a64_decode(w);
    switch (i.kind) {
    case A64_COPY: return !pinguin_x18_raw && (a64_gpr_mask(w) & (1u << 18)) ? PINGUIN_ADDED_X18 : PINGUIN_ADDED_NONE;
    case A64_ADR: case A64_ADRP: case A64_LDR_LIT: return PINGUIN_ADDED_ADDRESS;
    case A64_MRS_TPIDR: case A64_MSR_TPIDR: return PINGUIN_ADDED_TPIDR;
    case A64_B: case A64_BCOND: case A64_CBZ: case A64_TBZ: return PINGUIN_ADDED_BRANCH;
    case A64_BL: return PINGUIN_ADDED_CALL;
    case A64_BR: case A64_BLR: return PINGUIN_ADDED_INDIRECT;
    case A64_RET: return PINGUIN_ADDED_RETURN;
    case A64_SVC: return PINGUIN_ADDED_SYSCALL;
    default: return PINGUIN_ADDED_OTHER;
    }
}

// Whether the block entered at entry checks its guest code: its prologue then starts with a branch to the check.
static inline bool checks(uint64_t entry) { return (*(const uint32_t *)rw_of(entry) & 0xfc000000u) == 0x14000000u; }

// The check of a block from a page left writable (core/codewatch.c), placed in the cold slab:
//   - checked_entry (direct chains where x16/x17 are live): spills x16/x17, then falls into from_entry.
//   - from_entry (entry[0] jumps here; x16 is already ctx): guards against retirement, compares all guest words without
//     touching flags, then reloads x16/x17 and jumps to hot body (or exits with PINGUIN_EXIT_STALE if changed).
static void emit_self_check(emitter *e, const uint32_t *words, uint32_t insns) {
    e->checked_entry = here(e);
    emit_spill16(e);
    uint64_t from_entry = here(e);
    e->guard = here(e);
    put(e, 0xd503201fu);  // nop: the guard (patched to b self_stub_saved on retire)
    put(e, str_x_imm(15, 16, CTX_TMP_C));
    emit_mov(e, 17, e->guest_pc);
    uint32_t loads[MAX_BLOCK_INSNS / 2 + 1], fails[MAX_BLOCK_INSNS / 2 + 1];
    unsigned chunks = 0;
    for (uint32_t k = 0; k < insns; k += 2, chunks++) {
        bool pair = k + 1 < insns;
        put(e, pair ? ldr_x_imm(15, 17, k * 4) : 0xb9400000u | (k << 10) | (17 << 5) | 15);  // ldr x15/w15, [x17, #4k]
        loads[chunks] = e->n;
        put(e, pair ? 0x58000010u : 0x18000010u);  // ldr x16/w16, literal (patched below)
        put(e, pair ? 0xca1001efu : 0x4a1001efu);  // eor x15, x15, x16
        fails[chunks] = e->n;
        put(e, pair ? 0xb500000fu : 0x3500000fu);  // cbnz x15, changed (patched below)
    }
    uint64_t body = e->hot_rx + PROLOGUE_WORDS * 4;
    for (int changed = 0; changed < 2; changed++) {
        uint32_t at = e->n;
        emit_ctx(e, 17);
        put(e, ldr_x_imm(15, 17, CTX_TMP_C));
        put(e, ldr_x_imm(16, 17, CTX_X16));  // one load per register, as in the prologue
        put(e, ldr_x_imm(17, 17, CTX_X16 + 8));
        if (!changed) { put(e, b_to(here(e), body)); continue; }
        stub_ref(e, PINGUIN_EXIT_STALE, e->guest_pc);
        uint32_t *cold = (uint32_t *)rw_of(e->cold_rx);
        for (unsigned c = 0; c < chunks; c++) cold[fails[c]] |= ((at - fails[c]) & 0x7ffff) << 5;
    }
    if (e->n & 1) put(e, 0xd503201fu);  // the 8-byte literals 8-byte aligned
    uint32_t pool = e->n, *cold = (uint32_t *)rw_of(e->cold_rx);
    for (uint32_t k = 0; k < insns; k++) cold[e->n++] = words[k];  // data: not through put()
    for (unsigned c = 0; c < chunks; c++) cold[loads[c]] |= ((pool + 2 * c - loads[c]) & 0x7ffff) << 5;
    ((uint32_t *)rw_of(e->hot_rx))[0] = b_to(e->hot_rx, from_entry);
}

static void finish_block(emitter *e) {
    // Runs in cold buffer (switch_to_cold already called).
    // Stubs: spill x16/x17 into the context (x16 = context) ; adr x17, rec ; str x17, [x16, #exit_rec] ;
    // ldr x17, [x17] ; br x17 ; rec (REC_SIZE bytes, 8-byte aligned)
    for (unsigned k = 0; k < e->nstubs; k++) {
        uint64_t stub = here(e);
        bool has_site = e->stubs[k].site != UINT32_MAX;
        uint64_t site_base = e->stubs[k].cold ? e->cold_rx : e->hot_rx;
        uint64_t site_rx = has_site ? site_base + (uint64_t)e->stubs[k].site * 4 : 0;
        if (has_site) {
            uint32_t *site = (uint32_t *)rw_of(site_base) + e->stubs[k].site;
            *site = site_to(*site, site_rx, stub);
        } else {
            e->self_stub = stub;
        }
        emit_spill16(e);
        if (!has_site) e->self_stub_saved = here(e);
        if ((e->n + 4) & 1) put(e, 0xd503201fu);  // keep the record 8-byte aligned
        put(e, 0x10000091u);  // adr x17, rec (16 bytes ahead of this instruction)
        put(e, str_x_imm(17, 16, CTX_EXIT_REC));
        put(e, 0xf9400231u);  // ldr x17, [x17]
        put(e, 0xd61f0220u);  // br x17
        uint64_t *rec = (uint64_t *)rw_of(here(e));
        rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
        rec[1] = e->stubs[k].reason;
        rec[2] = e->stubs[k].pc;
        rec[3] = e->stubs[k].reason == PINGUIN_EXIT_LOOKUP ? site_rx : 0;
        rec[4] = e->guest_pc;
        e->n += REC_SIZE / 4;
        (void)stub;
    }
    if (e->nlookups) {
        if (e->n & 1) put(e, 0xd503201fu);
        uint64_t lit = here(e);
        *(uint64_t *)rw_of(lit) = (uint64_t)(uintptr_t)(predict_returns ? pinguin_lookup_ret : pinguin_lookup);
        *(uint64_t *)rw_of(lit + 8) = (uint64_t)(uintptr_t)pinguin_lookup_br;
        *(uint64_t *)rw_of(lit + 16) = ret_trampoline_rx();
        e->n += 6;
        for (unsigned k = 0; k < e->nlookups; k++) {
            uint64_t at = e->hot_rx + (uint64_t)e->lookup_literals[k] * 4;
            uint32_t *w = (uint32_t *)rw_of(e->hot_rx) + e->lookup_literals[k];
            if (e->lookup_kind[k] == LOOKUP_BR) {  // the site's b to its own lookup, here in the cold code
                *w = b_to(at, here(e));
                emit_site_lookup(e);
                continue;
            }
            int64_t off = (int64_t)(lit + (uint64_t)e->lookup_kind[k] * 8 - at);
            *w = 0x10000011u | (uint32_t)((off & 3) << 29) | (uint32_t)(((off >> 2) & 0x7ffff) << 5);
        }
    }
    if (e->has_blr_ic) {
        uint64_t miss_rx = here(e);
        uint64_t cbnz_rx = e->hot_rx + (uint64_t)e->blr_cbnz_at * 4;
        uint64_t b_rx = e->hot_rx + (uint64_t)e->blr_b_at * 4;
        int64_t cbnz_off = (int64_t)(miss_rx - cbnz_rx) >> 2;
        *((uint32_t *)rw_of(e->hot_rx) + e->blr_cbnz_at) = 0xb500001eu | (((uint32_t)cbnz_off & 0x7ffffu) << 5);
        *((uint32_t *)rw_of(e->hot_rx) + e->blr_b_at) = b_to(b_rx, miss_rx);
        emit_spill16(e);
        if (e->blr_rn == 16) put(e, ldr_x_imm(17, 16, CTX_X16));
        else if (e->blr_rn == 17) put(e, ldr_x_imm(17, 16, CTX_X16 + 8));
        else put(e, 0xaa0003f1u | ((uint32_t)e->blr_rn << 16));  // mov x17, xRn
        emit_addr(e, 30, e->blr_ret_pc);
        put(e, str_x_imm(17, 16, CTX_PC));
        uint64_t guard_rx = here(e);
        uint32_t guard_at = e->n;
        put(e, 0x14000000u);  // b bind_stub (patched to nop once bound)
        emit_site_lookup(e);  // the polymorphic misses, once bound
        if (e->n & 1) put(e, 0xd503201fu);  // keep the 8-byte record aligned after 4 exit words
        uint64_t bind_stub_rx = here(e);
        *((uint32_t *)rw_of(e->cold_rx) + guard_at) = b_to(guard_rx, bind_stub_rx);
        put(e, 0x10000091u);  // adr x17, rec (16 bytes ahead)
        put(e, str_x_imm(17, 16, CTX_EXIT_REC));
        put(e, 0xf9400231u);  // ldr x17, [x17]
        put(e, 0xd61f0220u);  // br x17
        uint64_t rec_rx = here(e);
        uint64_t *rec = (uint64_t *)rw_of(rec_rx);
        rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
        rec[1] = PINGUIN_EXIT_LOOKUP;
        rec[2] = ~0ull;       // ctx->pc already holds x17; marks this record as a BLR IC bind
        rec[3] = b_rx;
        rec[4] = e->guest_pc;
        rec[5] = 1ull;        // .Lcold_ic_pc: unbound sentinel (odd address)
        rec[6] = guard_rx;
        e->n += (REC_SIZE + 16) / 4;
        uint64_t ldr_rx = e->hot_rx + (uint64_t)e->blr_ldr_at * 4;
        int64_t ldr_off = (int64_t)(rec_rx + REC_SIZE - ldr_rx) >> 2;
        *((uint32_t *)rw_of(e->hot_rx) + e->blr_ldr_at) = 0x5800001eu | (((uint32_t)ldr_off & 0x7ffffu) << 5);
    }
}

static bool block_ending_kind(a64_insn i) {
    switch (i.kind) {
    case A64_B: case A64_BL: case A64_BR: case A64_BLR: case A64_RET:
    case A64_SVC: case A64_MRS_ID: case A64_IC_IVAU: case A64_UNDEFINED:
        return true;
    case A64_BCOND:
        return i.cond >= 14;
    case A64_CBZ: case A64_TBZ:
        return !pinguin_x18_raw && i.rt == 18;
    default:
        return false;
    }
}

static bool is_mem_insn(uint32_t w) { return (w & 0x0a000000u) == 0x08000000u; }

static void translate_insn(emitter *e, uint64_t pc, uint32_t w, uint32_t dead_after, bool *end) {
    a64_insn i = a64_decode(w);
    uint32_t mask = a64_gpr_mask(w);
    bool x18 = !pinguin_x18_raw && (mask & (1u << 18));
    switch (i.kind) {
    case A64_COPY: {
        if (!x18) { put(e, w); break; }
        uint32_t r = 0, wr = 0;
        bool known_rw = a64_reads_writes(w, &r, &wr);
        bool x18_r = !known_rw || (r & (1u << 18)) != 0;
        bool x18_w = !known_rw || (wr & (1u << 18)) != 0;
        if (!is_mem_insn(w) && known_rw) {
            // Non-memory instructions never fault: dead registers can be used directly without emit_free or spills.
            uint32_t free_regs = dead_after & ~(r | wr | (1u << 18) | (1u << 31));
            if (!x18_w && (wr & ~r)) {
                unsigned d = (unsigned)__builtin_ctz(wr & ~r);
                uint32_t rewritten = w;
                a64_uses_x18(w, &rewritten, d);
                pinguin_stats.x18_insns++;
                emit_ctx(e, d);
                put(e, ldr_x_imm(d, d, CTX_X18));
                put(e, rewritten);
                break;
            }
            if ((w & 0xffe0ffffu) == 0xaa0003f2u && free_regs) {  // mov x18, xRm (64-bit)
                unsigned rm = (w >> 16) & 31;
                if (rm != 18) {
                    unsigned c = (unsigned)__builtin_ctz(free_regs);
                    pinguin_stats.x18_insns++;
                    emit_ctx(e, c);
                    put(e, str_x_imm(rm, c, CTX_X18));
                    break;
                }
            }
            if (__builtin_popcount(free_regs) >= 2) {
                unsigned c = (unsigned)__builtin_ctz(free_regs);
                unsigned s = (unsigned)__builtin_ctz(free_regs & ~(1u << c));
                uint32_t rewritten = w;
                a64_uses_x18(w, &rewritten, s);
                pinguin_stats.x18_insns++;
                emit_ctx(e, c);
                if (x18_r) put(e, ldr_x_imm(s, c, CTX_X18));
                put(e, rewritten);
                if (x18_w) put(e, str_x_imm(s, c, CTX_X18));
                break;
            }
        }
        unsigned s = pick(mask, 99), c = pick(mask | (1u << s), 99);
        uint32_t rewritten = w;
        a64_uses_x18(w, &rewritten, s);
        x18_begin(e, s, c);
        put(e, rewritten);
        x18_end(e, s, c, x18_w);
        break;
    }
    case A64_ADR:
    case A64_ADRP: {
        uint64_t value = i.kind == A64_ADR ? pc + (uint64_t)i.imm : (pc & ~0xfffull) + (uint64_t)i.imm;
        if (i.rd == 31) break;  // to the zero register: nothing
        if (i.rd == 18 && !pinguin_x18_raw) {
            uint32_t free_regs = dead_after & ~(1u << 18);
            if (__builtin_popcount(free_regs) >= 2) {
                unsigned c = (unsigned)__builtin_ctz(free_regs);
                unsigned s = (unsigned)__builtin_ctz(free_regs & ~(1u << c));
                pinguin_stats.x18_insns++;
                emit_ctx(e, c);
                emit_addr(e, s, value);
                put(e, str_x_imm(s, c, CTX_X18));
            } else {
                unsigned s = 9, c = 10;
                x18_begin(e, s, c);
                emit_addr(e, s, value);
                x18_end(e, s, c, true);
            }
        } else {
            emit_addr(e, i.rd, value);
        }
        break;
    }
    case A64_LDR_LIT: {
        uint64_t addr = pc + (uint64_t)i.imm;
        if (i.prefetch) break;
        if (i.is_simd) {
            unsigned c = 9, b = 10;
            emit_free(e, c, b, CTX_TMP_C);
            emit_addr(e, c, addr);
            uint32_t op = i.size == 4 ? 0xbd400000u : i.size == 8 ? 0xfd400000u : 0x3dc00000u;
            put(e, op | (c << 5) | i.rt);
            emit_ctx(e, c);
            put(e, ldr_x_imm(c, c, CTX_TMP_C));
            break;
        }
        uint32_t op = i.signed_load ? 0xb9800000u : i.size == 4 ? 0xb9400000u : 0xf9400000u;
        unsigned size = i.signed_load ? 4 : i.size;
        if (i.rt == 31) {
            // To the zero register: only the access is left, and it must not use sp as its base (31 there).
            unsigned c = 9, b = 10;
            emit_free(e, c, b, CTX_TMP_C);
            emit_addr(e, c, addr);
            put(e, op | (c << 5) | 31);
            emit_ctx(e, c);
            put(e, ldr_x_imm(c, c, CTX_TMP_C));
        } else if (i.rt == 18 && !pinguin_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            emit_literal_load(e, op, s, addr, size);
            x18_end(e, s, c, true);
        } else {
            emit_literal_load(e, op, i.rt, addr, size);
        }
        break;
    }
    case A64_MRS_TPIDR:
        if (i.rd == 31) break;
        if (i.rd == 18 && !pinguin_x18_raw) {
            uint32_t free_regs = dead_after & ~(1u << 18);
            if (__builtin_popcount(free_regs) >= 2) {
                unsigned c = (unsigned)__builtin_ctz(free_regs);
                unsigned s = (unsigned)__builtin_ctz(free_regs & ~(1u << c));
                pinguin_stats.x18_insns++;
                emit_ctx(e, c);
                put(e, ldr_x_imm(s, c, CTX_TPIDR));
                put(e, str_x_imm(s, c, CTX_X18));
            } else {
                unsigned s = 9, c = 10;
                x18_begin(e, s, c);
                put(e, ldr_x_imm(s, c, CTX_TPIDR));
                x18_end(e, s, c, true);
            }
        } else {
            emit_ctx(e, i.rd);
            put(e, ldr_x_imm(i.rd, i.rd, CTX_TPIDR));
        }
        break;
    case A64_MSR_TPIDR:
        if (i.rt == 18 && !pinguin_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            put(e, str_x_imm(s, c, CTX_TPIDR));
            x18_end(e, s, c, false);
        } else {
            uint32_t free_regs = dead_after & ~((i.rt == 31 ? 0u : (1u << i.rt)) | (1u << 18));
            if (free_regs) {
                unsigned c = (unsigned)__builtin_ctz(free_regs);
                emit_ctx(e, c);
                put(e, str_x_imm(i.rt, c, CTX_TPIDR));
            } else {
                unsigned c = i.rt == 31 ? 9 : pick(1u << i.rt, 99);
                unsigned b = i.rt == 31 ? 10 : i.rt;
                emit_free(e, c, b, CTX_TMP_C);
                put(e, str_x_imm(i.rt, c, CTX_TPIDR));  // rt 31 stores xzr
                put(e, ldr_x_imm(c, c, CTX_TMP_C));
            }
        }
        break;
    case A64_B:
        stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        *end = true;
        break;
    case A64_BL:
        emit_call(e, pc + 4);
        emit_addr(e, 30, pc + 4);
        stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        *end = true;
        break;
    // A conditional branch leaves the block where the guest takes it, and the block goes on with the instruction after
    // it: code that falls through runs on in line instead of jumping to another block. b.cond and cbz/cbnz go to their
    // exit themselves (and once chained, to their target when it is within 1 MiB); tbz/tbnz, which reach 32 KiB,
    // skip over a b when the guest does not branch.
    case A64_BCOND:
        if (i.cond >= 14) {  // always
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm);
            *end = true;
        } else {
            stub_site(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm, 0x54000000u | i.cond);
            e->side_exits++;
        }
        break;
    case A64_CBZ:
    case A64_TBZ: {
        uint32_t keep = i.kind == A64_CBZ ? 0xff00001fu : 0xfff8001fu;
        if (i.rt == 18 && !pinguin_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            // Taken path starts 4 words ahead: past the 2-word restore (read-only x18) and the fall-through branch.
            put(e, ((w & keep) & ~0x1fu) | s | (4u << 5));
            x18_end(e, s, c, false);
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + 4);
            x18_end(e, s, c, false);
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm);
            *end = true;
        } else if (i.kind == A64_CBZ) {
            stub_site(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm, w & keep);
            e->side_exits++;
        } else {
            put(e, ((w & keep) ^ (1u << 24)) | (2u << 5));  // the opposite test, over the exit
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + (uint64_t)i.imm);
            e->side_exits++;
        }
        break;
    }
    case A64_BR:
    case A64_BLR:
    case A64_RET:
        emit_indirect(e, &i, pc);
        *end = true;
        break;
    case A64_SVC:
        // A host call stub: `mov x8, #0x4d44` (PINGUIN_SYS_HOSTCALL) just before, in this block.
        if (w == 0xd4000001u && pc > e->guest_pc && *(const uint32_t *)(uintptr_t)(pc - 4) == 0xd289a888u)
            emit_fast_hostcall(e, pc);
        else
            stub_ref(e, PINGUIN_EXIT_SYSCALL, pc + 4);
        *end = true;
        break;
    case A64_MRS_ID:
        stub_ref(e, PINGUIN_EXIT_SYSREG, pc);
        *end = true;
        break;
    case A64_IC_IVAU:
        stub_ref(e, PINGUIN_EXIT_ICACHE, pc);
        *end = true;
        break;
    case A64_UNDEFINED:
        stub_ref(e, PINGUIN_EXIT_UNDEFINED, pc);
        *end = true;
        break;
    }
}

// The instructions last translated at each guest pc (a collision only loses a count), to tell how much translating is
// done again for code that did not change.
static struct { uint64_t pc, words; } last_seen[1 << 18];

static uint64_t translate_locked(uint64_t guest_pc) {
    uint64_t found = map_find(guest_pc);
    if (found) {
        // A lookup miss for a block already translated: its slot was taken by another block. Taking it back keeps
        // the hot one of the two in the table; before, the loser of a collision left translated code on every call.
        fill_block_slot(guest_pc, found);
        return found;
    }
    uint64_t began = now_ns();
    ensure_slab_locked();
    emitter block, *e = &block;  // only the counters need clearing; the arrays are written before they are read
    e->hot_rx = hot_rx_now();
    e->cold_rx = cold_rx_now();
    e->start_rx = e->hot_rx;
    e->n = 0;
    e->hot_words = 0;
    e->in_cold = false;
    e->nstubs = 0;
    e->nlookups = 0;
    e->landing_pc = 0;
    e->self_stub = e->self_stub_saved = 0;
    e->checked_entry = 0;
    e->checked = false;
    e->guard = 0;
    e->side_exits = 0;
    e->has_blr_ic = false;
    e->guest_pc = guest_pc;
    emit_prologue(e);
    // The word retiring or kicking a block replaces with a branch to its exit (see retire_locked / kick_pc). Never a
    // guest instruction: a block already running, which retired itself by writing into its own page, still finishes
    // the write.
    put(e, 0xd503201fu);  // nop
    e->stubs[e->nstubs++] = (typeof(e->stubs[0])){UINT32_MAX, PINGUIN_EXIT_LOOKUP, guest_pc, false};
    uint64_t pc = guest_pc, page_size = pinguin_host_page_size(), protected_page = 1;
    uint32_t insns = 0, guest_words[MAX_BLOCK_INSNS];
    uint32_t insn_r[MAX_BLOCK_INSNS], insn_w[MAX_BLOCK_INSNS], dead_after[MAX_BLOCK_INSNS];
    uint64_t words = 0;
    bool hit_end = false;
    // Pass 1: watch pages before reading guest words, decode block length, and collect per-instruction read/write sets.
    while (insns < MAX_BLOCK_INSNS) {
        if ((pc & ~(page_size - 1)) != protected_page) {
            protected_page = pc & ~(page_size - 1);
            if (pinguin_on_translated_page && pinguin_on_translated_page(protected_page)) e->checked = true;
        }
        uint32_t w = *(const uint32_t *)(uintptr_t)pc;
        guest_words[insns] = w;
        words = words * 0x100000001b3u ^ w;
        reads_writes(w, &insn_r[insns], &insn_w[insns]);
        insns++;
        pc += 4;
        if (block_ending_kind(a64_decode(w))) { hit_end = true; break; }
    }
    // Backward liveness: registers guaranteed overwritten before read before any exit/branch.
    uint32_t dead = 0;
    if (hit_end && insns > 0) {
        a64_insn last = a64_decode(guest_words[insns - 1]);
        if (last.kind == A64_RET && last.rn == 30 && !last.auth) dead = (1u << 16) | (1u << 17);
    }
    for (uint32_t k = insns; k-- > 0;) {
        a64_insn d = a64_decode(guest_words[k]);
        if (d.kind == A64_BCOND || d.kind == A64_CBZ || d.kind == A64_TBZ || d.kind == A64_SVC ||
            d.kind == A64_BL || d.kind == A64_BLR || d.kind == A64_BR || d.kind == A64_B)
            dead = 0;
        dead_after[k] = dead;
        dead = (dead | insn_w[k]) & ~insn_r[k];
    }
    // Pass 2: emit hot body.
    uint8_t counts[MAX_BLOCK_INSNS * 2];  // then each instruction's kind (pinguin_added_kind)
    bool end = false;
    for (uint32_t k = 0; k < insns; k++) {
        uint32_t before = e->n, w = guest_words[k];
        translate_insn(e, guest_pc + (uint64_t)k * 4, w, dead_after[k], &end);
        counts[MAX_BLOCK_INSNS + k] = insn_kind(w);
        counts[k] = (uint8_t)(e->n - before);
    }
    if (!end) stub_ref(e, PINGUIN_EXIT_LOOKUP, pc);
    // Switch to cold portion of the same 1 MiB slab for self-checks, exit stubs, records and lookup literals.
    switch_to_cold(e);
    if (e->checked) {
        emit_self_check(e, guest_words, insns);
        pinguin_stats.checked_blocks++;
    }
    finish_block(e);
    uint8_t *table = alloc_counts(2 * insns);
    if (table) {
        memcpy(table, counts, insns);
        memcpy(table + insns, counts + MAX_BLOCK_INSNS, insns);
    }
    uint64_t entry = e->hot_rx, self_stub = e->self_stub, guard = e->guard;
    uint32_t guard_word = guard ? b_to(guard, e->self_stub_saved) : 0;
    size_t hot_bytes = ((size_t)e->hot_words * 4 + 15) & ~(size_t)15;
    size_t cold_bytes = ((size_t)e->n * 4 + 15) & ~(size_t)15;
    hot_used += hot_bytes;
    cold_used += cold_bytes;
    pinguin_host_jit_flush((void *)(uintptr_t)e->hot_rx, (size_t)e->hot_words * 4);
    if (e->n) pinguin_host_jit_flush((void *)(uintptr_t)e->cold_rx, (size_t)e->n * 4);
    size_t len = atomic_load_explicit(&block_order_len, memory_order_relaxed);
    // Both callers check needs_reset_locked before emitting a block.
    block_order[len] = (struct block_record){entry, guest_pc, self_stub, e->checked_entry, table, insns, e->hot_words, words};
    atomic_store_explicit(&block_order_len, len + 1, memory_order_release);
    if (e->landing_pc) {
        uint64_t landing = e->hot_rx + (uint64_t)e->landing_at * 4;
        landing_put(e->landing_pc, landing);
        uint64_t target_entry = map_find(e->landing_pc);
        if (!target_entry || !checks(target_entry)) fill_ret_slot(e->landing_pc, landing);
    }
    map_insert((uint32_t)len + 1);
    pinguin_stats.blocks_translated++;
    // A retired block of the same pc jumps here from now on (unless this block checks its code).
    struct forward *f = forward_of(guest_pc);
    if (f->pc == guest_pc) {
        uint64_t body = entry + PROLOGUE_WORDS * 4;
        int64_t off = (int64_t)(body - f->body);
        if (!checks(entry) && off > -branch_range && off < branch_range) {
            __atomic_store_n((uint32_t *)rw_of(f->body), b_to(f->body, body), __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)f->body, 4);
            pinguin_stats.forwards++;
        }
        f->pc = 0;
    }
    size_t seen = (guest_pc >> 2) & ((1 << 18) - 1);
    if (last_seen[seen].pc == guest_pc && last_seen[seen].words == words) pinguin_stats.remade++;
    last_seen[seen].pc = guest_pc;
    last_seen[seen].words = words;
    uint64_t watching = now_ns();
    uint64_t page_mask = ~(uint64_t)(pinguin_host_page_size() - 1);
    for (uint64_t page = guest_pc & page_mask; page <= ((pc - 4) & page_mask); page += pinguin_host_page_size()) {
        struct page_block *b = malloc(sizeof(*b));
        if (b) {
            *b = (struct page_block){page, guest_pc, pc, entry, self_stub, guard, guard_word, page_index[page_bucket(page)]};
            page_index[page_bucket(page)] = b;
            code_regions[region_of(page) / 64] |= 1ull << (region_of(page) % 64);
        }
        if (pinguin_on_translated_page) pinguin_on_translated_page(page);
    }
    uint64_t done = now_ns();
    atomic_fetch_add(&pinguin_stats.watch_ns, done - watching);
    atomic_fetch_add(&pinguin_stats.emit_ns, done - began);
    return entry;
}

void *pinguin_translate(uint64_t guest_pc) {
    uint64_t started = now_ns();
    pthread_mutex_lock(&cache_lock);
    atomic_fetch_add(&pinguin_stats.lock_wait_ns, now_ns() - started);
    while (needs_reset_locked()) {
        if (!has_slab_room_locked()) pinguin_stats.resets_space++;
        else pinguin_stats.resets_map++;
        pthread_mutex_unlock(&cache_lock);
        safepoint_reset();
        pthread_mutex_lock(&cache_lock);
    }
    uint64_t entry = translate_locked(guest_pc);
    pthread_mutex_unlock(&cache_lock);
    atomic_fetch_add(&pinguin_stats.translate_ns, now_ns() - started);
    return (void *)(uintptr_t)entry;
}

static size_t block_index(uint64_t host_pc, size_t len);

static uint64_t checked_entry_for(uint64_t entry) {
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return entry;
    const struct block_record *b = &block_order[block_index(entry, len)];
    return (b->rx == entry && b->checked_entry) ? b->checked_entry : entry;
}

bool pinguin_chain(uint64_t rec_rx, uint64_t guest_target, uint64_t gen) {
    bool native_target = pinguin_jit_native(guest_target);
    // The dispatcher left translated code before chaining. Protect the
    // record lookup against reset, then check readability outside both
    // the barrier and cache lock (process VM lock precedes cache_lock).
    if (!native_target) {
        if (guest_target & 3) return false;
        atomic_fetch_add(&pinguin_in_guest, 1);
        bool found = !atomic_load(&pinguin_barrier) && map_find(guest_target);
        atomic_fetch_sub(&pinguin_in_guest, 1);
        if (!found && pinguin_code_readable && !pinguin_code_readable(guest_target)) return false;
    }
    uint64_t started = now_ns();
    pthread_mutex_lock(&cache_lock);
    atomic_fetch_add(&pinguin_stats.lock_wait_ns, now_ns() - started);
    // The record belongs to the generation the thread ran in; after a reset its memory holds other code.
    if (gen != generation || needs_reset_locked()) { pthread_mutex_unlock(&cache_lock); return false; }
    const uint64_t *rec = (const uint64_t *)(uintptr_t)rec_rx;
    uint64_t site = rec[3];
    if (rec[2] == ~0ull && site) {
        // BLR inline-cache bind record: disarm the one-shot bind guard so future polymorphic misses go straight to
        // the site's own lookup, and bind the hot direct branch when the target is a reachable translated block.
        uint64_t ic_pc_rx = rec_rx + REC_SIZE, guard_rx = rec[6];
        if (*(const uint64_t *)rw_of(ic_pc_rx) == 1ull && *(const uint32_t *)rw_of(guard_rx) != 0xd503201fu) {
            __atomic_store_n((uint32_t *)rw_of(guard_rx), 0xd503201fu, __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)guard_rx, 4);
            if (!native_target) {
                uint64_t entry = translate_locked(guest_target);
                uint64_t body = checks(entry) ? checked_entry_for(entry) : entry + PROLOGUE_WORDS * 4;
                if (site_reaches(0x14000000u, site, body)) {
                    __atomic_store_n((uint32_t *)rw_of(site), b_to(site, body), __ATOMIC_RELEASE);
                    pinguin_host_jit_flush((void *)(uintptr_t)site, 4);
                    __atomic_store_n((uint64_t *)rw_of(ic_pc_rx), guest_target, __ATOMIC_RELEASE);
                    pinguin_stats.chains++;
                }
            }
        }
        pthread_mutex_unlock(&cache_lock);
        return true;
    }
    if (native_target) { pthread_mutex_unlock(&cache_lock); return false; }
    uint64_t entry = translate_locked(guest_target);
    bool ok = false;
    if (site) {
        // Both forward and backward direct branches chain straight to body (kicker arms body when an exit is requested).
        // Checked blocks enter through their cold checked_entry (which spills x16/x17 and verifies guest code).
        uint64_t body = checks(entry) ? checked_entry_for(entry) : entry + PROLOGUE_WORDS * 4;
        uint32_t word = *(const uint32_t *)rw_of(site);
        if (conditional_site(word) && !site_reaches(word, site, body)) {
            // A side exit too far for its condition: its stub, reached from that site alone, takes the jump instead.
            site = site_target(word, site);
            word = 0x14000000u;
        }
        if (site_reaches(word, site, body)) {
            __atomic_store_n((uint32_t *)rw_of(site), site_to(word, site, body), __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)site, 4);
        } else {
            // Too far for B. The cold exit stub (already spilling x16/x17, leaving x16 = context) jumps to rec[0].
            __atomic_store_n((uint64_t *)rw_of(rec_rx), entry, __ATOMIC_RELEASE);
            pinguin_stats.far_chains++;
        }
        pinguin_stats.chains++;
        ok = true;
    }
    pthread_mutex_unlock(&cache_lock);
    return ok;
}

static void retire_locked(uint64_t guest_pc, uint64_t entry, uint64_t self_stub, uint64_t guard, uint32_t guard_word) {
    if (guard) {
        __atomic_store_n((uint32_t *)rw_of(guard), guard_word, __ATOMIC_RELEASE);
        pinguin_host_jit_flush((void *)(uintptr_t)guard, 4);
    }
    // Chained jumps enter at the body: send them to the block's own exit so they retranslate, until the pc has a new
    // translation, which the body then jumps to (translate_locked).
    uint64_t body = entry + PROLOGUE_WORDS * 4;
    __atomic_store_n((uint32_t *)rw_of(body), b_to(body, self_stub), __ATOMIC_RELEASE);
    pinguin_host_jit_flush((void *)(uintptr_t)body, 4);
    *forward_of(guest_pc) = (struct forward){guest_pc, body};
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = map_home(guest_pc);; i = (i + 1) & mask) {
        uint32_t at = atomic_load_explicit(&block_map[i], memory_order_relaxed);
        if (!at) break;
        if (at != TOMBSTONE && block_order[at - 1].rx == entry) {
            atomic_store_explicit(&block_map[i], TOMBSTONE, memory_order_release);
            block_count--;
            tombstones++;
            break;
        }
    }
    uint64_t landing = landing_for(guest_pc);
    if (landing) __atomic_store_n(&landing_slot(guest_pc)->guest_pc, 0, __ATOMIC_RELEASE);
    struct pinguin_lookup_entry *slot = lookup_slot(guest_pc);
    uint64_t in_slot = __atomic_load_n(&slot->entry, __ATOMIC_ACQUIRE);
    if (in_slot == entry || (landing && in_slot == landing)) __atomic_store_n(&slot->guest_pc, 0, __ATOMIC_RELEASE);
    struct pinguin_lookup_entry *rslot = ret_slot(guest_pc);
    uint64_t in_rslot = __atomic_load_n(&rslot->entry, __ATOMIC_ACQUIRE);
    if (in_rslot == body || (landing && in_rslot == landing)) __atomic_store_n(&rslot->guest_pc, 0, __ATOMIC_RELEASE);
}

static void invalidate_page_locked(uint64_t page) {
    uint64_t retired = 0;
    for (struct page_block **at = &page_index[page_bucket(page)]; *at;) {
        struct page_block *b = *at;
        if (b->page != page) { at = &b->next; continue; }
        *at = b->next;
        if (map_find(b->guest_pc) == b->entry) {
            retire_locked(b->guest_pc, b->entry, b->self_stub, b->guard, b->guard_word);
            retired++;
        }
        free(b);
    }
    if (retired) { pinguin_stats.pages_invalidated++; pinguin_stats.blocks_invalidated += retired; }
}

void pinguin_cache_invalidate_page(uint64_t page) {
    pthread_mutex_lock(&cache_lock);
    invalidate_page_locked(page);
    pthread_mutex_unlock(&cache_lock);
}

uint64_t pinguin_cache_invalidate_range(uint64_t lo, uint64_t hi) {
    uint64_t page_size = pinguin_host_page_size(), retired = 0;
    pthread_mutex_lock(&cache_lock);
    for (uint64_t page = lo & ~(page_size - 1); page < hi; page += page_size) {
        if (!region_has_code(page)) {
            uint64_t next = ((page >> REGION_SHIFT) + 1) << REGION_SHIFT;
            if (next <= page) break;
            page = next - page_size;  // the loop steps on to the next region
            continue;
        }
        for (struct page_block **at = &page_index[page_bucket(page)]; *at;) {
            struct page_block *b = *at;
            if (b->page != page || b->end <= lo || b->guest_pc >= hi) { at = &b->next; continue; }
            *at = b->next;
            if (map_find(b->guest_pc) == b->entry) {
                retire_locked(b->guest_pc, b->entry, b->self_stub, b->guard, b->guard_word);
                retired++;
            }
            free(b);
        }
    }
    pinguin_stats.blocks_invalidated += retired;
    pthread_mutex_unlock(&cache_lock);
    return retired;
}

void pinguin_cache_invalidate_page_then(uint64_t page, void (*then)(void *), void *arg) {
    pthread_mutex_lock(&cache_lock);
    invalidate_page_locked(page);
    then(arg);
    pthread_mutex_unlock(&cache_lock);
}

void pinguin_cache_retire_stale(uint64_t guest_pc) {
    pthread_mutex_lock(&cache_lock);
    uint64_t entry = map_find(guest_pc), page = guest_pc & ~(uint64_t)(pinguin_host_page_size() - 1);
    for (struct page_block *b = entry ? page_index[page_bucket(page)] : NULL; b; b = b->next) {
        if (b->page == page && b->guest_pc == guest_pc && b->entry == entry) {
            retire_locked(guest_pc, entry, b->self_stub, b->guard, b->guard_word);
            pinguin_stats.blocks_invalidated++;
            break;
        }
    }
    pthread_mutex_unlock(&cache_lock);
}

bool pinguin_cache_kick_pc(uint64_t host_pc) {
    if (!pinguin_cache_contains(host_pc) || host_pc < ret_trampoline_rx() + TRAMP_BYTES) return false;
    pthread_mutex_lock(&cache_lock);
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) { pthread_mutex_unlock(&cache_lock); return false; }
    const struct block_record *block = &block_order[block_index(host_pc, len)];
    if (map_find(block->guest_pc) != block->rx) { pthread_mutex_unlock(&cache_lock); return false; }
    uint64_t body = block->rx + PROLOGUE_WORDS * 4;
    for (size_t i = 0; i < narmed_kicks; i++) {
        if (armed_kicks[i].body == body && armed_kicks[i].gen == generation) {
            pthread_mutex_unlock(&cache_lock);
            return true;
        }
    }
    if (*(const uint32_t *)rw_of(body) != 0xd503201fu || narmed_kicks >= MAX_ARMED_KICKS) {
        pthread_mutex_unlock(&cache_lock);
        return false;
    }
    armed_kicks[narmed_kicks] = (typeof(armed_kicks[0])){body, block->guest_pc, block->rx, generation};
    __atomic_store_n(&narmed_kicks, narmed_kicks + 1, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)rw_of(body), b_to(body, block->self_stub), __ATOMIC_RELEASE);
    pinguin_host_jit_flush((void *)(uintptr_t)body, 4);
    pthread_mutex_unlock(&cache_lock);
    return true;
}

void pinguin_cache_disarm_kicks(void) {
    if (!__atomic_load_n(&narmed_kicks, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&cache_lock);
    for (size_t i = 0; i < narmed_kicks; i++) {
        if (armed_kicks[i].gen == generation && map_find(armed_kicks[i].guest_pc) == armed_kicks[i].entry) {
            __atomic_store_n((uint32_t *)rw_of(armed_kicks[i].body), 0xd503201fu, __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)armed_kicks[i].body, 4);
        }
    }
    __atomic_store_n(&narmed_kicks, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&cache_lock);
}

bool pinguin_cache_contains(uint64_t host_pc) {
    uint64_t base = (uint64_t)(uintptr_t)jit.rx;
    return host_pc >= base && host_pc < base + jit.size;
}

static size_t block_index(uint64_t host_pc, size_t len) {
    // Called from the fault handler: no lock, a concurrent append only adds later blocks.
    size_t lo = 0, hi = len;
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (block_order[mid].rx <= host_pc) lo = mid; else hi = mid;
    }
    return lo;
}

// The guest instruction whose translation holds host_pc, for a fault's signal: programs read and resume at that pc.
uint64_t pinguin_cache_guest_pc(uint64_t host_pc) {
    if (host_pc < ret_trampoline_rx() + TRAMP_BYTES) return 0;
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return 0;
    const struct block_record *block = &block_order[block_index(host_pc, len)];
    if (host_pc < block->rx || host_pc >= block->rx + (uint64_t)block->hot_words * 4 || !block->counts)
        return block->guest_pc;
    uint64_t word = (host_pc - block->rx) / 4, at = PROLOGUE_WORDS + 1;  // the prologue and the retiring word
    for (uint32_t i = 0; i < block->insns; i++) {
        at += block->counts[i];
        if (word < at) return block->guest_pc + (uint64_t)i * 4;
    }
    return block->guest_pc;
}

const char *const pinguin_added_kind_name[PINGUIN_ADDED_KINDS] = {
    "copied", "check entries", "prologues", "exit stubs", "returns", "indirect jumps", "calls", "branches", "x18",
    "addresses", "tpidr", "syscalls", "other exits"};

enum pinguin_added_kind pinguin_cache_added_where(uint64_t host_pc, unsigned *share) {
    *share = 0;
    if (host_pc < ret_trampoline_rx() + TRAMP_BYTES) {
        *share = 1000;
        return PINGUIN_ADDED_RETURN;
    }
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return PINGUIN_ADDED_NONE;
    size_t index = block_index(host_pc, len);
    const struct block_record *block = &block_order[index];
    *share = 1000;
    if (host_pc < block->rx || host_pc >= block->rx + (uint64_t)block->hot_words * 4 || !block->counts)
        return PINGUIN_ADDED_STUBS;
    uint64_t word = (host_pc - block->rx) / 4, at = PROLOGUE_WORDS + 1;  // the prologue and the retiring word
    if (word < at) return PINGUIN_ADDED_PROLOGUE;
    for (uint32_t i = 0; i < block->insns; i++) {
        uint64_t n = block->counts[i];
        if (word < at + n) {
            *share = n ? (unsigned)((n - 1) * 1000 / n) : 0;
            return (enum pinguin_added_kind)block->counts[block->insns + i];
        }
        at += n;
    }
    return PINGUIN_ADDED_STUBS;
}

unsigned pinguin_cache_added_share(uint64_t host_pc) {
    unsigned share;
    pinguin_cache_added_where(host_pc, &share);
    return share;
}

// An instruction that uses guest x18 runs with two registers borrowed (x18_begin): one holds x18, one the context. A
// SIMD load of a literal borrows one. A guest access that faults there (Java faults on purpose all the time, FEX on
// every write to x86 code it has translated) would leave those values as the guest's, so its code went on with two
// wrong registers. Which were borrowed shows in the instructions before the faulting one.
void pinguin_cache_restore_borrowed(const void *context, uint64_t host_pc, uint64_t *x, uint64_t *sp) {
    const pinguin_ctx *ctx = context;
    if (!pinguin_cache_contains(host_pc)) return;
    const uint32_t *at = (const uint32_t *)(uintptr_t)host_pc;
    const uint32_t *first = (const uint32_t *)(uintptr_t)pinguin_cache_block_entry(host_pc);
    if (!first || at < first + 3) return;
    const uint32_t load_x18 = 0xf9400000u | (CTX_X18 / 8) << 10, load_tmp_c = 0xf9400000u | (CTX_TMP_C / 8) << 10;
    const uint32_t store_tmp_c = 0xf9000000u | (CTX_TMP_C / 8) << 10;
    // emit_free's own store below the guest's sp, should that be what faulted: A is then sp, and sp holds A.
    unsigned b = at[0] & 31, a = (at[0] >> 5) & 31;
    if ((at[0] & 0xfffffc00u) == 0xf81f8000u && at[-3] == (0x8b2063ffu | a << 16) && at[1] == (0x910003e0u | b) &&
        at[2] == (0x9100001fu | a << 5)) {
        uint64_t guest_sp = x[a];
        x[a] = *sp;
        *sp = guest_sp;
        return;
    }
    for (int k = 1; k <= 8 && at - k > first; k++) {
        uint32_t word = at[-k];
        unsigned rt = word & 31, rn = (word >> 5) & 31;
        if ((word & ~0x3ffu) == load_tmp_c && rt == rn) return;  // the end of an earlier one
        if ((word & ~0x3ffu) == load_x18 && at[-k - 1] == str_x_imm(rt, rn, CTX_TMP_S)) {
            x[rt] = ctx->tmp_s;
            x[rn] = ctx->tmp_c;
            return;
        }
        if ((word & ~0x3ffu) == store_tmp_c && at[-k + 1] == (0x910003e0u | rt) &&
            at[-k + 2] == (0xf85f8000u | rt << 5 | rt)) {
            x[rn] = ctx->tmp_c;
            return;
        }
    }
}

// PINGUIN_NATIVE_VERIFY=1, for tests: a block about to run must still match the guest code it was made from. One that
// does not is a translation that should have been retired (a write the code watch missed): said with its place.
void pinguin_cache_verify(uint64_t guest_pc, uint64_t entry) {
    static _Atomic uint64_t stale;
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return;
    const struct block_record *block = &block_order[block_index(entry, len)];
    if (block->rx != entry || block->guest_pc != guest_pc || checks(entry)) return;  // a checking block sees for itself
    uint64_t words = 0;
    for (uint32_t i = 0; i < block->insns; i++) words = words * 0x100000001b3u ^ ((const uint32_t *)(uintptr_t)guest_pc)[i];
    if (words == block->words) return;
    // Retired since the lookup found it (a write came between): entering it only leads back out, which is harmless.
    if (map_find(guest_pc) != entry) return;
    uint64_t n = atomic_fetch_add(&stale, 1) + 1;
    if (n <= 20 || !(n & (n - 1)))
        fprintf(stderr, "PINGUIN stale translation %llu: guest pc 0x%llx, %u instructions, still in the cache\n",
                (unsigned long long)n, (unsigned long long)guest_pc, block->insns);
}

uint64_t pinguin_cache_block_entry(uint64_t host_pc) {
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    return len ? block_order[block_index(host_pc, len)].rx : 0;
}
