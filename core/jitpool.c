// FEX's code memory, given by the layer (jitpool.h).
#include "jitpool.h"
#include "family.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "profile.h"
#include "translate.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

enum { MODE_OFF = 0, MODE_ALLOCATES = 1, MODE_NATIVE = 3 };  // the bits FEX reads: 1 allocates, 2 runs natively
// The thunks take the region's first chunks: one for each of FEX's functions and of the host libraries' functions its
// code calls (an OpenGL thunk library alone has hundreds).
enum { CHUNK = 64 * 1024, MAX_ALLOCS = 1024, THUNK_SIZE = 64, THUNK_CHUNKS = 4, MAX_THUNKS = THUNK_CHUNKS * CHUNK / THUNK_SIZE };
// Per-thread 3-instruction resume trampolines (ldr x1, [x0,#8]; ldr x0, [x0,#0]; b target) live in dedicated chunks
// spaced by 256 MiB - 2 chunks so FEX's 192 MiB code buffers fit contiguously while every address in the pool stays
// within +-128 MiB of either the preceding or following trampoline chunk (direct ARM64 B reach).
enum {
    MAX_TRAMP_CHUNKS = 8,
    TRAMP_SLOT_SIZE = 64,
    MAX_TRAMP_SLOTS = CHUNK / TRAMP_SLOT_SIZE,
    TRAMP_STRIDE = (256u << 20) / CHUNK - 2,
};

uint64_t pinguin_native_lo, pinguin_native_hi;
// The exit a thread takes when it leaves FEX's code with every register saved (the host fault and kick handlers).
uint64_t pinguin_native_rec[REC_SIZE / 8] = {0, PINGUIN_EXIT_NATIVE, ~0ull, 0, 0};
void pinguin_native_fault_counted(void) { atomic_fetch_add(&pinguin_stats.native_faults, 1); }

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int mode = -1;
static pinguin_jit_region region;  // rx: where code runs (and the guest reads it); rw: where it is written
static uint8_t *used;         // one byte per CHUNK of the region
// One byte per CHUNK: free, with its pages given back to the system since it was last used. On iOS the debugger writes
// every page of the region to authorise it, so a chunk FEX never took counts as written too until it is given back.
static uint8_t *given_back;
// One bit per page (pinguin_host_page_size) of each chunk given back: the page held something then. Taken again, such a
// page that holds nothing was taken back by the system meanwhile, under memory pressure on iOS (at once on Linux, where
// the pages are punched out). Whether code written there still runs once the debugger has gone shows on the device.
static uint16_t *held;
static uint64_t taken_back, taken_first;  // bytes of such pages written again since, and where the first was
static bool taken_told;
static int discards = -1;     // whether the host gives free chunks back: -1 until it says (pinguin_host_jit_can_discard)
static char discards_why[200];
static bool discards_told, waiting_told, waiting_untold;
static size_t nchunks;
static size_t tramp_chunks[MAX_TRAMP_CHUNKS];
static size_t ntramp_chunks;
static uint8_t tramp_used[MAX_TRAMP_SLOTS];
static struct alloc { struct pinguin_proc *p; uint64_t rx, size; } allocs[MAX_ALLOCS];
static size_t nallocs;
static uint64_t in_use, peak, refused;
static atomic_uint_fast64_t given, returned;
static struct { uint64_t target, rx; } thunks[MAX_THUNKS];  // the region's first chunks
static size_t nthunks;

static void *kicker(void *unused);

static int read_mode(void) {
    const char *v = getenv("PINGUIN_NATIVE_FEX_JIT");
    if (v && !strcmp(v, "dual")) return MODE_ALLOCATES;
    if (v && !strcmp(v, "native")) return MODE_NATIVE;
    return MODE_OFF;
}

static uint64_t rx_base(void) { return (uint64_t)(uintptr_t)region.rx; }
static int64_t delta(void) { return (int64_t)((uintptr_t)region.rw - (uintptr_t)region.rx); }

static size_t pool_size(void) {
    const char *mb = getenv("PINGUIN_NATIVE_FEX_JIT_MB");
    size_t size = (size_t)(mb ? strtoull(mb, NULL, 0) : 256) << 20;
    return (size + CHUNK - 1) / CHUNK * CHUNK;
}

size_t pinguin_jit_pool_bytes(void) {
    pthread_mutex_lock(&lock);
    if (mode < 0) mode = read_mode();
    size_t size = mode == MODE_NATIVE ? pool_size() : 0;
    pthread_mutex_unlock(&lock);
    return size;
}

