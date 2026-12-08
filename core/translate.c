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
// Guest return address -> its landing (landing_for).
enum { LANDING_BITS = 18 };
static struct pinguin_lookup_entry landings[1 << LANDING_BITS];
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
// is the cache's own record of how many words each instruction of the block took: the fault handler must not work
// them out again from guest code that may have changed since. The kind of each instruction's words (enum
// pinguin_added_kind, for the profiler) follows the counts. Reserved once and never moved, as the handler reads it
// without the lock.
static struct block_record { uint64_t rx, guest_pc; const uint8_t *counts; uint32_t insns; uint64_t words; } *block_order;
static _Atomic size_t block_order_len;
static size_t block_order_cap;

pinguin_page_note_fn pinguin_on_translated_page;

// A block is its check entry (CHECK_WORDS), its prologue (PROLOGUE_WORDS, the entry point), then the body. Guest
// x16/x17 travel between blocks and the dispatcher in the context, never on the guest stack: guest code may run with a
// misaligned sp (pixman's NEON functions do), and an access through a misaligned sp faults on real hardware. Every way
// into a prologue has the context in x16 (pinguin_enter, pinguin_lookup and its variants, a check entry, a far chain's exit stub),
// so the prologue is two loads, one per register: the spill before it stores x16 and x17 one at a time, and a load
// pair reading both would span two stores, which the store buffer cannot forward. It waits for both to reach the
// cache instead, on every return, indirect branch and check entry (40-47% of the time in translated code from files).
// MAP_BITS: the block map is reset when half full; Steam filled 2^20 slots about four times a session while the
// translation cache never filled, and each reset translates everything again.
enum { MAX_BLOCK_INSNS = 128, BLOCK_RESERVE = 64 * 1024, MAP_BITS = 21, CHECK_WORDS = 16, PROLOGUE_WORDS = 2 };

void (*pinguin_translate_emit_hook)(uint32_t word);

// How far a patched direct branch may reach (B: +-128 MiB). PINGUIN_NATIVE_BRANCH_RANGE lowers it so tests send
// chains the far way.
static int64_t branch_range = 1ll << 27;

static pinguin_jit_region jit;
static size_t jit_pool;  // FEX's code memory, after the cache in the same region
static size_t used;
static uint64_t generation;
static struct pinguin_lookup_entry *block_map;  // open addressing, guest pc -> entry
static size_t block_count, tombstones;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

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
#define TOMBSTONE 1ull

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
static inline uint64_t rx_now(void) { return (uint64_t)(uintptr_t)jit.rx + used; }

// Calls translated with a host bl over a landing, returns through pinguin_lookup_ret (emit_call). PINGUIN_NATIVE_PREDICT_RETURNS=0
// translates them as before: x30 set, a chained branch, and returns through pinguin_lookup's shared indirect branch.
static bool predict_returns = true;
// Guest addresses (adr, adrp, literals, return addresses) made with adrp from the translation's own pc when within its
// 4 GiB reach, else with a mov sequence. PINGUIN_NATIVE_FAR_ADDRESSES=1 always takes the mov sequence (tests).
static bool near_addresses = true;
// Check entries that use a register the block writes before reading it (emit_fast_check). PINGUIN_NATIVE_FAST_CHECKS=0
// keeps the spilling check entry everywhere.
static bool fast_checks = true;

