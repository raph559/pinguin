#include "translate.h"
#include "a64.h"
#include "dispatch.h"
#include "host.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

void md_common_exit(void);
void md_lookup(void);

struct md_lookup_entry { uint64_t guest_pc; uint64_t entry; };
struct md_lookup_entry md_lookup_table[4096] __attribute__((aligned(16)));
uint64_t md_lookup_miss_rec[REC_SIZE / 8] = {0, MD_EXIT_LOOKUP, ~0ull, 0, 0};
uint64_t md_fault_rec[REC_SIZE / 8] = {0, MD_EXIT_FAULT, ~0ull, 0, 0};

// Safepoint for full resets: threads count themselves while in translated code and wait at the barrier.
atomic_int md_in_guest, md_barrier;
void (*md_request_all_exits)(void);

// Translated blocks in allocation order (increasing rx), to map a host pc back to its guest block.
static struct { uint64_t rx, guest_pc; } *block_order;
static size_t block_order_len, block_order_cap;

md_page_note_fn md_on_translated_page;

enum { MAX_BLOCK_INSNS = 128, BLOCK_RESERVE = 64 * 1024, MAP_BITS = 20, CHECK_WORDS = 7 };

static md_jit_region jit;
static size_t used;
static uint64_t generation;
static struct md_lookup_entry *block_map;  // open addressing, guest pc -> entry
static size_t block_count, tombstones;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

// Blocks translated from each guest page, so that a write to the page can retire them.
struct page_block { uint64_t page, guest_pc, entry, self_stub; struct page_block *next; };
enum { PAGE_BUCKETS = 1 << 16 };
static struct page_block *page_index[PAGE_BUCKETS];
static inline size_t page_bucket(uint64_t page) { return (page >> 12) & (PAGE_BUCKETS - 1); }
#define TOMBSTONE 1ull

static inline uint8_t *rw_of(uint64_t rx) { return (uint8_t *)jit.rw + (rx - (uint64_t)(uintptr_t)jit.rx); }
static inline uint64_t rx_now(void) { return (uint64_t)(uintptr_t)jit.rx + used; }

int md_cache_init(size_t jit_bytes) {
    int r = md_host_jit_reserve(jit_bytes, &jit);
    if (r) return r;
    block_map = calloc((size_t)1 << MAP_BITS, sizeof(*block_map));
    if (!block_map) return -MD_ENOMEM;
    md_lookup_miss_rec[0] = (uint64_t)(uintptr_t)md_common_exit;
    md_fault_rec[0] = (uint64_t)(uintptr_t)md_common_exit;
    used = 0;
    return 0;
}

static void reset_locked(void) {
    for (size_t i = 0; i < PAGE_BUCKETS; i++) {
        for (struct page_block *b = page_index[i], *next; b; b = next) { next = b->next; free(b); }
        page_index[i] = NULL;
    }
    used = 0;
    block_count = 0;
    tombstones = 0;
    block_order_len = 0;
    md_stats.resets++;
    generation++;
    memset(block_map, 0, ((size_t)1 << MAP_BITS) * sizeof(*block_map));
    memset(md_lookup_table, 0, sizeof(md_lookup_table));
}

static bool needs_reset_locked(void) {
    return used + BLOCK_RESERVE > jit.size || (block_count + tombstones) * 2 > ((size_t)1 << MAP_BITS);
}

// Resets the cache once no thread runs translated code: every thread leaves at its next check and parks.
static void safepoint_reset(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&md_barrier, &expected, 1)) {
        while (atomic_load(&md_barrier)) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
        return;
    }
    if (md_request_all_exits) md_request_all_exits();
    while (atomic_load(&md_in_guest) > 0) { struct timespec t = {0, 1000000}; nanosleep(&t, NULL); }
    pthread_mutex_lock(&cache_lock);
    reset_locked();
    pthread_mutex_unlock(&cache_lock);
    atomic_store(&md_barrier, 0);
}

void md_cache_invalidate_all(void) {
    safepoint_reset();
}

uint64_t md_cache_generation(void) {
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

static uint64_t map_find(uint64_t pc) {
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = (pc >> 2) & mask;; i = (i + 1) & mask) {
        if (block_map[i].guest_pc == pc) return block_map[i].entry;
        if (!block_map[i].guest_pc) return 0;
    }
}