void pinguin_jit_adopt(const pinguin_jit_region *r) {
    pthread_mutex_lock(&lock);
    if (!(used = calloc(r->size / CHUNK, 1))) {
        mode = MODE_OFF;
        pthread_mutex_unlock(&lock);
        return;
    }
    given_back = calloc(r->size / CHUNK, 1);  // without it, free chunks keep their pages
    held = calloc(r->size / CHUNK, sizeof(*held));  // without it, pages taken back go uncounted
    region = *r;
    nchunks = r->size / CHUNK;
    memset(used, 1, THUNK_CHUNKS);  // thunks
    size_t tcount = 0;
    if (nchunks > THUNK_CHUNKS) {
        size_t c = THUNK_CHUNKS;
        while (tcount < MAX_TRAMP_CHUNKS) {
            used[c] = 1;
            tramp_chunks[tcount++] = c;
            if (nchunks - 1 - c <= (128u << 20) / CHUNK - 2) break;
            size_t next = c + TRAMP_STRIDE;
            if (next >= nchunks) next = nchunks - 1;
            if (next == c) break;
            c = next;
        }
    }
    __atomic_store_n(&ntramp_chunks, tcount, __ATOMIC_RELEASE);
    pinguin_native_lo = rx_base();
    __atomic_store_n(&pinguin_native_hi, rx_base() + r->size, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
    pinguin_jit_start_kicker();
}

static int alloc_resume_slot(void) {
    pthread_mutex_lock(&lock);
    int slot = -1;
    for (int i = 0; i < MAX_TRAMP_SLOTS; i++) {
        if (!tramp_used[i]) { tramp_used[i] = 1; slot = i; break; }
    }
    if (slot >= 0) {
        size_t n = __atomic_load_n(&ntramp_chunks, __ATOMIC_RELAXED);
        for (size_t k = 0; k < n; k++) {
            size_t off = tramp_chunks[k] * CHUNK + (size_t)slot * TRAMP_SLOT_SIZE;
            uint32_t *w = (uint32_t *)((uint8_t *)region.rw + off);
            w[0] = 0xf9400401u;  // ldr x1, [x0, #8]
            w[1] = 0xf9400000u;  // ldr x0, [x0, #0]
            w[2] = 0xd4200000u;  // brk #0 (overwritten before each resume)
        }
    }
    pthread_mutex_unlock(&lock);
    return slot;
}

void pinguin_jit_release_resume_slot(int slot) {
    if (slot < 0 || slot >= MAX_TRAMP_SLOTS) return;
    pthread_mutex_lock(&lock);
    tramp_used[slot] = 0;
    pthread_mutex_unlock(&lock);
}

void *pinguin_jit_prepare_resume(pinguin_ctx *ctx) {
    if (!ctx || !ctx->thread || (ctx->pc & 3)) return NULL;
    size_t n = __atomic_load_n(&ntramp_chunks, __ATOMIC_ACQUIRE);
    if (!n) return NULL;
    int slot = ctx->thread->resume_slot;
    if (slot < 0) {
        slot = alloc_resume_slot();
        if (slot < 0) return NULL;
        ctx->thread->resume_slot = slot;
    }
    uint64_t lo = pinguin_native_lo;
    for (size_t k = 0; k < n; k++) {
        size_t off = tramp_chunks[k] * CHUNK + (size_t)slot * TRAMP_SLOT_SIZE;
        uint64_t rx = lo + off;
        int64_t delta = (int64_t)ctx->pc - (int64_t)(rx + 8);
        if (delta < -(1ll << 27) || delta >= (1ll << 27)) continue;
        uint32_t *w = (uint32_t *)((uint8_t *)region.rw + off);
        w[2] = 0x14000000u | (((uint32_t)((uint64_t)delta >> 2)) & 0x03ffffffu);
        pinguin_host_jit_flush((void *)(uintptr_t)rx, 16);
        return (void *)(uintptr_t)rx;
    }
    return NULL;
}

bool pinguin_jit_in_trampoline(uint64_t pc) {
    uint64_t lo = pinguin_native_lo;
    if (!lo || pc < lo) return false;
    size_t n = __atomic_load_n(&ntramp_chunks, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < n; i++) {
        uint64_t base = lo + (uint64_t)tramp_chunks[i] * CHUNK;
        if (pc - base < CHUNK) return true;
    }
    return false;
}

void pinguin_jit_written(uint64_t addr, size_t len) {
    uint64_t hi = __atomic_load_n(&pinguin_native_hi, __ATOMIC_ACQUIRE);
    if (!hi) return;
    uint64_t rw = (uint64_t)((int64_t)pinguin_native_lo + delta()), size = hi - pinguin_native_lo;
    if (addr - rw < size) pinguin_host_jit_flush((void *)(uintptr_t)(addr - rw + pinguin_native_lo), len);
    else if (addr - pinguin_native_lo < size) pinguin_host_jit_flush((void *)(uintptr_t)addr, len);
}

void pinguin_jit_exchanged(uint64_t addr, size_t len) {
    pinguin_jit_written(addr, len);
#ifdef __linux__
    // qemu-user, which runs the PC's tests, keeps its translations of code it ran until the pages it ran it from change
    // protection. It sees no write through the other view of a pool laid out as iOS's (PINGUIN_NATIVE_JIT_DUAL) and
    // ignores the instruction cache flush, so a member would run code the member before it left at the same
    // addresses. Taking execution away from those pages for a moment makes it translate them again. No thread of the
    // family runs during a switch.
    uint64_t hi = __atomic_load_n(&pinguin_native_hi, __ATOMIC_ACQUIRE);
    if (!hi || !delta() || !len) return;
    uint64_t rw = (uint64_t)((int64_t)pinguin_native_lo + delta()), size = hi - pinguin_native_lo;
    if (addr - rw >= size) return;
    uint64_t page = (uint64_t)getpagesize(), at = addr - rw + pinguin_native_lo;
    uint64_t from = at & ~(page - 1), to = (at + len + page - 1) & ~(page - 1);
    mprotect((void *)(uintptr_t)from, to - from, PROT_READ);
    mprotect((void *)(uintptr_t)from, to - from, PROT_READ | PROT_EXEC);
#endif
}

static void take_chunks(size_t at, size_t n);

bool pinguin_jit_probe_take(uint64_t rx[2], uint64_t rw[2], uint64_t *len) {
    pthread_mutex_lock(&lock);
    if (mode < 0) mode = read_mode();
    size_t first = nchunks, last = nchunks;
    for (size_t i = 0; mode == MODE_NATIVE && region.size && used && i < nchunks && first == nchunks; i++)
        if (!used[i]) first = i;
    for (size_t i = nchunks; mode == MODE_NATIVE && region.size && used && i-- > first + 1 && last == nchunks;)
        if (!used[i]) last = i;
    bool ok = first < nchunks && last < nchunks;
    if (ok) {
        // Through take_chunks: a chunk given back to the system is made ready to be written again first.
        take_chunks(first, 1);
        take_chunks(last, 1);
        rx[0] = rx_base() + (uint64_t)first * CHUNK;
        rx[1] = rx_base() + (uint64_t)last * CHUNK;
        rw[0] = (uint64_t)((int64_t)rx[0] + delta());
        rw[1] = (uint64_t)((int64_t)rx[1] + delta());
        *len = CHUNK;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void pinguin_jit_probe_give_back(const uint64_t rx[2]) {
    pthread_mutex_lock(&lock);
    for (int k = 0; k < 2; k++) used[(rx[k] - rx_base()) / CHUNK] = 0;
    pthread_mutex_unlock(&lock);
}

bool pinguin_jit_return_site(uint64_t pc) {
    if (!pinguin_jit_native(pc) || pc - 4 < pinguin_native_lo) return false;
    uint32_t w = *(const uint32_t *)(uintptr_t)(pc - 4);
    return (w & 0xfc000000u) == 0x94000000u || (w & 0xfffffc1fu) == 0xd63f0000u;  // bl, blr
}

bool pinguin_jit_pool_page(uint64_t addr) {
    if (!region.size) return false;
    uint64_t rx = rx_base(), rw = (uint64_t)(uintptr_t)region.rw;
    return addr - rx < region.size || addr - rw < region.size;
}

bool pinguin_jit_offset(uint64_t addr, uint64_t *offset, uint64_t *size) {
    // Asked with a process's lock held, and this lock comes first elsewhere (pinguin_jit_compiler_report): never wait.
    if (!pinguin_jit_pool_page(addr) || pthread_mutex_trylock(&lock)) return false;
    size_t i = 0;
    while (i < nallocs && addr - allocs[i].rx >= allocs[i].size) i++;
    bool found = i < nallocs;
    if (found) *offset = addr - allocs[i].rx, *size = allocs[i].size;
    pthread_mutex_unlock(&lock);
    return found;
}

bool pinguin_jit_describe(uint64_t addr, char *out, size_t cap) {
    if (!pinguin_jit_pool_page(addr)) return false;
    pthread_mutex_lock(&lock);
    size_t i = 0;
    while (i < nallocs && addr - allocs[i].rx >= allocs[i].size) i++;
    if (i < nallocs)
        snprintf(out, cap, "FEX code of pid %d, +0x%llx of a %llu KiB allocation", allocs[i].p ? allocs[i].p->pid : 0,
                 (unsigned long long)(addr - allocs[i].rx), (unsigned long long)(allocs[i].size >> 10));
    else snprintf(out, cap, "FEX code memory, in no allocation");
    pthread_mutex_unlock(&lock);
    return true;
}

// Under the lock: the region exists, or the mode is off for good.
static bool ready(struct pinguin_proc *p) {
    static bool told;
    if (mode < 0) mode = read_mode();
    if (mode == MODE_OFF) return false;
    if (!region.size && mode == MODE_NATIVE) {
        // pinguin_cache_init sets it aside; without it the memory would not be executable on iOS.
        pinguin_log(p, "FEX code memory: none was set aside at start; FEX allocates its own");
        mode = MODE_OFF;
        return false;
    }
    if (!region.size) {
        size_t size = pool_size();
        int r = pinguin_host_jit_alias(size, &region);
        if (r || !(used = calloc(size / CHUNK, 1))) {
            pinguin_log(p, "FEX code memory: %zu MiB could not be reserved (%d); FEX allocates its own", size >> 20, r);
            mode = MODE_OFF;
            region.size = 0;
            return false;
        }
        nchunks = size / CHUNK;
        given_back = calloc(nchunks, 1);
        held = calloc(nchunks, sizeof(*held));
    }
    if (!told) {
        told = true;
        pinguin_log(p, "FEX code memory: %zu MiB, written %+lld bytes from where it runs%s", region.size >> 20,
               (long long)delta(), mode == MODE_NATIVE ? ", run as it is" : "");
    }
    return true;
}

static long query(pinguin_ctx *ctx, uint64_t out) {
    struct pinguin_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&lock);
    bool on = ready(p);
    pthread_mutex_unlock(&lock);
    if (!on) return -PINGUIN_ENOSYS;
    if (!pinguin_mm_readable(p, out, 8)) return -PINGUIN_EFAULT;
    *(int64_t *)(uintptr_t)out = delta();
    return mode;
}

// What forks share of FEX's code memory (chunks), how many hold code buffers, and each one's cap (fork_share).
struct fork_share { size_t forks, budget, cap; };

// Each allocation, growth and return of FEX's code memory, with its owner: a fault outside FEX's known code can then
// be placed in a buffer given back, grown or another process's. Rare events (a few per process); capped all the same.
// For a fork, share is what it may hold: the device shows each fork's cap.
static void note_share(struct pinguin_proc *p, const char *what, uint64_t rx, uint64_t size,
                       const struct fork_share *share) {
    static atomic_int noted;
    int n = atomic_fetch_add(&noted, 1);
    if (n < 256 && share)
        pinguin_log(p, "FEX code memory: pid %d %s 0x%llx, %llu KiB; a fork: up to %llu MiB, %zu forks sharing "
                    "%llu MiB",
                    p ? p->pid : 0, what, (unsigned long long)rx, (unsigned long long)(size >> 10),
                    (unsigned long long)(share->cap * CHUNK >> 20), share->forks,
                    (unsigned long long)(share->budget * CHUNK >> 20));
    else if (n < 256)
        pinguin_log(p, "FEX code memory: pid %d %s 0x%llx, %llu KiB", p ? p->pid : 0, what, (unsigned long long)rx,
                    (unsigned long long)(size >> 10));
    else if (n == 256)
        pinguin_log(p, "FEX code memory: further allocations are not reported");
}

static void note(struct pinguin_proc *p, const char *what, uint64_t rx, uint64_t size) {
    note_share(p, what, rx, size, NULL);
}

static void record(struct pinguin_proc *p, uint64_t rx, uint64_t size) {
    if (!delta()) {
        pinguin_mm_record_pool(p, rx, rx + size, PINGUIN_PROT_READ | PINGUIN_PROT_WRITE | PINGUIN_PROT_EXEC);
        return;
    }
    pinguin_mm_record_pool(p, rx, rx + size, PINGUIN_PROT_READ | PINGUIN_PROT_EXEC);
    pinguin_mm_record_pool(p, (uint64_t)((int64_t)rx + delta()), (uint64_t)((int64_t)rx + delta()) + size,
                      PINGUIN_PROT_READ | PINGUIN_PROT_WRITE);
}

static void forget(struct pinguin_proc *p, uint64_t rx, uint64_t size) {
    pinguin_mm_forget_pool(p, rx, rx + size);
    if (delta()) pinguin_mm_forget_pool(p, (uint64_t)((int64_t)rx + delta()), (uint64_t)((int64_t)rx + delta()) + size);
}

// ---- who gives way when the pool is short ----

// A process forked without exec (a renderer, a helper) shares with the other such forks what the programs that exec'd
// leave of the pool: the buffers they hold and the room they may need to double their largest (roots_growth). Each
// fork may hold its share, by how many forks hold code memory, or else what all their buffers leave less one share
// kept for a fork to come (FEX holds a buffer it replaces until its next compile), in steps of 4 MiB and never under
// 4 MiB. Its first buffer is 4 MiB, which FEX then grows in place, and every buffer it takes or grows is held to that
// again: a fork that grew while the pool was free comes down at its next buffer once others need the room. FEX asks
// again for half when refused, down to 4 MiB (code-cache-192.patch). On an iPhone, Garry's Mod's game held 128 MiB of
// 272, a renderer that grew first 64, two idle forks 16 each, and the renderers started later 4 to 12 MiB, which FEX
// replaced, throwing their code away, every 0.3 to 1 s.
enum { FORK_STEP_CHUNKS = (4u << 20) / CHUNK, FEX_MAX_CHUNKS = (192u << 20) / CHUNK };

// Under the lock: what the programs that exec'd may still ask to double their largest buffer in place, each up to
// FEX's largest.
static size_t roots_growth(void) {
    struct pinguin_proc *seen[MAX_ALLOCS];
    size_t largest[MAX_ALLOCS], n = 0, sum = 0;
    for (size_t i = 0; i < nallocs; i++) {
        struct pinguin_proc *q = allocs[i].p;
        if (!q || q->forked_no_exec) continue;
        size_t k = 0, size = allocs[i].size / CHUNK;
        while (k < n && seen[k] != q) k++;
        if (k == n) { seen[n] = q; largest[n++] = 0; }
        if (size > largest[k]) largest[k] = size;
    }
    for (size_t k = 0; k < n; k++)
        if (largest[k] < FEX_MAX_CHUNKS)
            sum += largest[k] < FEX_MAX_CHUNKS - largest[k] ? largest[k] : FEX_MAX_CHUNKS - largest[k];
    return sum;
}

// Under the lock: the share of p, a fork, for a new buffer, or for the one at `grown` to grow in place; and whether it
// holds no code buffer of its own yet (FEX's dispatchers, up to 1 MiB, are none).
static struct fork_share fork_share(const struct pinguin_proc *p, uint64_t grown, bool *first) {
    const struct pinguin_proc *seen[MAX_ALLOCS];
    size_t n = 0, held = THUNK_CHUNKS, others = 0;
    bool own = false;
    for (size_t i = 0; i < nallocs; i++) {
        const struct pinguin_proc *q = allocs[i].p;
        size_t size = allocs[i].size / CHUNK;
        if (!q || !q->forked_no_exec || size <= 16) {
            held += size;  // the programs that exec'd, and every dispatcher
            continue;
        }
        own |= q == p;
        if (allocs[i].rx != grown) others += size;  // p's too: FEX keeps a buffer it replaces a while
        size_t k = 0;
        while (k < n && seen[k] != q) k++;
        if (k == n) seen[n++] = q;
    }
    if (!own) n++;  // p, about to take its first
    if (first) *first = !own;
    size_t reserved = held + roots_growth();
    struct fork_share share = {n, reserved < nchunks ? nchunks - reserved : 0, 0};
    size_t fair = share.budget / n, left = share.budget > others + fair ? share.budget - others - fair : 0;
    share.cap = (fair > left ? fair : left) / FORK_STEP_CHUNKS * FORK_STEP_CHUNKS;
    if (share.cap < FORK_STEP_CHUNKS) share.cap = FORK_STEP_CHUNKS;
    return share;
}

// Under the lock: whether p, forked without exec, may not have a buffer of `size` chunks, new or the one at `grown`
// grown; *cap, what it may have.
static bool capped(const struct pinguin_proc *p, size_t size, uint64_t grown, size_t *cap) {
    if (!p->forked_no_exec) return false;
    bool first = false;
    struct fork_share share = fork_share(p, grown, &first);
    *cap = first ? FORK_STEP_CHUNKS : share.cap;
    return size > *cap;
}

// Under the lock: the chunks a buffer of `want` for p may grow to in place where it goes: twice its size, as FEX
// doubles a buffer that fills, and for a fork its whole share.
static size_t fork_room(const struct pinguin_proc *p, size_t want) {
    size_t room = 2 * want;
    if (p->forked_no_exec) {
        struct fork_share share = fork_share(p, 0, NULL);
        if (share.cap > room) room = share.cap;
    }
    if (room > FEX_MAX_CHUNKS) room = FEX_MAX_CHUNKS;
    return room > want ? room : want;
}

static atomic_ullong kept_to_cap;

static void kept_small(struct pinguin_proc *p, uint64_t len, size_t cap) {
    unsigned long long n = atomic_fetch_add(&kept_to_cap, 1);
    if (n < 16 || (n & (n - 1)) == 0) {
        pthread_mutex_lock(&lock);
        struct fork_share share = fork_share(p, 0, NULL);
        pthread_mutex_unlock(&lock);
        pinguin_log(p, "FEX code memory: pid %d, forked without exec, held to %llu MiB (asked %llu KiB): %zu forks "
                    "share "
                    "%llu MiB beside what the programs that exec'd hold and may need to double (%llu refusals so far)",
                    p->pid, (unsigned long long)(cap * CHUNK >> 20), (unsigned long long)(len >> 10), share.forks,
                    (unsigned long long)(share.budget * CHUNK >> 20), n + 1);
    }
}

// Under the lock: the room the program that exec'd with the largest buffer may need to grow it in place, from that
// buffer's end up to FEX's largest from its start: [*from, *to), and what doubling it needs there. False: no such one.
static bool main_room(size_t *start, size_t *from, size_t *to, size_t *need) {
    size_t at = SIZE_MAX, size = 0;
    for (size_t i = 0; i < nallocs; i++) {
        const struct pinguin_proc *q = allocs[i].p;
        if (q && !q->forked_no_exec && allocs[i].size / CHUNK > size) {
            size = allocs[i].size / CHUNK;
            at = (allocs[i].rx - rx_base()) / CHUNK;
        }
    }
    if (at == SIZE_MAX) return false;
    *start = at;
    *from = at + size;
    *to = at + FEX_MAX_CHUNKS < nchunks ? at + FEX_MAX_CHUNKS : nchunks;
    *need = *to > *from ? (size < *to - *from ? size : *to - *from) : 0;
    return true;
}

// Under the lock: where a code buffer of `want` chunks goes for p, leaving room for buffers to grow in place (FEX
// doubles them; growing elsewhere holds the old buffer and the new one at once). Most of all, the room of the program
// that exec'd with the largest buffer (main_room): a process forked without exec takes the highest place outside it
// that leaves it room to double, or else the highest one, or one inside that still lets that program double (or the
// highest inside, where it could not double anyway); another program that exec'd, the lowest place outside it. The
// rest goes into the largest free run, at its start, or its middle where it follows a buffer, which keeps half of it.
// On an iPhone, Garry's Mod's game could not grow past 84 MiB, a buffer having been put right after its own.
static bool place(const struct pinguin_proc *p, size_t want, size_t grow, size_t *at) {
    size_t main_at = 0, from = 0, to = 0, need = 0;
    bool room = main_room(&main_at, &from, &to, &need), mine = false;
    for (size_t i = 0; room && i < nallocs && !mine; i++)
        mine = allocs[i].p == p && (allocs[i].rx - rx_base()) / CHUNK == main_at;
    // The free run right after that program's buffer: shorter than what doubling needs, it cannot double anyway.
    size_t avail = 0;
    while (room && from + avail < nchunks && !used[from + avail]) avail++;
    size_t largest = 0, largest_at = 0, high = 0, low = SIZE_MAX, inside = 0, roomy = 0;
    bool high_ok = false, low_ok = false, inside_ok = false, roomy_ok = false;
    for (size_t i = 0; i < nchunks;) {
        if (used[i]) { i++; continue; }
        size_t j = i;
        while (j < nchunks && !used[j]) j++;
        if (j - i > largest) { largest = j - i; largest_at = i; }
        // Its parts outside the room [from, to), and inside it.
        size_t parts[2][2] = {{i, j}, {0, 0}};
        if (room) {
            parts[0][1] = j < from ? j : from;  // [i, min(j, from)): empty when the run starts in the room
            parts[1][0] = i > to ? i : to;      // [max(i, to), j): empty when it ends before the room does
            parts[1][1] = j;
        }
        for (int k = 0; k < 2; k++) {
            size_t a = parts[k][0], b = parts[k][1];
            if (b <= a || b - a < want) continue;
            if (!high_ok || b - want > high) { high = b - want; high_ok = true; }
            if (!low_ok || a < low) { low = a; low_ok = true; }
            // With room above it to grow in place (grow chunks in all), as a buffer at the very top could not.
            if (b - a >= grow && (!roomy_ok || b - grow > roomy)) { roomy = b - grow; roomy_ok = true; }
        }
        size_t a = room ? (i > from ? i : from) : 0, b = room ? (j < to ? j : to) : 0;
        if (room && b > a && b - a >= want && (b - want - from >= need || avail < need) &&
            (!inside_ok || b - want > inside)) {
            inside = b - want;
            inside_ok = true;
        }
        i = j;
    }
    if (p->forked_no_exec) {
        if (roomy_ok) *at = roomy;
        else if (high_ok) *at = high;
        else if (inside_ok) *at = inside;
        return roomy_ok || high_ok || inside_ok;
    }
    if (room && !mine && low_ok) {
        *at = low;
        return true;
    }
    if (largest < want) return false;
    bool follows = false;  // a code buffer ends where the run starts
    for (size_t i = 0; i < nallocs && !follows; i++) follows = (allocs[i].rx - rx_base() + allocs[i].size) / CHUNK == largest_at;
    *at = follows ? largest_at + (largest - want) / 2 : largest_at;
    return true;
}

static uint8_t *rw_at(size_t chunk) { return (uint8_t *)region.rw + chunk * CHUNK; }
static uint8_t *rx_at(size_t chunk) { return (uint8_t *)region.rx + chunk * CHUNK; }

// The pages of chunk i that are in memory or compressed and hold something, one bit each: where FEX wrote code, its
// first bytes are not all zero. A page out of memory is not read.
static uint16_t holding(size_t i) {
    size_t page = pinguin_host_page_size(), n = CHUNK / page;
    unsigned char present[16];
    if (n > 16 || pinguin_host_page_presence(rw_at(i), CHUNK, present)) return 0;
    uint16_t bits = 0;
    for (size_t k = 0; k < n; k++) {
        const volatile uint64_t *w = (const volatile uint64_t *)(rw_at(i) + k * page);
        if (present[k] && (w[0] | w[1])) bits |= (uint16_t)(1u << k);
    }
    return bits;
}

// Under the lock: the pages of every free chunk go back to the system, before any of them can be taken again (who
// takes one writes new code there). The host first says whether it can, trying on the highest free chunk; until it
// knows, nothing is given back.
static void give_back_free(void) {
    if (!given_back || !discards) return;
    if (discards < 0) {
        size_t probe = nchunks;
        while (probe-- > 0 && used[probe]) {}
        if (probe >= nchunks) return;
        int r = pinguin_host_jit_can_discard(rw_at(probe), rx_at(probe), CHUNK, discards_why, sizeof(discards_why));
        if (!r) {
            if (!waiting_told) waiting_told = waiting_untold = true;
            return;
        }
        discards = r > 0;
        waiting_untold = false;
        if (!discards) return;
    }
    for (size_t i = 0; i < nchunks;) {
        if (used[i] || given_back[i]) { i++; continue; }
        size_t start = i;
        while (i < nchunks && !used[i] && !given_back[i]) i++;
        for (size_t k = start; held && k < i; k++) held[k] = holding(k);
        if (pinguin_host_jit_discard(rw_at(start), rx_at(start), (i - start) * CHUNK)) {
            snprintf(discards_why, sizeof(discards_why), "giving back %zu KiB at 0x%llx failed", (i - start) * CHUNK >> 10,
                     (unsigned long long)(uintptr_t)rx_at(start));
            discards = 0;
            discards_told = false;
            return;
        }
        memset(given_back + start, 1, i - start);
    }
}

// Under the lock: chunks [at, at + n) are taken. Those given back are made ready to be written again.
static void take_chunks(size_t at, size_t n) {
    memset(used + at, 1, n);
    for (size_t i = at; given_back && i < at + n;) {
        if (!given_back[i]) { i++; continue; }
        size_t start = i;
        while (i < at + n && given_back[i]) i++;
        for (size_t k = start; held && k < i; k++) {
            uint16_t gone = held[k] & (uint16_t)~holding(k);
            if (gone && !taken_back) taken_first = (uint64_t)(uintptr_t)rx_at(k);
            taken_back += (uint64_t)__builtin_popcount(gone) * pinguin_host_page_size();
            held[k] = 0;
        }
        pinguin_host_jit_reuse(rw_at(start), rx_at(start), (i - start) * CHUNK);
        memset(given_back + start, 0, i - start);
    }
}

// What the host said about giving free chunks back, outside the lock: the first time it could not tell yet, and its
// answer (again if giving back stopped).
static void tell_discards(struct pinguin_proc *p) {
    char line[sizeof(discards_why)];
    int on = -1;
    bool waiting = false;
    uint64_t taken = 0, first = 0;
    pthread_mutex_lock(&lock);
    if (taken_back && !taken_told) {
        taken_told = true;
        taken = taken_back;
        first = taken_first;
    }
    if (discards >= 0 && !discards_told) {
        discards_told = true;
        on = discards;
        memcpy(line, discards_why, sizeof(line));
    } else if (waiting_untold) {
        waiting_untold = false;
        waiting = true;
        memcpy(line, discards_why, sizeof(line));
    }
    pthread_mutex_unlock(&lock);
    if (on >= 0)
        pinguin_log(p, "FEX code memory: free chunks %s (%s)", on ? "go back to the system" : "stay written", line);
    else if (waiting)
        pinguin_log(p, "FEX code memory: free chunks stay written until the host can tell whether to give them back (%s)",
                    line);
    if (taken)
        pinguin_log(p, "FEX code memory: code is written again in pages the system took back, first at 0x%llx (%llu KiB)",
                    (unsigned long long)first, (unsigned long long)(taken >> 10));
}

// Under the lock: bytes of the free chunks still held in written pages (pinguin_host_written_bytes).
static uint64_t written_while_free(void) {
    uint64_t bytes = 0;
    for (size_t i = 0; i < nchunks;) {
        if (used[i]) { i++; continue; }
        size_t start = i;
        while (i < nchunks && !used[i]) i++;
        bytes += pinguin_host_written_bytes(rx_at(start), (i - start) * CHUNK);
    }
    return bytes;
}

static long allocate(pinguin_ctx *ctx, uint64_t len) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (!len || len > (1ull << 40)) return -PINGUIN_EINVAL;
    size_t want = (size_t)((len + CHUNK - 1) / CHUNK);
    pthread_mutex_lock(&lock);
    if (!ready(p) || nallocs == MAX_ALLOCS) { pthread_mutex_unlock(&lock); return -PINGUIN_ENOMEM; }
    give_back_free();
    size_t at = 0, run = 0, cap = 0;
    if (want <= 16) {
        // Place small allocations (FEX dispatchers, <= 1 MiB) from the top of the pool so they stay out of the main
        // contiguous code-buffer span and never block in-place buffer growth.
        for (size_t i = nchunks; i-- > 0 && run < want;) {
            if (used[i]) run = 0;
            else { run++; at = i; }
        }
    } else if (capped(p, want, 0, &cap)) {
        pthread_mutex_unlock(&lock);
        kept_small(p, len, cap);
        return -PINGUIN_ENOMEM;
    } else if (place(p, want, fork_room(p, want), &at)) {
        run = want;
    }
    if (run < want) {
        refused++;
        pthread_mutex_unlock(&lock);
        pinguin_log(p, "FEX code memory: no room for %llu KiB (%llu MiB in use)", (unsigned long long)(len >> 10),
               (unsigned long long)(in_use >> 20));
        return -PINGUIN_ENOMEM;
    }
    take_chunks(at, want);
    uint64_t rx = rx_base() + (uint64_t)at * CHUNK, size = (uint64_t)want * CHUNK;
    allocs[nallocs++] = (struct alloc){p, rx, size};
    in_use += size;
    if (in_use > peak) peak = in_use;
    bool fork = p->forked_no_exec && want > 16;
    struct fork_share share = fork ? fork_share(p, 0, NULL) : (struct fork_share){0};
    pthread_mutex_unlock(&lock);
    tell_discards(p);
    // Code buffers never run translations made from code a former owner of the range wrote.
    if (mode != MODE_NATIVE) pinguin_cache_invalidate_range(rx, rx + size);
    // Nor what the instruction cache still holds of that code: Linux cleans it for new executable memory, and FEX
    // counts on that, at least for its dispatcher.
    else pinguin_host_jit_flush((void *)(uintptr_t)rx, size);
    record(p, rx, size);
    atomic_fetch_add(&given, 1);
    note_share(p, "takes", rx, size, fork ? &share : NULL);
    return (long)rx;
}

// Under the lock: drops allocs[i] (the caller forgets its map entries when the process lives on).
static struct alloc take(size_t i) {
    struct alloc a = allocs[i];
    memset(used + (a.rx - rx_base()) / CHUNK, 0, a.size / CHUNK);
    in_use -= a.size;
    allocs[i] = allocs[--nallocs];
    return a;
}

static uint64_t written_at(uint64_t rx) { return (uint64_t)((int64_t)rx + delta()); }

// Code memory p no longer holds that heir, a member of p's family, still runs from its own copy: heir keeps it.
static void kept(struct pinguin_proc *p, const char *how, uint64_t rx, uint64_t size, struct pinguin_proc *heir) {
    pinguin_log(p, "FEX code memory: pid %d %s 0x%llx, %llu KiB, which pid %d of its family still runs and keeps",
                p->pid, how, (unsigned long long)rx, (unsigned long long)(size >> 10), heir->pid);
}

static long release(pinguin_ctx *ctx, uint64_t rx) {
    struct pinguin_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&lock);
    size_t i = 0;
    while (i < nallocs && allocs[i].rx != rx) i++;
    uint64_t size = i < nallocs ? allocs[i].size : 0;
    bool mine = i < nallocs && allocs[i].p == p;
    pthread_mutex_unlock(&lock);
    if (!size) return -PINGUIN_EINVAL;
    // In a family, p gives back its own bytes there: code memory another member still runs from its copy stays
    // that member's, and a fork child's copy of its parent's code memory is given back like the parent's own.
    struct pinguin_proc *heir = NULL;
    bool had = pinguin_family_pool_drop(p, written_at(rx), written_at(rx) + size, &heir);
    if (!mine && !had) return -PINGUIN_EINVAL;
    forget(p, rx, size);
    if (!mine) {
        note(p, "gives back its copy of", rx, size);
        return 0;
    }
    pthread_mutex_lock(&lock);
    for (i = 0; i < nallocs && !(allocs[i].p == p && allocs[i].rx == rx); i++) {}
    if (i == nallocs) { pthread_mutex_unlock(&lock); return 0; }
    if (heir) {
        allocs[i].p = heir;
        pthread_mutex_unlock(&lock);
        kept(p, "gives back", rx, size, heir);
        return 0;
    }
    struct alloc a = take(i);
    give_back_free();
    pthread_mutex_unlock(&lock);
    tell_discards(p);
    if (mode != MODE_NATIVE) pinguin_cache_invalidate_range(a.rx, a.rx + a.size);
    atomic_fetch_add(&returned, 1);
    note(p, "gives back", a.rx, a.size);
    return 0;
}