int pinguin_cache_init(size_t jit_bytes) {
    const char *predict = getenv("PINGUIN_NATIVE_PREDICT_RETURNS");
    predict_returns = !predict || strcmp(predict, "0");
    const char *far = getenv("PINGUIN_NATIVE_FAR_ADDRESSES");
    near_addresses = !far || !strcmp(far, "0");
    const char *fast = getenv("PINGUIN_NATIVE_FAST_CHECKS");
    fast_checks = !fast || strcmp(fast, "0");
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
    block_map = calloc((size_t)1 << MAP_BITS, sizeof(*block_map));
    if (!block_map) return -PINGUIN_ENOMEM;
    forwards = calloc((size_t)1 << FORWARD_BITS, sizeof(*forwards));
    if (!forwards) return -PINGUIN_ENOMEM;
    // Every block takes more than 128 bytes of the cache; untouched pages of the array cost nothing.
    block_order_cap = jit.size / 128 + 16;
    block_order = calloc(block_order_cap, sizeof(*block_order));
    if (!block_order) return -PINGUIN_ENOMEM;
    pinguin_lookup_miss_rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
    pinguin_fault_rec[0] = (uint64_t)(uintptr_t)pinguin_common_exit;
    const char *range = getenv("PINGUIN_NATIVE_BRANCH_RANGE");
    if (range) branch_range = strtoll(range, NULL, 0);
    used = 0;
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
    memset(code_regions, 0, sizeof(code_regions));
    used = 0;
    block_count = 0;
    tombstones = 0;
    atomic_store(&block_order_len, 0);
    pinguin_stats.resets++;
    pinguin_stats.reset_at_ms = now_ns() / 1000000;
    generation++;
    memset(block_map, 0, ((size_t)1 << MAP_BITS) * sizeof(*block_map));
    memset(forwards, 0, ((size_t)1 << FORWARD_BITS) * sizeof(*forwards));
    memset(pinguin_lookup_table, 0, sizeof(pinguin_lookup_table));
    memset(landings, 0, sizeof(landings));
}

static bool needs_reset_locked(void) {
    return used + BLOCK_RESERVE > jit.size || (block_count + tombstones) * 2 > ((size_t)1 << MAP_BITS) ||
           atomic_load_explicit(&block_order_len, memory_order_relaxed) == block_order_cap;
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
    return __atomic_load_n(&used, __ATOMIC_RELAXED);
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

// A pc's first slot. Mixed: nearby pcs (FEX's blocks lie next to each other) used to fill runs of neighbouring slots, and
// a lookup walked them.
static inline size_t map_home(uint64_t pc) {
    return (size_t)(((pc >> 2) * 0x9e3779b97f4a7c15ull) >> (64 - MAP_BITS));
}

// Safe without the lock: a slot goes from empty to one block's pc (its entry written first), to TOMBSTONE when the
// block is retired, and may then be taken by another block (map_insert). The pc is read again after the entry, so an
// entry written for another pc meanwhile is never returned for this one.
static uint64_t map_find(uint64_t pc) {
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = map_home(pc);; i = (i + 1) & mask) {
        uint64_t at = __atomic_load_n(&block_map[i].guest_pc, __ATOMIC_ACQUIRE);
        if (at == pc) {
            uint64_t entry = __atomic_load_n(&block_map[i].entry, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&block_map[i].guest_pc, __ATOMIC_ACQUIRE) == pc) return entry;
            return 0;  // retired and taken meanwhile: the caller translates (under the lock)
        }
        if (!at) return 0;
    }
}

// FEX's code run as it is (core/jitpool.c): pinguin_lookup jumps straight to it, as to a block.
void pinguin_cache_note_native(uint64_t pc) { fill_slot(pc, pc); }

// Where a return to a guest pc lands: the landing that follows the host bl of the call before it (emit_call). pinguin_lookup's
// table holds the landing rather than the block, so pinguin_lookup_ret's ret goes where the host's return predictor expects
// it, instead of an indirect branch that every return shares and that is mispredicted most of the time. A landing is
// the block's prologue and a chained branch to it, valid until a reset whatever is retired meanwhile. A collision only
// loses a landing (the return then enters the block, as before).
static uint64_t landing_for(uint64_t pc) {
    struct pinguin_lookup_entry *slot = landing_slot(pc);
    if (__atomic_load_n(&slot->guest_pc, __ATOMIC_ACQUIRE) != pc) return 0;
    uint64_t landing = __atomic_load_n(&slot->entry, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&slot->guest_pc, __ATOMIC_ACQUIRE) == pc ? landing : 0;  // any landing of pc will do
}

// Under the translator's lock.
static void landing_put(uint64_t pc, uint64_t landing) {
    struct pinguin_lookup_entry *slot = landing_slot(pc);
    __atomic_store_n(&slot->guest_pc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->entry, landing, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->guest_pc, pc, __ATOMIC_RELEASE);
}