static void map_insert(uint64_t pc, uint64_t entry) {
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    size_t i = (pc >> 2) & mask;
    while (block_map[i].guest_pc && block_map[i].guest_pc != TOMBSTONE && block_map[i].guest_pc != pc) i = (i + 1) & mask;
    if (block_map[i].guest_pc == TOMBSTONE) tombstones--;
    block_map[i].guest_pc = pc;
    block_map[i].entry = entry;
    block_count++;
    struct md_lookup_entry *slot = &md_lookup_table[(pc >> 2) & 4095];
    __atomic_store_n(&slot->guest_pc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->entry, entry, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->guest_pc, pc, __ATOMIC_RELEASE);
}

// ---- emitter ----

typedef struct {
    uint64_t start_rx;
    uint32_t n;  // words emitted
    struct { uint32_t site; uint32_t reason; uint64_t pc; } stubs[MAX_BLOCK_INSNS * 2 + 2];
    unsigned nstubs;
    uint32_t lookup_literals[MAX_BLOCK_INSNS + 1];
    unsigned nlookups;
    uint64_t self_stub;  // exit used once the block is retired
    uint64_t guest_pc;   // first guest instruction of the block
} emitter;

static inline void put(emitter *e, uint32_t w) {
    uint32_t *p = (uint32_t *)rw_of(e->start_rx) + e->n;
    *p = w;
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

// Loads the guest context pointer into reg.
static void emit_ctx(emitter *e, unsigned reg) {
    if (md_host_ctx_register_ro) {
        put(e, 0xd53bd060u | reg);                          // mrs reg, tpidrro_el0
        put(e, 0x927df000u | (reg << 5) | reg);              // and reg, reg, #~7 (Darwin keeps the CPU number in the low bits)
        put(e, ldr_x_imm(reg, reg, (unsigned)md_host_ctx_offset));
    } else {
        put(e, 0xd53bd040u | reg);                          // mrs reg, tpidr_el0
        if (md_host_ctx_offset) put(e, ldr_x_imm(reg, reg, (unsigned)md_host_ctx_offset));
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

// Makes C the context pointer and S guest x18, with every other register and sp exact.
static void x18_begin(emitter *e, unsigned s, unsigned c) {
    put(e, 0xf81f0fe0u | c);  // str c, [sp, #-16]!
    emit_ctx(e, c);
    put(e, str_x_imm(s, c, CTX_TMP_S));
    put(e, 0xf84107e0u | s);  // ldr s, [sp], #16
    put(e, str_x_imm(s, c, CTX_TMP_C));
    put(e, ldr_x_imm(s, c, CTX_X18));
}

static void x18_end(emitter *e, unsigned s, unsigned c) {
    put(e, str_x_imm(s, c, CTX_X18));
    put(e, ldr_x_imm(s, c, CTX_TMP_S));
    put(e, ldr_x_imm(c, c, CTX_TMP_C));
}

static void stub_ref(emitter *e, uint32_t reason, uint64_t pc) {
    e->stubs[e->nstubs].site = e->n;
    e->stubs[e->nstubs].reason = reason;
    e->stubs[e->nstubs].pc = pc;
    e->nstubs++;
    put(e, 0x14000000u);  // patched below to branch to the stub
}

static void emit_indirect(emitter *e, const a64_insn *i, uint64_t pc) {
    put(e, 0xa9bf47f0u);  // stp x16, x17, [sp, #-16]!
    if (i->rn == 16) put(e, 0xf94003f1u);       // ldr x17, [sp]
    else if (i->rn == 17) put(e, 0xf94007f1u);  // ldr x17, [sp, #8]
    else if (i->rn == 18 && !md_x18_raw) { emit_ctx(e, 16); put(e, ldr_x_imm(17, 16, CTX_X18)); }
    else put(e, 0xaa0003f1u | ((uint32_t)i->rn << 16));  // mov x17, xn
    if (i->kind == A64_BLR) emit_mov(e, 30, pc + 4);
    if (i->auth) put(e, 0xdac143f1u);  // xpaci x17
    e->lookup_literals[e->nlookups++] = e->n;
    put(e, 0x10000010u);  // adr x16, literal (patched)
    put(e, 0xf9400210u);  // ldr x16, [x16]
    put(e, 0xd61f0200u);  // br x16
}

// Conditional branch with its condition register already in place: cond word jumps 8 bytes ahead.
static void emit_cond_exits(emitter *e, uint32_t cond_word, uint64_t fall, uint64_t taken) {
    put(e, cond_word);
    stub_ref(e, MD_EXIT_LOOKUP, fall);
    stub_ref(e, MD_EXIT_LOOKUP, taken);
}

// The check entry precedes the prologue: backward chained branches enter here, so loops leave translated code
// when the thread is asked to (signal delivery, exit_group, cache reset). Guest x16/x17 are live on entry.
static void emit_check_entry(emitter *e) {
    unsigned words = md_host_ctx_register_ro ? 7 : 5;
    for (unsigned k = words; k < CHECK_WORDS; k++) put(e, 0xd503201fu);  // nop
    put(e, 0xa9bf47f0u);                                // stp x16, x17, [sp, #-16]!
    emit_ctx(e, 16);
    put(e, 0xb9400000u | ((CTX_EXIT_REQUEST / 4) << 10) | (16 << 5) | 17);  // ldr w17, [x16, #exit_request]
    put(e, 0x34000000u | (2u << 5) | 17);               // cbz w17, prologue (two words ahead)
    put(e, 0x14000000u);                                // b self stub (patched in finish_block)
}

static void finish_block(emitter *e) {
    // Stubs: stp x16,x17,[sp,#-16]! ; adr x16, rec ; ldr x17,[x16] ; br x17 ; rec (REC_SIZE bytes)
    for (unsigned k = 0; k < e->nstubs; k++) {
        if (e->n & 1) put(e, 0xd503201fu);  // keep records 8-byte aligned
        uint64_t stub = here(e);
        bool has_site = e->stubs[k].site != UINT32_MAX;
        uint64_t site_rx = has_site ? e->start_rx + (uint64_t)e->stubs[k].site * 4 : 0;
        if (has_site) *((uint32_t *)rw_of(e->start_rx) + e->stubs[k].site) = b_to(site_rx, stub);
        else e->self_stub = stub;
        put(e, 0xa9bf47f0u);
        put(e, 0x10000070u);  // adr x16, rec (12 bytes ahead of this instruction)
        put(e, 0xf9400211u);  // ldr x17, [x16]
        put(e, 0xd61f0220u);  // br x17
        uint64_t *rec = (uint64_t *)rw_of(here(e));
        rec[0] = (uint64_t)(uintptr_t)md_common_exit;
        rec[1] = e->stubs[k].reason;
        rec[2] = e->stubs[k].pc;
        rec[3] = e->stubs[k].reason == MD_EXIT_LOOKUP ? site_rx : 0;
        rec[4] = e->guest_pc;
        e->n += REC_SIZE / 4;
        (void)stub;
    }
    // The check entry's last word exits through the self stub, past its push (x16/x17 are already pushed).
    uint64_t check_b = e->start_rx + (CHECK_WORDS - 1) * 4;
    *((uint32_t *)rw_of(e->start_rx) + CHECK_WORDS - 1) = b_to(check_b, e->self_stub + 4);
    if (e->nlookups) {
        if (e->n & 1) put(e, 0xd503201fu);
        uint64_t lit = here(e);
        *(uint64_t *)rw_of(lit) = (uint64_t)(uintptr_t)md_lookup;
        e->n += 2;
        for (unsigned k = 0; k < e->nlookups; k++) {
            uint64_t at = e->start_rx + (uint64_t)e->lookup_literals[k] * 4;
            int64_t off = (int64_t)(lit - at);
            uint32_t *w = (uint32_t *)rw_of(e->start_rx) + e->lookup_literals[k];
            *w = 0x10000010u | (uint32_t)((off & 3) << 29) | (uint32_t)(((off >> 2) & 0x7ffff) << 5);
        }
    }
}

static void translate_insn(emitter *e, uint64_t pc, uint32_t w, bool *end) {
    a64_insn i = a64_decode(w);
    uint32_t mask = a64_gpr_mask(w);
    bool x18 = !md_x18_raw && (mask & (1u << 18));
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
        if (i.rd == 18 && !md_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            emit_mov(e, s, value);
            x18_end(e, s, c);
        } else {
            emit_mov(e, i.rd, value);
        }
        break;
    }
    case A64_LDR_LIT: {
        uint64_t addr = pc + (uint64_t)i.imm;
        if (i.prefetch) break;
        if (i.is_simd) {
            unsigned c = 9;
            put(e, 0xf81f0fe0u | c);
            emit_mov(e, c, addr);
            uint32_t op = i.size == 4 ? 0xbd400000u : i.size == 8 ? 0xfd400000u : 0x3dc00000u;
            put(e, op | (c << 5) | i.rt);
            put(e, 0xf84107e0u | c);
            break;
        }
        uint32_t op = i.signed_load ? 0xb9800000u : i.size == 4 ? 0xb9400000u : 0xf9400000u;
        if (i.rt == 18 && !md_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            emit_mov(e, s, addr);
            put(e, op | (s << 5) | s);
            x18_end(e, s, c);
        } else {
            emit_mov(e, i.rt, addr);
            put(e, op | ((uint32_t)i.rt << 5) | i.rt);
        }
        break;
    }
    case A64_MRS_TPIDR:
        if (i.rd == 31) break;
        if (i.rd == 18 && !md_x18_raw) {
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
        if (i.rt == 18 && !md_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            put(e, str_x_imm(s, c, CTX_TPIDR));
            x18_end(e, s, c);
        } else {
            unsigned c = i.rt == 31 ? 9 : pick(1u << i.rt, 99);
            put(e, 0xf81f0fe0u | c);
            emit_ctx(e, c);
            put(e, str_x_imm(i.rt, c, CTX_TPIDR));
            put(e, 0xf84107e0u | c);
        }
        break;
    case A64_B:
        stub_ref(e, MD_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        *end = true;
        break;
    case A64_BL:
        emit_mov(e, 30, pc + 4);
        stub_ref(e, MD_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        *end = true;
        break;
    case A64_BCOND:
        if (i.cond >= 14) {  // always
            stub_ref(e, MD_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        } else {
            emit_cond_exits(e, 0x54000040u | i.cond, pc + 4, pc + (uint64_t)i.imm);
        }
        *end = true;
        break;
    case A64_CBZ:
    case A64_TBZ: {
        uint32_t keep = i.kind == A64_CBZ ? 0xff00001fu : 0xfff8001fu;
        uint32_t cond = (w & keep) | (2u << 5);
        if (i.rt == 18 && !md_x18_raw) {
            unsigned s = 9, c = 10;
            x18_begin(e, s, c);
            // Taken path starts 5 words ahead: past the 3-word restore and the fall-through branch.
            put(e, ((w & keep) & ~0x1fu) | s | (5u << 5));
            x18_end(e, s, c);
            stub_ref(e, MD_EXIT_LOOKUP, pc + 4);
            x18_end(e, s, c);
            stub_ref(e, MD_EXIT_LOOKUP, pc + (uint64_t)i.imm);
        } else {
            emit_cond_exits(e, cond, pc + 4, pc + (uint64_t)i.imm);
        }
        *end = true;
        break;
    }
    case A64_BR:
    case A64_BLR:
    case A64_RET:
        emit_indirect(e, &i, pc);
        *end = true;
        break;
    case A64_SVC:
        stub_ref(e, MD_EXIT_SYSCALL, pc + 4);
        *end = true;
        break;
    case A64_MRS_ID:
        stub_ref(e, MD_EXIT_SYSREG, pc);
        *end = true;
        break;
    case A64_UNDEFINED:
        stub_ref(e, MD_EXIT_UNDEFINED, pc);
        *end = true;
        break;
    }
}

static uint64_t translate_locked(uint64_t guest_pc) {
    uint64_t found = map_find(guest_pc);
    if (found) return found;
    emitter *e = calloc(1, sizeof(*e));
    if (!e) abort();
    e->start_rx = rx_now();
    e->guest_pc = guest_pc;
    emit_check_entry(e);
    put(e, 0xa8c147f0u);  // prologue: ldp x16, x17, [sp], #16
    e->stubs[e->nstubs++] = (typeof(e->stubs[0])){UINT32_MAX, MD_EXIT_LOOKUP, guest_pc};
    uint64_t pc = guest_pc;
    bool end = false;
    for (unsigned count = 0; !end; count++) {
        if (count == MAX_BLOCK_INSNS) {
            stub_ref(e, MD_EXIT_LOOKUP, pc);
            break;
        }
        uint32_t w = *(const uint32_t *)(uintptr_t)pc;
        translate_insn(e, pc, w, &end);
        pc += 4;
    }
    finish_block(e);
    uint64_t entry = e->start_rx + CHECK_WORDS * 4, self_stub = e->self_stub;
    used += ((size_t)e->n * 4 + 15) & ~(size_t)15;
    md_host_jit_flush((void *)(uintptr_t)e->start_rx, (size_t)e->n * 4);
    free(e);
    map_insert(guest_pc, entry);
    md_stats.blocks_translated++;
    if (block_order_len == block_order_cap) {
        size_t cap = block_order_cap ? block_order_cap * 2 : 4096;
        void *grown = realloc(block_order, cap * sizeof(*block_order));
        if (grown) { block_order = grown; block_order_cap = cap; }
    }
    if (block_order_len < block_order_cap) {
        block_order[block_order_len].rx = entry;
        block_order[block_order_len].guest_pc = guest_pc;
        block_order_len++;
    }
    uint64_t page_mask = ~(uint64_t)(md_host_page_size() - 1);
    for (uint64_t page = guest_pc & page_mask; page <= ((pc - 4) & page_mask); page += md_host_page_size()) {
        struct page_block *b = malloc(sizeof(*b));
        if (b) {
            *b = (struct page_block){page, guest_pc, entry, self_stub, page_index[page_bucket(page)]};
            page_index[page_bucket(page)] = b;
        }
        if (md_on_translated_page) md_on_translated_page(page);
    }
    return entry;
}

void *md_translate(uint64_t guest_pc) {
    pthread_mutex_lock(&cache_lock);
    if (needs_reset_locked()) {
        pthread_mutex_unlock(&cache_lock);
        safepoint_reset();
        pthread_mutex_lock(&cache_lock);
    }
    uint64_t entry = translate_locked(guest_pc);
    pthread_mutex_unlock(&cache_lock);
    return (void *)(uintptr_t)entry;
}

bool md_chain(uint64_t rec_rx, uint64_t guest_target, uint64_t gen) {
    pthread_mutex_lock(&cache_lock);
    // The record belongs to the generation the thread ran in; after a reset its memory holds other code.
    if (gen != generation || needs_reset_locked()) { pthread_mutex_unlock(&cache_lock); return false; }
    const uint64_t *rec = (const uint64_t *)(uintptr_t)rec_rx;
    uint64_t site = rec[3], source = rec[4];
    uint64_t entry = translate_locked(guest_target);
    bool ok = false;
    if (site) {
        // Backward branches go through the check entry, so a loop can be asked to leave.
        uint64_t body = guest_target <= source ? entry - CHECK_WORDS * 4 : entry + 4;
        int64_t off = (int64_t)(body - site);
        if (off > -(1ll << 27) && off < (1ll << 27)) {
            __atomic_store_n((uint32_t *)rw_of(site), b_to(site, body), __ATOMIC_RELEASE);
            md_host_jit_flush((void *)(uintptr_t)site, 4);
            md_stats.chains++;
            ok = true;
        }
    }
    pthread_mutex_unlock(&cache_lock);
    return ok;
}

static void retire_locked(uint64_t guest_pc, uint64_t entry, uint64_t self_stub) {
    // Chained jumps enter at the body: send them to the block's own exit so they retranslate.
    uint64_t body = entry + 4;
    __atomic_store_n((uint32_t *)rw_of(body), b_to(body, self_stub), __ATOMIC_RELEASE);
    md_host_jit_flush((void *)(uintptr_t)body, 4);
    size_t mask = ((size_t)1 << MAP_BITS) - 1;
    for (size_t i = (guest_pc >> 2) & mask; block_map[i].guest_pc; i = (i + 1) & mask) {
        if (block_map[i].guest_pc == guest_pc && block_map[i].entry == entry) {
            block_map[i].guest_pc = TOMBSTONE;
            block_count--;
            tombstones++;
            break;
        }
    }
    struct md_lookup_entry *slot = &md_lookup_table[(guest_pc >> 2) & 4095];
    if (__atomic_load_n(&slot->entry, __ATOMIC_ACQUIRE) == entry) __atomic_store_n(&slot->guest_pc, 0, __ATOMIC_RELEASE);
}

void md_cache_invalidate_page(uint64_t page) {
    pthread_mutex_lock(&cache_lock);
    for (struct page_block **at = &page_index[page_bucket(page)]; *at;) {
        struct page_block *b = *at;
        if (b->page != page) { at = &b->next; continue; }
        *at = b->next;
        if (map_find(b->guest_pc) == b->entry) retire_locked(b->guest_pc, b->entry, b->self_stub);
        free(b);
    }
    pthread_mutex_unlock(&cache_lock);
}

bool md_cache_contains(uint64_t host_pc) {
    uint64_t base = (uint64_t)(uintptr_t)jit.rx;
    return host_pc >= base && host_pc < base + jit.size;
}

uint64_t md_cache_guest_pc(uint64_t host_pc) {
    // Called from the fault handler: no lock, a concurrent append only adds later blocks.
    size_t lo = 0, hi = block_order_len;
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (block_order[mid].rx <= host_pc) lo = mid; else hi = mid;
    }
    return block_order_len ? block_order[lo].guest_pc : 0;
}