static long grow(pinguin_ctx *ctx, uint64_t rx, uint64_t new_len) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (!new_len || new_len > (1ull << 40)) return -PINGUIN_EINVAL;
    size_t want = (size_t)((new_len + CHUNK - 1) / CHUNK);
    pthread_mutex_lock(&lock);
    size_t i = 0;
    while (i < nallocs && !(allocs[i].p == p && allocs[i].rx == rx)) i++;
    if (i == nallocs) { pthread_mutex_unlock(&lock); return -PINGUIN_EINVAL; }
    size_t start = (size_t)((allocs[i].rx - rx_base()) / CHUNK);
    size_t cur = (size_t)(allocs[i].size / CHUNK);
    if (want <= cur) { pthread_mutex_unlock(&lock); return 0; }
    size_t cap = 0;
    if (capped(p, want, rx, &cap)) {
        pthread_mutex_unlock(&lock);
        kept_small(p, new_len, cap);
        return -PINGUIN_ENOMEM;
    }
    bool room = start + want <= nchunks;
    for (size_t c = start + cur; room && c < start + want; c++) room = !used[c];
    if (!room) {
        pthread_mutex_unlock(&lock);
        note(p, "could not grow (taken after it)", rx, (uint64_t)want * CHUNK);
        return -PINGUIN_ENOMEM;
    }
    size_t add_chunks = want - cur;
    uint64_t tail_rx = rx + allocs[i].size;
    uint64_t add_size = (uint64_t)add_chunks * CHUNK;
    take_chunks(start + cur, add_chunks);
    allocs[i].size += add_size;
    in_use += add_size;
    if (in_use > peak) peak = in_use;
    struct fork_share share = p->forked_no_exec ? fork_share(p, rx, NULL) : (struct fork_share){0};
    pthread_mutex_unlock(&lock);
    if (mode != MODE_NATIVE) pinguin_cache_invalidate_range(tail_rx, tail_rx + add_size);
    else pinguin_host_jit_flush((void *)(uintptr_t)tail_rx, add_size);
    record(p, tail_rx, add_size);
    note_share(p, "grows", rx, (uint64_t)want * CHUNK, p->forked_no_exec ? &share : NULL);
    return 0;
}