uint64_t pinguin_cache_return_landing(uint64_t pc) { return landing_for(pc); }

// pinguin_lookup's slot for a block: its landing if a call returns there.
static void fill_block_slot(uint64_t pc, uint64_t entry) {
    uint64_t landing = landing_for(pc);
    fill_slot(pc, landing ? landing : entry);
}

void *pinguin_cache_lookup(uint64_t guest_pc) {
    uint64_t entry = map_find(guest_pc);
    if (entry) fill_block_slot(guest_pc, entry);
    return (void *)(uintptr_t)entry;
}

// Takes the first retired slot on pc's way, or the empty slot that ends it. FEX's ic ivau retires thousands of blocks a
// second; with retired slots kept until a reset, lookups walked ever longer runs of them (half of a busy thread's time).
static void map_insert(uint64_t pc, uint64_t entry) {
    size_t mask = ((size_t)1 << MAP_BITS) - 1, i = map_home(pc), reuse = SIZE_MAX;
    for (;; i = (i + 1) & mask) {
        uint64_t at = block_map[i].guest_pc;
        if (at == pc) break;
        if (at == TOMBSTONE) {
            if (reuse == SIZE_MAX) reuse = i;
            continue;
        }
        if (!at) {
            if (reuse != SIZE_MAX) i = reuse;
            break;
        }
    }
    uint64_t was = block_map[i].guest_pc;
    if (was == TOMBSTONE) tombstones--;
    if (was != pc) block_count++;
    // A reader that finds pc here reads the entry after it, and the pc again (map_find).
    __atomic_store_n(&block_map[i].guest_pc, TOMBSTONE, __ATOMIC_RELEASE);
    __atomic_store_n(&block_map[i].entry, entry, __ATOMIC_RELEASE);
    __atomic_store_n(&block_map[i].guest_pc, pc, __ATOMIC_RELEASE);
    fill_block_slot(pc, entry);
}

// ---- emitter ----

typedef struct {
    uint64_t start_rx;
    uint32_t n;  // words emitted
    struct { uint32_t site; uint32_t reason; uint64_t pc; } stubs[MAX_BLOCK_INSNS * 2 + 3];
    unsigned nstubs;
    uint32_t lookup_literals[MAX_BLOCK_INSNS + 1];
    bool lookup_br[MAX_BLOCK_INSNS + 1];  // through pinguin_lookup_br, else pinguin_lookup_ret (a return)
    unsigned nlookups;
    uint64_t landing_pc;   // the return address of the call that ends the block (emit_call), or 0
    uint32_t landing_at;   // its landing's first word
    uint64_t self_stub;        // exit used once the block is retired
    uint64_t self_stub_saved;  // the same exit past its spill, for callers that already saved x16/x17
    uint64_t guest_pc;         // first guest instruction of the block
    bool checked;              // from a page left writable: the block checks its guest code on entry
    uint64_t guard;            // the check's first word that retiring replaces (checked blocks)
    unsigned side_exits;       // conditional branches the block went on past
} emitter;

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

static void x18_end(emitter *e, unsigned s, unsigned c) {
    put(e, str_x_imm(s, c, CTX_X18));
    put(e, ldr_x_imm(s, c, CTX_TMP_S));
    put(e, ldr_x_imm(c, c, CTX_TMP_C));
}

// An exit through a stub: word is the site's branch (b, or a b.cond or cbz/cbnz for a side exit), patched in
// finish_block to reach the stub.
static void stub_site(emitter *e, uint32_t reason, uint64_t pc, uint32_t word) {
    e->stubs[e->nstubs].site = e->n;
    e->stubs[e->nstubs].reason = reason;
    e->stubs[e->nstubs].pc = pc;
    e->nstubs++;
    put(e, word);
}

static void stub_ref(emitter *e, uint32_t reason, uint64_t pc) { stub_site(e, reason, pc, 0x14000000u); }