// ---- what FEX's compiler did: 0x4d46(4, &stats), 64-bit counters FEX only adds to (eight in version 1, ten from 2,
// twelve from 3: x86 PAUSE spins begun, and the time in those that ended) ----

enum { STAT_VERSION, STAT_COMPILED, STAT_COMPILE_NS, STAT_CODE_BYTES, STAT_REUSED, STAT_WRITE_FAULTS, STAT_CLEARS,
       STAT_LEFT_OLD, STAT_RECOMPILED, STAT_RECOMPILED_SAME, STAT_PAUSE_SPINS, STAT_PAUSE_SPIN_NS, STAT_WORDS_V1 = 8,
       STAT_WORDS_V2 = 10, STAT_WORDS = 12, MAX_COUNTED = 64 };
static struct counted {
    struct pinguin_proc *p;
    uint64_t addr, words, last[STAT_WORDS];
    uint64_t sample_before_ns, sample_clears;
    uint64_t compiled;  // STAT_COMPILED as last read: what the session counts while the counters cannot be read
} counted[MAX_COUNTED];
static size_t ncounted;
static uint64_t last_report_ns;
static atomic_bool trace_compiler;
// What processes that ended or exec'd counted since the last report (pinguin_jit_settle_proc): a program shorter than a
// report's interval had its x86 PAUSE spins in none.
static uint64_t carried[STAT_WORDS];
static bool carrying;

// Under p->lock: the counters FEX keeps at addr, words of them, as p has them wherever its memory is now (a family
// member's may be in its view aside while another member's is in place, core/family.c). With PINGUIN_FAMILY_WAIT it
// waits for the family's lock, which a caller holding this file's lock must not do (the family hands code memory over
// under its own lock and then takes this one): without, false while the family switches.
static bool read_counters(struct pinguin_proc *p, uint64_t addr, uint64_t words, uint64_t *v, unsigned flags) {
    if (!pinguin_mm_readable_locked(p, addr, words * 8)) return false;
    int r = pinguin_family_copy(p, addr, v, words * 8, flags | PINGUIN_FAMILY_CHECK);
    if (r != -2) return r == 1;
    for (uint64_t k = 0; k < words; k++) v[k] = __atomic_load_n(&((const uint64_t *)(uintptr_t)addr)[k], __ATOMIC_RELAXED);
    return true;
}

static uint64_t monotonic_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void pinguin_jit_trace_compiler(bool enabled) {
    pthread_mutex_lock(&lock);
    if (atomic_load_explicit(&trace_compiler, memory_order_relaxed) != enabled) {
        for (size_t i = 0; i < ncounted; i++) counted[i].sample_before_ns = 0;
        atomic_store_explicit(&trace_compiler, enabled, memory_order_relaxed);
    }
    pthread_mutex_unlock(&lock);
    if (enabled) pinguin_profile_start();
}