// A guest call (bl, blr) returning to ret_pc, before x30 gets ret_pc: a host bl over a landing, so the host's return
// predictor expects the callee's return there, where pinguin_lookup_ret's ret goes (landing_for). The landing is entered as a
// block is, through pinguin_lookup's table: a prologue, then a chained branch to ret_pc.
static void emit_call(emitter *e, uint64_t ret_pc) {
    if (!predict_returns) return;
    uint32_t bl_at = e->n;
    put(e, 0x94000000u);  // bl past the landing (patched below)
    e->landing_pc = ret_pc;
    e->landing_at = e->n;
    emit_prologue(e);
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

// Indirect branch: pinguin_lookup takes the context in x16 and the guest target in the context's pc.
static void emit_indirect(emitter *e, const a64_insn *i, uint64_t pc) {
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
    e->lookup_br[e->nlookups] = i->kind == A64_BR || i->kind == A64_BLR;
    e->lookup_literals[e->nlookups++] = e->n;
    put(e, 0x10000011u);  // adr x17, literal (patched)
    put(e, 0xf9400231u);  // ldr x17, [x17]
    put(e, 0xd61f0220u);  // br x17
}

// The check entry precedes the prologue: backward chained branches enter here, so loops leave translated code
// when the thread is asked to (signal delivery, exit_group, cache reset). Guest x16/x17 are live on entry.
static void emit_check_entry(emitter *e) {
    uint32_t start = e->n;
    unsigned ctx_words = pinguin_host_ctx_register_ro ? 3 : pinguin_host_ctx_offset ? 2 : 1;
    unsigned words = 6 + ctx_words + 4 + 3;  // emit_spill16, then the test and two branches
    for (unsigned k = words; k < CHECK_WORDS; k++) put(e, 0xd503201fu);  // nop
    emit_spill16(e);
    put(e, 0xb9400000u | ((CTX_EXIT_REQUEST / 4) << 10) | (16 << 5) | 17);  // ldr w17, [x16, #exit_request]
    put(e, 0x34000000u | (2u << 5) | 17);               // cbz w17, prologue (two words ahead)
    put(e, 0x14000000u);                                // b self stub past its spill (patched in finish_block)
    if (e->n - start != CHECK_WORDS) abort();
}

// The check entry of a block that writes register r before it reads it (r is dead on entry): r takes the context and
// then the exit request, x16/x17 stay the guest's, and the loop goes straight on into the body, six words instead of
// a spill, the test and the prologue. Only a thread asked to leave spills x16/x17 and takes the block's own exit (the
// guest r it leaves is dead). The last three words stay as emit_check_entry made them: far backward chains enter there
// with x16/x17 already saved. Written over the check entry once the body is known; the block is not yet reachable.
// A retired block's check entry no longer clobbers r (retire_locked): the code translated next may read it.
static void emit_fast_check(emitter *e, unsigned r) {
    uint32_t end = e->n;
    e->n = 0;
    emit_ctx(e, r);
    put(e, 0xb9400000u | ((CTX_EXIT_REQUEST / 4) << 10) | (r << 5) | r);  // ldr wR, [xR, #exit_request]
    uint32_t test = e->n;
    put(e, 0x35000000u | r);                                                  // cbnz wR, leave (patched below)
    put(e, b_to(here(e), e->start_rx + (CHECK_WORDS + PROLOGUE_WORDS) * 4));   // b body
    uint32_t leave = e->n;
    emit_ctx(e, r);
    put(e, 0xa9000000u | ((CTX_X16 / 8) << 15) | (17 << 10) | (r << 5) | 16);  // stp x16, x17, [xR, #x16]
    put(e, 0xaa0003f0u | (r << 16));                                          // mov x16, xR
    put(e, b_to(here(e), e->self_stub_saved));                                // the block's exit, past its spill
    while (e->n < CHECK_WORDS - 3) put(e, 0xd503201fu);                       // nop
    if (e->n != CHECK_WORDS - 3) abort();
    ((uint32_t *)rw_of(e->start_rx))[test] |= ((leave - test) & 0x7ffffu) << 5;
    e->n = end;
    pinguin_stats.fast_checks++;
}

// The general registers an instruction reads, and those it writes whole, as far as the translator knows; one it does
// not know reads every register it names. Branches and svc are never asked about a register they do not name: by then
// the register was seen, or it is not known dead, as nothing past a branch is taken as dead.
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

// The check of a block from a page left writable (core/codewatch.c), placed after its body: the prologue's first word
// jumps here, so every way in passes it (direct forward chains to such a block go through its check entry instead of
// its body). Guest x16/x17 are in the context at the prologue; x15 is borrowed through the context's spare slot. The
// guest words are compared with the ones translated, without touching the flags (guest code may still need them).
// Changed: the block leaves with PINGUIN_EXIT_STALE and is retired. Retired: the guard sends it straight to its exit.
static void emit_self_check(emitter *e, const uint32_t *words, uint32_t insns) {
    uint32_t start = e->n;
    emit_ctx(e, 16);
    e->guard = here(e);
    put(e, 0xd503201fu);  // nop: the guard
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
    uint64_t body = e->start_rx + (CHECK_WORDS + PROLOGUE_WORDS) * 4;
    for (int changed = 0; changed < 2; changed++) {
        uint32_t at = e->n;
        emit_ctx(e, 17);
        put(e, ldr_x_imm(15, 17, CTX_TMP_C));
        put(e, ldr_x_imm(16, 17, CTX_X16));  // one load per register, as in the prologue
        put(e, ldr_x_imm(17, 17, CTX_X16 + 8));
        if (!changed) { put(e, b_to(here(e), body)); continue; }
        stub_ref(e, PINGUIN_EXIT_STALE, e->guest_pc);
        uint32_t *code = (uint32_t *)rw_of(e->start_rx);
        for (unsigned c = 0; c < chunks; c++) code[fails[c]] |= ((at - fails[c]) & 0x7ffff) << 5;
    }
    if (e->n & 1) put(e, 0xd503201fu);  // the 8-byte literals 8-byte aligned
    uint32_t pool = e->n, *code = (uint32_t *)rw_of(e->start_rx);
    for (uint32_t k = 0; k < insns; k++) code[e->n++] = words[k];  // data: not through put()
    for (unsigned c = 0; c < chunks; c++) code[loads[c]] |= ((pool + 2 * c - loads[c]) & 0x7ffff) << 5;
    code[CHECK_WORDS] = b_to(e->start_rx + CHECK_WORDS * 4, e->start_rx + (uint64_t)start * 4);
}

static void finish_block(emitter *e) {
    // Stubs: spill x16/x17 into the context (x16 = context) ; adr x17, rec ; str x17, [x16, #exit_rec] ;
    // ldr x17, [x17] ; br x17 ; rec (REC_SIZE bytes, 8-byte aligned)
    for (unsigned k = 0; k < e->nstubs; k++) {
        uint64_t stub = here(e);
        bool has_site = e->stubs[k].site != UINT32_MAX;
        uint64_t site_rx = has_site ? e->start_rx + (uint64_t)e->stubs[k].site * 4 : 0;
        if (has_site) {
            uint32_t *site = (uint32_t *)rw_of(e->start_rx) + e->stubs[k].site;
            *site = site_to(*site, site_rx, stub);
        }
        else e->self_stub = stub;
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
    // The check entry's last word exits through the self stub, past its spill (x16/x17 are already saved).
    uint64_t check_b = e->start_rx + (CHECK_WORDS - 1) * 4;
    *((uint32_t *)rw_of(e->start_rx) + CHECK_WORDS - 1) = b_to(check_b, e->self_stub_saved);
    if (e->nlookups) {
        if (e->n & 1) put(e, 0xd503201fu);
        uint64_t lit = here(e);
        *(uint64_t *)rw_of(lit) = (uint64_t)(uintptr_t)(predict_returns ? pinguin_lookup_ret : pinguin_lookup);
        *(uint64_t *)rw_of(lit + 8) = (uint64_t)(uintptr_t)pinguin_lookup_br;
        e->n += 4;
        for (unsigned k = 0; k < e->nlookups; k++) {
            uint64_t at = e->start_rx + (uint64_t)e->lookup_literals[k] * 4;
            int64_t off = (int64_t)(lit + (e->lookup_br[k] ? 8 : 0) - at);
            uint32_t *w = (uint32_t *)rw_of(e->start_rx) + e->lookup_literals[k];
            *w = 0x10000011u | (uint32_t)((off & 3) << 29) | (uint32_t)(((off >> 2) & 0x7ffff) << 5);
        }
    }
}

static void translate_insn(emitter *e, uint64_t pc, uint32_t w, bool *end) {
    a64_insn i = a64_decode(w);
    uint32_t mask = a64_gpr_mask(w);
    bool x18 = !pinguin_x18_raw && (mask & (1u << 18));
    switch (i.kind) {
    case A64_COPY: {
        if (!x18) { put(e, w); break; }
        unsigned s = pick(mask, 99), c = pick(mask | (1u << s), 99);
        uint32_t rewritten = w;
        a64_uses_x18(w, &rewritten, s);
        x18_begin(e, s, c);
        put(e, rewritten);
        x18_end(e, s, c);
        break;
    }
    case A64_ADR:
    case A64_ADRP: {
        uint64_t value = i.kind == A64_ADR ? pc + (uint64_t)i.imm : (pc & ~0xfffull) + (uint64_t)i.imm;
        if (i.rd == 31) break;  // to the zero register: nothing
        if (i.rd == 18 && !pinguin_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            emit_addr(e, s, value);
            x18_end(e, s, c);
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
            x18_end(e, s, c);
        } else {
            emit_literal_load(e, op, i.rt, addr, size);
        }
        break;
    }
    case A64_MRS_TPIDR:
        if (i.rd == 31) break;
        if (i.rd == 18 && !pinguin_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            put(e, ldr_x_imm(s, c, CTX_TPIDR));
            x18_end(e, s, c);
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
            x18_end(e, s, c);
        } else {
            unsigned c = i.rt == 31 ? 9 : pick(1u << i.rt, 99);
            unsigned b = i.rt == 31 ? 10 : i.rt;
            emit_free(e, c, b, CTX_TMP_C);
            put(e, str_x_imm(i.rt, c, CTX_TPIDR));  // rt 31 stores xzr
            put(e, ldr_x_imm(c, c, CTX_TMP_C));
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
            // Taken path starts 5 words ahead: past the 3-word restore and the fall-through branch.
            put(e, ((w & keep) & ~0x1fu) | s | (5u << 5));
            x18_end(e, s, c);
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc + 4);
            x18_end(e, s, c);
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
    emitter block, *e = &block;  // only the counters need clearing; the arrays are written before they are read
    e->n = 0;
    e->nstubs = 0;
    e->nlookups = 0;
    e->landing_pc = 0;
    e->self_stub = e->self_stub_saved = 0;
    e->checked = false;
    e->guard = 0;
    e->side_exits = 0;
    e->start_rx = rx_now();
    e->guest_pc = guest_pc;
    emit_check_entry(e);
    emit_prologue(e);
    // The word retiring a block replaces with a branch to its exit (see retire_locked). Never a guest instruction: a
    // block already running, which retired itself by writing into its own page, still finishes the write. With the
    // first instruction there instead, the write was replaced before it ran again, and the block looped forever.
    put(e, 0xd503201fu);  // nop
    e->stubs[e->nstubs++] = (typeof(e->stubs[0])){UINT32_MAX, PINGUIN_EXIT_LOOKUP, guest_pc};
    uint64_t pc = guest_pc, page_size = pinguin_host_page_size(), protected_page = 1;
    bool end = false;
    uint8_t counts[MAX_BLOCK_INSNS * 2];  // then each instruction's kind (pinguin_added_kind)
    uint32_t insns = 0, guest_words[MAX_BLOCK_INSNS];
    uint64_t words = 0;
    // Registers the block names so far, and of those, the ones it wrote before reading: dead on entry.
    uint32_t named = 0, dead = 0;
    for (; !end;) {
        if (insns == MAX_BLOCK_INSNS) {
            stub_ref(e, PINGUIN_EXIT_LOOKUP, pc);
            break;
        }
        // Watched before it is read, so a write that lands meanwhile retires this block rather than going unnoticed.
        if ((pc & ~(page_size - 1)) != protected_page) {
            protected_page = pc & ~(page_size - 1);
            if (pinguin_on_translated_page && pinguin_on_translated_page(protected_page)) e->checked = true;
        }
        uint32_t w = *(const uint32_t *)(uintptr_t)pc, before = e->n;
        bool past_exit = e->side_exits;
        translate_insn(e, pc, w, &end);
        words = words * 0x100000001b3u ^ w;
        guest_words[insns] = w;
        uint32_t reads, writes;
        reads_writes(w, &reads, &writes);
        // A register written only past a side exit may be read where that exit goes: not dead on entry.
        if (!past_exit) dead |= writes & ~reads & ~named;
        named |= reads | writes;
        counts[MAX_BLOCK_INSNS + insns] = insn_kind(w);
        counts[insns++] = (uint8_t)(e->n - before);
        pc += 4;
    }
    if (e->checked) {
        emit_self_check(e, guest_words, insns);
        pinguin_stats.checked_blocks++;
    }
    finish_block(e);
    // x16/x17 hold the guest's through the fast check; x18 is the context's (unless raw). A block that checks its code
    // keeps the spilling check entry: its forward chains go through it too, with r live.
    dead &= ~(1u << 16 | 1u << 17 | 1u << 18);
    if (fast_checks && !e->checked && dead) {
        unsigned r = 0;
        while (!(dead & (1u << r))) r++;
        emit_fast_check(e, r);
    }
    uint8_t *table = (uint8_t *)rw_of(here(e));
    memcpy(table, counts, insns);
    memcpy(table + insns, counts + MAX_BLOCK_INSNS, insns);
    const uint8_t *table_rx = (const uint8_t *)(uintptr_t)here(e);
    e->n += (2 * insns + 3) / 4;
    uint64_t entry = e->start_rx + CHECK_WORDS * 4, self_stub = e->self_stub, guard = e->guard;
    uint32_t guard_word = guard ? b_to(guard, e->self_stub_saved) : 0;
    used += ((size_t)e->n * 4 + 15) & ~(size_t)15;
    pinguin_host_jit_flush((void *)(uintptr_t)e->start_rx, (size_t)e->n * 4);
    if (e->landing_pc) {
        uint64_t landing = e->start_rx + (uint64_t)e->landing_at * 4;
        landing_put(e->landing_pc, landing);
        fill_slot(e->landing_pc, landing);
    }
    map_insert(guest_pc, entry);
    pinguin_stats.blocks_translated++;
    // A retired block of the same pc jumps here from now on: its body into this body (not into a block that checks its
    // code: that would skip the check), its check entry, which loops chained to it still take, into this check entry.
    struct forward *f = forward_of(guest_pc);
    if (f->pc == guest_pc) {
        uint64_t body = entry + PROLOGUE_WORDS * 4;
        int64_t off = (int64_t)(body - f->body);
        if (!checks(entry) && off > -branch_range && off < branch_range) {
            __atomic_store_n((uint32_t *)rw_of(f->body), b_to(f->body, body), __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)f->body, 4);
            pinguin_stats.forwards++;
        }
        uint64_t old_check = f->body - (PROLOGUE_WORDS + CHECK_WORDS) * 4, check = entry - CHECK_WORDS * 4;
        off = (int64_t)(check - old_check);
        if (off > -branch_range && off < branch_range) {
            __atomic_store_n((uint32_t *)rw_of(old_check), b_to(old_check, check), __ATOMIC_RELEASE);
            pinguin_host_jit_flush((void *)(uintptr_t)old_check, 4);
        }
        f->pc = 0;
    }
    size_t seen = (guest_pc >> 2) & ((1 << 18) - 1);
    if (last_seen[seen].pc == guest_pc && last_seen[seen].words == words) pinguin_stats.remade++;
    last_seen[seen].pc = guest_pc;
    last_seen[seen].words = words;
    size_t len = atomic_load_explicit(&block_order_len, memory_order_relaxed);
    if (len < block_order_cap) {
        block_order[len] = (struct block_record){entry, guest_pc, table_rx, insns, words};
        atomic_store_explicit(&block_order_len, len + 1, memory_order_release);
    }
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
    if (needs_reset_locked()) {
        if (used + BLOCK_RESERVE > jit.size) pinguin_stats.resets_space++;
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

bool pinguin_chain(uint64_t rec_rx, uint64_t guest_target, uint64_t gen) {
    uint64_t started = now_ns();
    pthread_mutex_lock(&cache_lock);
    atomic_fetch_add(&pinguin_stats.lock_wait_ns, now_ns() - started);
    // The record belongs to the generation the thread ran in; after a reset its memory holds other code.
    if (gen != generation || needs_reset_locked()) { pthread_mutex_unlock(&cache_lock); return false; }
    const uint64_t *rec = (const uint64_t *)(uintptr_t)rec_rx;
    uint64_t site = rec[3], source = rec[4];
    uint64_t entry = translate_locked(guest_target);
    bool ok = false;
    if (site) {
        // Backward branches go through the check entry, so a loop can be asked to leave; so do all branches to a
        // block that checks its guest code, as its body comes after the check.
        bool backward = guest_target <= source;
        uint64_t body = backward || checks(entry) ? entry - CHECK_WORDS * 4 : entry + PROLOGUE_WORDS * 4;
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
            // Too far for B. The exit stub (already spilling x16/x17, leaving x16 = context) jumps to its record's
            // first word, pinguin_common_exit: point that at the target instead. Forward chains enter the prologue;
            // backward ones the check entry past its own spill (its last three words), keeping loops interruptible.
            // Before this, such exits went through the dispatcher and took the cache lock every single time.
            __atomic_store_n((uint64_t *)rw_of(rec_rx), backward ? entry - 3 * 4 : entry, __ATOMIC_RELEASE);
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
    // translation, which the body then jumps to (translate_locked). The check entry's first word too: a fast check
    // entry gives the block's dead register to the context, and the code translated next for this pc may read it. The
    // self stub spills x16/x17 without touching any other register.
    uint64_t body = entry + PROLOGUE_WORDS * 4, check = entry - CHECK_WORDS * 4;
    __atomic_store_n((uint32_t *)rw_of(body), b_to(body, self_stub), __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)rw_of(check), b_to(check, self_stub), __ATOMIC_RELEASE);
    pinguin_host_jit_flush((void *)(uintptr_t)body, 4);
    pinguin_host_jit_flush((void *)(uintptr_t)check, 4);
    *forward_of(guest_pc) = (struct forward){guest_pc, body};
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = map_home(guest_pc); block_map[i].guest_pc; i = (i + 1) & mask) {
        if (block_map[i].guest_pc == guest_pc && block_map[i].entry == entry) {
            __atomic_store_n(&block_map[i].guest_pc, TOMBSTONE, __ATOMIC_RELEASE);
            block_count--;
            tombstones++;
            break;
        }
    }
    // A landing for this pc chains into the retired body: returns go back to entering the block (a block that checks
    // its code is never reached through the forward above, and its landing would leave through the dispatcher each time).
    uint64_t landing = landing_for(guest_pc);
    if (landing) __atomic_store_n(&landing_slot(guest_pc)->guest_pc, 0, __ATOMIC_RELEASE);
    struct pinguin_lookup_entry *slot = lookup_slot(guest_pc);
    uint64_t in_slot = __atomic_load_n(&slot->entry, __ATOMIC_ACQUIRE);
    if (in_slot == entry || (landing && in_slot == landing)) __atomic_store_n(&slot->guest_pc, 0, __ATOMIC_RELEASE);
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
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return 0;
    const struct block_record *block = &block_order[block_index(host_pc, len)];
    if (host_pc < block->rx) return block->guest_pc;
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
    size_t len = atomic_load_explicit(&block_order_len, memory_order_acquire);
    if (!len) return PINGUIN_ADDED_NONE;
    size_t index = block_index(host_pc, len);
    const struct block_record *block = &block_order[index];
    *share = 1000;
    if (host_pc < block->rx) return PINGUIN_ADDED_CHECK;  // the first block's check entry
    // The next block's check entry lies just before its entry, after this block's stubs and tables.
    if (index + 1 < len && host_pc >= block_order[index + 1].rx - CHECK_WORDS * 4) return PINGUIN_ADDED_CHECK;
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
    return PINGUIN_ADDED_STUBS;  // the exit stubs and self-check after the body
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