void pinguin_jit_sample_compiler(void) {
    if (!atomic_load_explicit(&trace_compiler, memory_order_relaxed) || pthread_mutex_trylock(&lock)) return;
    struct event { struct pinguin_proc *p; uint64_t lo, hi, total, delta; } events[MAX_COUNTED];
    size_t nevents = 0;
    for (size_t i = 0; i < ncounted && atomic_load_explicit(&trace_compiler, memory_order_relaxed); i++) {
        struct counted *c = &counted[i];
        if (pthread_mutex_trylock(&c->p->lock)) continue;
        uint64_t v[STAT_WORDS];
        if (read_counters(c->p, c->addr, c->words, v, 0)) {
            if (v[STAT_VERSION] >= 1) {
                uint64_t before = monotonic_ns();
                uint64_t cur = v[STAT_CLEARS];
                bool baseline = !c->sample_before_ns || cur < c->sample_clears;
                if (baseline || cur != c->sample_clears) {
                    // The preceding observation could occur anywhere after its clock read; this one completes by hi.
                    events[nevents++] = (struct event){pinguin_proc_ref(c->p), baseline ? before : c->sample_before_ns,
                        monotonic_ns(), cur, baseline ? 0 : cur - c->sample_clears};
                }
                c->sample_before_ns = before;
                c->sample_clears = cur;
            } else c->sample_before_ns = 0;
        } else c->sample_before_ns = 0;
        pthread_mutex_unlock(&c->p->lock);
    }
    pthread_mutex_unlock(&lock);
    for (size_t i = 0; i < nevents; i++) {
        struct event *e = &events[i];
        pinguin_log(e->p, "FEX clear trace pid=%d kind=%s lo_ns=%llu hi_ns=%llu delta=%llu total=%llu",
               e->p->pid, e->delta ? "clear" : "baseline", (unsigned long long)e->lo, (unsigned long long)e->hi,
               (unsigned long long)e->delta, (unsigned long long)e->total);
        pinguin_proc_unref(e->p);
    }
}

static long count_stats(pinguin_ctx *ctx, uint64_t addr) {
    struct pinguin_proc *p = ctx->thread->proc;
    if ((addr & 7) || !pinguin_mm_readable(p, addr, STAT_WORDS_V1 * 8)) return -PINGUIN_EFAULT;
    uint64_t version = *(const uint64_t *)(uintptr_t)addr;
    uint64_t words = version >= 3 ? STAT_WORDS : version >= 2 ? STAT_WORDS_V2 : STAT_WORDS_V1;
    if (!pinguin_mm_readable(p, addr, words * 8)) return -PINGUIN_EFAULT;
    pthread_mutex_lock(&lock);
    if (!last_report_ns) last_report_ns = monotonic_ns();  // the first report counts from here
    size_t i = 0;
    while (i < ncounted && counted[i].p != p) i++;
    if (i == ncounted && ncounted < MAX_COUNTED) ncounted++;
    if (i < ncounted) counted[i] = (struct counted){.p = p, .addr = addr, .words = words};
    pthread_mutex_unlock(&lock);
    return i < MAX_COUNTED ? 0 : -PINGUIN_ENOMEM;
}

// Counters read outside this file's lock, waiting for a family member's memory to stand still (read_counters).
struct reading { struct pinguin_proc *p; uint64_t addr, words, v[STAT_WORDS]; bool ok; };

// Under lock: the counters to read, every process's or a session's (sid > 0), each holding a reference to its process.
static size_t to_read(struct reading *r, int sid) {
    size_t n = 0;
    for (size_t i = 0; i < ncounted; i++)
        if (sid <= 0 || counted[i].p->sid == sid)
            r[n++] = (struct reading){.p = pinguin_proc_ref(counted[i].p), .addr = counted[i].addr, .words = counted[i].words};
    return n;
}

static void read_them(struct reading *r, size_t n) {
    for (size_t i = 0; i < n; i++) {
        pthread_mutex_lock(&r[i].p->lock);
        r[i].ok = read_counters(r[i].p, r[i].addr, r[i].words, r[i].v, PINGUIN_FAMILY_WAIT);
        pthread_mutex_unlock(&r[i].p->lock);
    }
}

// Under lock: the entry a reading was made for, while it is still counted.
static struct counted *counted_for(const struct reading *r) {
    for (size_t i = 0; i < ncounted; i++)
        if (counted[i].p == r->p && counted[i].addr == r->addr) return &counted[i];
    return NULL;
}

static void done_reading(struct reading *r, size_t n) {
    for (size_t i = 0; i < n; i++) pinguin_proc_unref(r[i].p);
}

void pinguin_jit_settle_proc(struct pinguin_proc *p) {
    struct reading r[MAX_COUNTED];
    size_t n = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < ncounted; i++)
        if (counted[i].p == p)
            r[n++] = (struct reading){.p = pinguin_proc_ref(p), .addr = counted[i].addr, .words = counted[i].words};
    pthread_mutex_unlock(&lock);
    if (!n) return;
    read_them(r, n);
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < n; i++) {
        struct counted *c = counted_for(&r[i]);
        if (!c || !r[i].ok) continue;
        for (uint64_t k = 1; k < c->words; k++) {
            if (r[i].v[k] < c->last[k]) continue;
            carried[k] += r[i].v[k] - c->last[k];
            c->last[k] = r[i].v[k];
        }
        carrying = true;
    }
    pthread_mutex_unlock(&lock);
    done_reading(r, n);
}

void pinguin_jit_compiler_report(char *out, size_t cap) {
    out[0] = 0;
    struct reading r[MAX_COUNTED];
    pthread_mutex_lock(&lock);
    size_t n = to_read(r, 0);
    pthread_mutex_unlock(&lock);
    read_them(r, n);
    uint64_t now = monotonic_ns(), sum[STAT_WORDS] = {0};
    pthread_mutex_lock(&lock);
    for (uint64_t k = 1; k < STAT_WORDS; k++) sum[k] = carried[k], carried[k] = 0;
    bool carried_any = carrying;
    carrying = false;
    for (size_t i = 0; i < n; i++) {
        struct counted *c = counted_for(&r[i]);
        if (!c || !r[i].ok) continue;  // counted at its next report
        for (uint64_t k = 1; k < c->words; k++) {
            if (r[i].v[k] < c->last[k]) continue;  // a report made meanwhile counted past it
            sum[k] += r[i].v[k] - c->last[k];
            c->last[k] = r[i].v[k];
        }
        c->compiled = r[i].v[STAT_COMPILED];
    }
    uint64_t since = last_report_ns ? now - last_report_ns : 0;
    last_report_ns = now;
    bool any = ncounted != 0 || carried_any;
    pthread_mutex_unlock(&lock);
    done_reading(r, n);
    if (!any || !since) return;
    double seconds = (double)since / 1e9;
    int len = snprintf(out, cap,
             "FEX compiler, %.0f s: %llu blocks compiled (%llu KiB of code), %.0f%% of a core compiling; %llu of them at "
             "a RIP compiled before, %llu from the same bytes; %llu dropped blocks used again unchanged; %llu writes to "
             "pages with code; %llu full code buffers thrown away, %llu times every thread sent out of the old ones",
             seconds, (unsigned long long)sum[STAT_COMPILED], (unsigned long long)(sum[STAT_CODE_BYTES] >> 10),
             100.0 * (double)sum[STAT_COMPILE_NS] / (double)since, (unsigned long long)sum[STAT_RECOMPILED],
             (unsigned long long)sum[STAT_RECOMPILED_SAME], (unsigned long long)sum[STAT_REUSED],
             (unsigned long long)sum[STAT_WRITE_FAULTS], (unsigned long long)sum[STAT_CLEARS],
             (unsigned long long)sum[STAT_LEFT_OLD]);
    // A thread that waits on another in an x86 spin loop (Feral's OpenGL ring for each call that returns something):
    // how often a spin began, and how long one lasted.
    if (sum[STAT_PAUSE_SPINS] && len > 0 && (size_t)len + 100 < cap)
        snprintf(out + len, cap - (size_t)len, "; x86 PAUSE spins %.0f a second, %.1f us each on average",
                 (double)sum[STAT_PAUSE_SPINS] / seconds,
                 (double)sum[STAT_PAUSE_SPIN_NS] / 1000.0 / (double)sum[STAT_PAUSE_SPINS]);
}

uint64_t pinguin_jit_compiled_in_session(int sid) {
    if (sid <= 0) return 0;
    struct reading r[MAX_COUNTED];
    pthread_mutex_lock(&lock);
    size_t n = to_read(r, sid);
    pthread_mutex_unlock(&lock);
    read_them(r, n);
    uint64_t sum = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < n; i++) {
        struct counted *c = counted_for(&r[i]);
        if (c && r[i].ok) c->compiled = r[i].v[STAT_COMPILED];
        if (c) sum += c->compiled;
    }
    pthread_mutex_unlock(&lock);
    done_reading(r, n);
    return sum;
}

void pinguin_jit_release_proc(struct pinguin_proc *p) {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < ncounted;) {
        if (counted[i].p == p) counted[i] = counted[--ncounted];
        else i++;
    }
    for (size_t i = 0; i < nallocs;) {
        if (allocs[i].p != p) { i++; continue; }
        uint64_t rx = allocs[i].rx, size = allocs[i].size;
        pthread_mutex_unlock(&lock);
        // An exec: p is still in its family, whose other members may still run code from their copies of this.
        struct pinguin_proc *heir = NULL;
        pinguin_family_pool_drop(p, written_at(rx), written_at(rx) + size, &heir);
        pthread_mutex_lock(&lock);
        for (i = 0; i < nallocs && !(allocs[i].p == p && allocs[i].rx == rx); i++) {}
        if (i < nallocs && heir) {
            allocs[i].p = heir;
            pthread_mutex_unlock(&lock);
            kept(p, "ends; it was given", rx, size, heir);
            pthread_mutex_lock(&lock);
        } else if (i < nallocs) {
            struct alloc a = take(i);
            pthread_mutex_unlock(&lock);
            if (mode != MODE_NATIVE) pinguin_cache_invalidate_range(a.rx, a.rx + a.size);
            atomic_fetch_add(&returned, 1);
            note(p, "ends, giving back", a.rx, a.size);
            pthread_mutex_lock(&lock);
        }
        i = 0;
    }
    give_back_free();
    pthread_mutex_unlock(&lock);
    tell_discards(p);
}

void pinguin_jit_hand_over(struct pinguin_proc *from, uint64_t start, uint64_t end, struct pinguin_proc *to) {
    enum { TOLD = 8 };
    struct alloc moved[TOLD];
    size_t n = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < nallocs; i++) {
        uint64_t rw = written_at(allocs[i].rx);
        if (allocs[i].p != from || rw >= end || start >= rw + allocs[i].size) continue;
        allocs[i].p = to;
        if (n < TOLD) moved[n++] = allocs[i];
    }
    pthread_mutex_unlock(&lock);
    for (size_t i = 0; i < n; i++) kept(from, "leaves its family with", moved[i].rx, moved[i].size, to);
}

// ---- thunks: FEX's code calling FEX's functions ----

void pinguin_lookup(void);

static inline uint32_t ldr_literal(unsigned rt, unsigned from_word, unsigned to_byte) {
    return 0x58000000u | ((((to_byte - from_word * 4) / 4) & 0x7ffff) << 5) | rt;
}

// A call to target from FEX's code: as an indirect branch of translated code, pinguin_lookup with x16 the context, the
// context's pc the target, and its x16 and x17 (whose values a call does not keep) the target too. x16 and x17 are
// free at a call (the procedure call standard lets a veneer use them), which is how a thunk gets its registers.
static long thunk(uint64_t target) {
    if (mode != MODE_NATIVE) return (long)target;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < nthunks; i++)
        if (thunks[i].target == target) { pthread_mutex_unlock(&lock); return (long)thunks[i].rx; }
    if (nthunks == MAX_THUNKS) { pthread_mutex_unlock(&lock); return (long)target; }
    uint64_t rx = rx_base() + nthunks * THUNK_SIZE;
    uint32_t *w = (uint32_t *)((uint8_t *)region.rw + nthunks * THUNK_SIZE);
    unsigned n = 0;
    if (pinguin_host_ctx_register_ro) {
        w[n++] = 0xd53bd060u | 17;                            // mrs x17, tpidrro_el0
        w[n++] = 0x927df000u | (17 << 5) | 17;                // and x17, x17, #~7
        w[n++] = 0xf9400000u | ((unsigned)(pinguin_host_ctx_offset / 8) << 10) | (17 << 5) | 17;  // ldr x17, [x17, #off]
    } else {
        w[n++] = 0xd53bd040u | 17;                            // mrs x17, tpidr_el0
        if (pinguin_host_ctx_offset)
            w[n++] = 0xf9400000u | ((unsigned)(pinguin_host_ctx_offset / 8) << 10) | (17 << 5) | 17;
    }
    w[n] = ldr_literal(16, n, 40), n++;                       // ldr x16, target
    w[n++] = 0xf9000000u | ((CTX_PC / 8) << 10) | (17 << 5) | 16;               // str x16, [x17, #pc]
    w[n++] = 0xa9000000u | ((CTX_X16 / 8) << 15) | (16 << 10) | (17 << 5) | 16;  // stp x16, x16, [x17, #x16]
    w[n++] = 0xaa1103f0u;                                     // mov x16, x17
    w[n] = ldr_literal(17, n, 48), n++;                       // ldr x17, pinguin_lookup
    w[n++] = 0xd61f0220u;                                     // br x17
    while (n < 10) w[n++] = 0xd503201fu;                      // nop
    *(uint64_t *)&w[10] = target;
    *(uint64_t *)&w[12] = (uint64_t)(uintptr_t)pinguin_lookup;
    pinguin_host_jit_flush((void *)(uintptr_t)rx, THUNK_SIZE);
    thunks[nthunks].target = target;
    thunks[nthunks++].rx = rx;
    pthread_mutex_unlock(&lock);
    return (long)rx;
}

long pinguin_jit_syscall(pinguin_ctx *ctx) {
    switch (ctx->x[0]) {
    case 0: return query(ctx, ctx->x[1]);
    case 1: return allocate(ctx, ctx->x[1]);
    case 2: return release(ctx, ctx->x[1]);
    case 3: return thunk(ctx->x[1]);
    case 4: return count_stats(ctx, ctx->x[1]);
    case 5: {
        struct pinguin_proc *p = ctx->thread->proc;
        if (!pinguin_mm_low_emulated()) return -PINGUIN_ENOSYS;
        uint64_t base = pinguin_mm_ensure_low(p);
        if (!base) return -PINGUIN_ENOMEM;
        uint64_t out = pinguin_mm_low_to_host(p, ctx->x[1]);
        if (!pinguin_mm_readable(p, out, 8)) return -PINGUIN_EFAULT;
        *(uint64_t *)(uintptr_t)out = base;
        return 0;
    }
    case 6: return grow(ctx, ctx->x[1], ctx->x[2]);
    case 7: {
        // The file and offset of a host address outside FEX's code, for FEX's fault lines: it only knows its own
        // code, and a fault in a host library it called (Mesa through a thunk) showed as a bare address.
        enum { NAME_SIZE = 256 };
        struct pinguin_proc *p = ctx->thread->proc;
        if (!pinguin_mm_writable(p, ctx->x[2], NAME_SIZE)) return -PINGUIN_EFAULT;
        char name[NAME_SIZE];
        if (!pinguin_mm_describe_pc(ctx->x[1], name, sizeof(name))) return -PINGUIN_ENOENT;
        const char *slash = strrchr(name, '/');
        snprintf((char *)(uintptr_t)ctx->x[2], NAME_SIZE, "%s", slash ? slash + 1 : name);
        return 0;
    }
    default: return -PINGUIN_EINVAL;
    }
}

// ---- making threads leave FEX's code and translated loops ----

static pthread_mutex_t kick_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t kick_cv = PTHREAD_COND_INITIALIZER;
static bool kick_pending;
static pthread_once_t kicker_once = PTHREAD_ONCE_INIT;
static atomic_bool kicker_started;

static void launch_kicker(void) {
    pthread_t t;
    if (!pthread_create(&t, NULL, kicker, NULL)) {
        pthread_detach(t);
        atomic_store_explicit(&kicker_started, true, memory_order_release);
    }
}

void pinguin_jit_start_kicker(void) { pthread_once(&kicker_once, launch_kicker); }

void pinguin_jit_kick_request(void) {
    if (!atomic_load_explicit(&kicker_started, memory_order_acquire)) return;
    pthread_mutex_lock(&kick_lock);
    kick_pending = true;
    pthread_cond_signal(&kick_cv);
    pthread_mutex_unlock(&kick_lock);
}

struct kick_batch {
    bool waiting;
    uint64_t pcs[64];
    size_t npcs;
};

static void kick_proc(struct pinguin_proc *p, void *arg) {
    struct kick_batch *b = arg;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        if (!__atomic_load_n(&t->ctx.exit_request, __ATOMIC_SEQ_CST) || !__atomic_load_n(&t->ctx.running, __ATOMIC_SEQ_CST))
            continue;
        b->waiting = true;
        uint64_t tpc = 0;
        if (pinguin_host_kick(t->host, &t->ctx, &tpc)) atomic_fetch_add(&pinguin_stats.native_kicks, 1);
        if (tpc && b->npcs < 64) b->pcs[b->npcs++] = tpc;
    }
    pthread_mutex_unlock(&p->lock);
}

// Every millisecond while some thread asked to leave guest code still runs it.
static void *kicker(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&kick_lock);
        while (!kick_pending) pthread_cond_wait(&kick_cv, &kick_lock);
        kick_pending = false;
        pthread_mutex_unlock(&kick_lock);
        for (;;) {
            struct kick_batch b = {0};
            pinguin_procs_for_each(kick_proc, &b);
            if (b.npcs < 64) b.npcs += pinguin_host_take_kick_pcs(b.pcs + b.npcs, 64 - b.npcs);
            // Arm translated blocks outside p->lock (lock order is cache_lock -> p->lock).
            for (size_t i = 0; i < b.npcs; i++) pinguin_cache_kick_pc(b.pcs[i]);
            if (!b.waiting) {
                pinguin_cache_disarm_kicks();
                break;
            }
            struct timespec t = {0, 1000000};
            nanosleep(&t, NULL);
        }
    }
    return NULL;
}

void pinguin_jit_report(char *out, size_t cap) {
    out[0] = 0;
    pthread_mutex_lock(&lock);
    // FEX stops taking and giving back code memory once a game has loaded: what could not be given back then (the
    // debugger was still attached) goes back here, every report.
    give_back_free();
    const char *state = discards > 0 ? "free chunks given back" : discards == 0 ? "free chunks kept: "
                                                                             : "free chunks kept until the host can tell: ";
    char taken[64];
    snprintf(taken, sizeof(taken), ", %llu KiB taken back by the system and written again",
             (unsigned long long)(taken_back >> 10));
    if (region.size)
        snprintf(out, cap,
                 "FEX code memory: %llu MiB in use (peak %llu of %llu, %llu MiB written while free), %llu given, %llu "
                 "returned, %llu refused; %zu thunks; native: %llu calls, %llu resumes (%llu fast, %llu trap), %llu exits, "
                 "%llu kicks, %llu faults; %s%s",
                 (unsigned long long)(in_use >> 20), (unsigned long long)(peak >> 20),
                 (unsigned long long)(region.size >> 20), (unsigned long long)(written_while_free() >> 20),
                 (unsigned long long)atomic_load(&given),
                 (unsigned long long)atomic_load(&returned), (unsigned long long)refused, nthunks,
                 (unsigned long long)pinguin_stats.native_calls, (unsigned long long)pinguin_stats.native_resumes,
                 (unsigned long long)pinguin_stats.native_resumes_fast, (unsigned long long)pinguin_stats.native_resumes_trap,
                 (unsigned long long)atomic_load(&pinguin_stats.native_exits),
                 (unsigned long long)atomic_load(&pinguin_stats.native_kicks),
                 (unsigned long long)atomic_load(&pinguin_stats.native_faults), state,
                 discards > 0 ? taken : discards_why[0] ? discards_why : "not asked yet");
    pthread_mutex_unlock(&lock);
}
