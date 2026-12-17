#define _GNU_SOURCE
#include "codewatch.h"
#include "family.h"
#include "filemem.h"
#include "futex.h"
#include "protlog.h"
#include "fdtable.h"
#include "host.h"
#include "ipc_trace.h"
#include "procs.h"
#include "pinguin_signal.h"
#include "linux_abi.h"
#include "mm.h"
#include "dispatch.h"
#include <stdio.h>
#include "syscall.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

uint64_t pinguin_mm_page(void) { return pinguin_host_page_size(); }
static inline uint64_t down(uint64_t v) { return v & ~(pinguin_mm_page() - 1); }
static inline uint64_t up(uint64_t v) { return (v + pinguin_mm_page() - 1) & ~(pinguin_mm_page() - 1); }

static int host_prot(int prot) {
    // Guest code is translated, never executed in place: pages need read access, not execute.
    int h = 0;
    if (prot & (PINGUIN_PROT_READ | PINGUIN_PROT_EXEC)) h |= PROT_READ;
    if (prot & PINGUIN_PROT_WRITE) h |= PROT_WRITE;
    return h;
}

// ---- statistics ----

static _Atomic int64_t mapped_bytes, mapped_peak;

static void account(int64_t delta) {
    int64_t now = atomic_fetch_add(&mapped_bytes, delta) + delta;
    int64_t peak = atomic_load(&mapped_peak);
    while (now > peak && !atomic_compare_exchange_weak(&mapped_peak, &peak, now)) {}
}

void pinguin_mm_stats(int64_t *mapped, int64_t *peak) {
    *mapped = atomic_load(&mapped_bytes);
    *peak = atomic_load(&mapped_peak);
}

static void forget_code(uint64_t start, uint64_t end);

// ---- virtual < 4 GiB aperture (hosts where [0, 4 GiB) is unmapped, e.g. iOS) ----
#define LOW_APERTURE_SIZE (1ull << 32)

bool pinguin_mm_low_emulated(void) { return pinguin_host_va_bottom() >= LOW_APERTURE_SIZE; }

static uint64_t reserve_low_aperture(void) {
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    void *direct = pinguin_host_map_anywhere(LOW_APERTURE_SIZE, LOW_APERTURE_SIZE, 0, PROT_NONE, flags, -1, 0);
    if (direct != MAP_FAILED) {
        uint64_t addr = (uint64_t)(uintptr_t)direct;
        if ((addr & (LOW_APERTURE_SIZE - 1)) == 0 && (addr >> 48) == 0) return addr;
        munmap(direct, LOW_APERTURE_SIZE);
    }
    void *raw_ptr = mmap(NULL, 2 * LOW_APERTURE_SIZE, PROT_NONE, flags, -1, 0);
    if (raw_ptr != MAP_FAILED) {
        uint64_t raw = (uint64_t)(uintptr_t)raw_ptr;
        uint64_t base = (raw + LOW_APERTURE_SIZE - 1) & ~(LOW_APERTURE_SIZE - 1);
        if ((base >> 48) == 0) {
            if (base > raw) munmap(raw_ptr, base - raw);
            uint64_t tail = base + LOW_APERTURE_SIZE;
            if (tail < raw + 2 * LOW_APERTURE_SIZE) munmap((void *)(uintptr_t)tail, raw + 2 * LOW_APERTURE_SIZE - tail);
            return base;
        }
        munmap(raw_ptr, 2 * LOW_APERTURE_SIZE);
    }
    return 0;
}

// An aperture reserved as the engine starts, while the address space is still empty, for the next process that needs
// one. With Steam and its web helpers running, no 4 GiB-aligned hole of 4 GiB may be left, and an x86 game linked at a
// fixed low address then cannot load. An aperture a process gives up becomes the spare again when there is none.
static _Atomic uint64_t spare_low;

static void give_back_low(uint64_t base) {
    uint64_t none = 0;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    // The whole aperture back to reserved, empty pages: the next process sees nothing of the last one's memory.
    pinguin_filemem_forget(base, LOW_APERTURE_SIZE);
    if (mmap((void *)(uintptr_t)base, LOW_APERTURE_SIZE, PROT_NONE, flags, -1, 0) == (void *)(uintptr_t)base &&
        atomic_compare_exchange_strong(&spare_low, &none, base))
        return;
    munmap((void *)(uintptr_t)base, LOW_APERTURE_SIZE);
}

void pinguin_mm_keep_spare_low(void) {
    if (!pinguin_mm_low_emulated() || atomic_load(&spare_low)) return;
    uint64_t reserved = reserve_low_aperture();
    uint64_t none = 0;
    if (reserved && !atomic_compare_exchange_strong(&spare_low, &none, reserved))
        munmap((void *)(uintptr_t)reserved, LOW_APERTURE_SIZE);
}

uint64_t pinguin_mm_ensure_low(struct pinguin_proc *p) {
    if (!p || !pinguin_mm_low_emulated()) return 0;
    uint64_t existing = __atomic_load_n(&p->low_base, __ATOMIC_ACQUIRE);
    if (existing) return existing;
    uint64_t reserved = atomic_exchange(&spare_low, 0);
    bool spare = reserved != 0;
    if (!reserved) reserved = reserve_low_aperture();
    if (!reserved) {
        uint64_t total, largest;
        pinguin_host_va_free(&total, &largest);
        pinguin_log(p, "pid %d: no room for the low 4 GiB aperture (no 4 GiB-aligned hole of 4 GiB; %llu MiB free, the "
                    "largest hole %llu MiB)", p->pid, (unsigned long long)(total >> 20),
                    (unsigned long long)(largest >> 20));
        return 0;
    }
    pthread_mutex_lock(&p->lock);
    if (p->low_base) {
        uint64_t kept = p->low_base;
        pthread_mutex_unlock(&p->lock);
        give_back_low(reserved);
        return kept;
    }
    __atomic_store_n(&p->low_base, reserved, __ATOMIC_RELEASE);
    p->low_inherited = false;
    pthread_mutex_unlock(&p->lock);
    pinguin_log(p, "pid %d: low 4 GiB aperture reserved at 0x%llx%s", p->pid, (unsigned long long)reserved,
                spare ? ", the one kept since the engine started" : "");
    if (spare) pinguin_mm_keep_spare_low();  // another while a hole may be left
    return reserved;
}

void pinguin_mm_release_low(uint64_t low_base, bool inherited) {
    if (low_base && !inherited) give_back_low(low_base);
}

// Inside p->low_base, releasing pages replaces them with PROT_NONE instead of munmap so host allocations never
// sneak into the reserved 4 GiB aperture.
// False when the range holds another family member's memory now (core/family.c): then nothing of it is p's to touch,
// its code watch included.
void pinguin_mm_release_host(struct pinguin_proc *p, uint64_t start, uint64_t len) {
    pinguin_mm_note_given(p ? p->pid : 0, start, start + len, 0);
    pinguin_filemem_forget(start, len);
    // The room after the program image is held the same way, for the break and the guest's own mappings there.
    bool in_room = p->brk_room && start >= p->brk_start && start - p->brk_start < pinguin_brk_room() &&
                   len <= pinguin_brk_room() - (start - p->brk_start);
    if (pinguin_mm_in_low(p, start) || in_room) {
        int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
#ifdef MAP_NORESERVE
        flags |= MAP_NORESERVE;
#endif
        mmap((void *)(uintptr_t)start, len, PROT_NONE, flags, -1, 0);
    } else {
        munmap((void *)(uintptr_t)start, len);
        if (pinguin_mm_released_hook) pinguin_mm_released_hook(start, len);
    }
}

void (*pinguin_mm_released_hook)(uint64_t start, uint64_t len);

static bool unmap_host_range(struct pinguin_proc *p, uint64_t start, uint64_t len) {
    if (!len) return true;
    int family = pinguin_family_unmap(p, start, len);
    if (family >= 0) return family == 1;
    pinguin_mm_release_host(p, start, len);
    return true;
}

// Finds a free host-page-aligned slot of `size` bytes below limit_hi inside p->low_base (caller holds p->lock).
static uint64_t find_low_slot(const struct pinguin_proc *p, uint64_t size, uint64_t limit_hi) {
    uint64_t base = p->low_base, lo_bound = up(base + (64u << 10)), hi_bound = down(base + limit_hi);
    if (!base || !size || size > hi_bound - lo_bound) return 0;
    uint64_t cand_end = hi_bound;
    for (size_t i = p->nmaps; i > 0; i--) {
        const struct pinguin_mapping *m = &p->maps[i - 1];
        if (m->end <= lo_bound) break;
        if (m->start >= cand_end) continue;
        uint64_t m_end = up(m->end);
        if (cand_end >= m_end && cand_end - m_end >= size) return down(cand_end - size);
        uint64_t m_start = down(m->start);
        if (m_start < cand_end) cand_end = m_start;
    }
    if (cand_end >= lo_bound && cand_end - lo_bound >= size) return down(cand_end - size);
    return 0;
}

// ---- map bookkeeping (caller holds p->lock) ----
// The table is sorted by address and its entries never overlap: what touches an address is found by binary search.
// FEX protects Java's compiled code a 4 KiB page at a time, which cuts the table into many entries, and its
// mprotect, write faults and stores next to code all come here, under the process lock: walking the table from the
// start, and rewriting its tail on each merge, held every thread up (Minecraft's frames waited for seconds).

// The first entry that ends above addr (p->nmaps when there is none).
static size_t first_after(const struct pinguin_proc *p, uint64_t addr) {
    size_t lo = 0, hi = p->nmaps;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->maps[mid].end <= addr) lo = mid + 1; else hi = mid;
    }
    return lo;
}

// The table is full: say so once, rather than lose track of memory silently.
static void map_table_full(struct pinguin_proc *p) {
    static atomic_bool said;
    if (!atomic_exchange(&said, true))
        pinguin_log(p, "pid %d: the memory region table is full (%zu entries)", p->pid, p->nmaps);
}

// What p kept in place from its last family no longer holds where its mappings change (core/family.c).
static void forget_dormant(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    if (__atomic_load_n(&p->family_dormant, __ATOMIC_ACQUIRE)) pinguin_family_forget_dormant(p, start, end);
}

static void remove_range(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    forget_dormant(p, start, end);  // unmapped, or replaced by a new mapping (insert_range)
    size_t out = 0;
    struct pinguin_mapping split = {0};
    bool have_split = false;
    for (size_t i = 0; i < p->nmaps; i++) {
        struct pinguin_mapping m = p->maps[i];
        if (m.end <= start || m.start >= end) { p->maps[out++] = m; continue; }
        if (!m.inherited) {
            uint64_t s0 = m.start > start ? m.start : start, e0 = m.end < end ? m.end : end;
            account(-(int64_t)(e0 - s0));
        }
        if (m.start < start && m.end > end) {
            split = m;
            if (split.shm_ino) split.shm_off += end - split.start;
            split.start = end;
            have_split = true;
            m.end = start;
            p->maps[out++] = m;
            continue;
        }
        if (m.start < start) { m.end = start; p->maps[out++] = m; }
        else if (m.end > end) {
            if (m.shm_ino) m.shm_off += end - m.start;
            m.start = end;
            p->maps[out++] = m;
        } else if (m.sysv) pinguin_shm_unref(m.sysv, p->pid);
    }
    p->nmaps = out;
    if (have_split && p->nmaps >= PINGUIN_MAX_MAPS) map_table_full(p);
    if (have_split && p->nmaps < PINGUIN_MAX_MAPS) {
        size_t k = p->nmaps;
        while (k > 0 && p->maps[k - 1].start > split.start) { p->maps[k] = p->maps[k - 1]; k--; }
        p->maps[k] = split;
        if (split.sysv) pinguin_shm_ref(split.sysv);
        p->nmaps++;
    }
}

// Splits the entry that strictly contains addr into two that meet there.
static bool split_at(struct pinguin_proc *p, uint64_t addr) {
    size_t lo = 0, hi = p->nmaps;
    while (lo < hi) {  // the last entry starting below addr
        size_t mid = (lo + hi) / 2;
        if (p->maps[mid].start < addr) lo = mid + 1; else hi = mid;
    }
    if (!lo || p->maps[lo - 1].end <= addr) return true;
    if (p->nmaps >= PINGUIN_MAX_MAPS) { map_table_full(p); return false; }
    memmove(&p->maps[lo + 1], &p->maps[lo], (p->nmaps - lo) * sizeof(*p->maps));
    p->maps[lo] = p->maps[lo - 1];
    if (p->maps[lo].sysv) pinguin_shm_ref(p->maps[lo].sysv);
    if (p->maps[lo].shm_ino) p->maps[lo].shm_off += addr - p->maps[lo].start;
    p->maps[lo].start = addr;
    p->maps[lo - 1].end = addr;
    p->nmaps++;
    return true;
}

// Merges neighbouring entries that say the same thing, around [start, end), as Linux merges its VMAs.
static void coalesce(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    size_t i = first_after(p, start);
    if (i) i--;  // the entry just before may merge with the first one in the range
    if (i >= p->nmaps) return;
    size_t out = i;
    for (i++; i < p->nmaps && p->maps[out].start <= end; i++) {
        struct pinguin_mapping *a = &p->maps[out];
        const struct pinguin_mapping *b = &p->maps[i];
        bool shm_same = (!a->shm_ino && !b->shm_ino) ||
                        (a->shm_ino && a->shm_ino == b->shm_ino && a->shm_dev == b->shm_dev &&
                         a->shm_off + (a->end - a->start) == b->shm_off);
        if (a->end == b->start && a->prot == b->prot && a->flags == b->flags && a->inherited == b->inherited &&
            a->code_translated == b->code_translated && a->wx == b->wx && a->pool == b->pool && a->sysv == b->sysv && shm_same) {
            a->end = b->end;
            if (b->sysv) pinguin_shm_unref(b->sysv, p->pid);
        } else
            p->maps[++out] = *b;
    }
    // Entries past the range are left as they are: moved down once over the merged ones.
    size_t removed = i - (out + 1);
    if (removed) memmove(&p->maps[out + 1], &p->maps[i], (p->nmaps - i) * sizeof(*p->maps));
    p->nmaps -= removed;
}

static void insert_range(struct pinguin_proc *p, uint64_t start, uint64_t end, int prot, int flags) {
    remove_range(p, start, end);
    if (p->nmaps >= PINGUIN_MAX_MAPS) { map_table_full(p); return; }
    size_t k = p->nmaps;
    while (k > 0 && p->maps[k - 1].start > start) { p->maps[k] = p->maps[k - 1]; k--; }
    bool wx = (prot & PINGUIN_PROT_WRITE) && (prot & PINGUIN_PROT_EXEC);
    p->maps[k] = (struct pinguin_mapping){start, end, prot, flags, false, false, wx};
    p->nmaps++;
    account((int64_t)(end - start));
}

void pinguin_mm_record(struct pinguin_proc *p, uint64_t start, uint64_t end, int prot, int flags) {
    pthread_mutex_lock(&p->lock);
    insert_range(p, down(start), up(end), prot, flags);
    pthread_mutex_unlock(&p->lock);
}

void pinguin_mm_record_pool(struct pinguin_proc *p, uint64_t start, uint64_t end, int prot) {
    pthread_mutex_lock(&p->lock);
    // Private, as FEX maps it on Linux: a fork child runs in its parent's memory here, and the code it compiles into
    // its parent's buffers and the links it patches there must be undone when it execs or exits (procs.c).
    insert_range(p, down(start), up(end), prot, PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS);
    size_t i = first_after(p, down(start));
    if (i < p->nmaps && p->maps[i].start == down(start)) p->maps[i].pool = true;
    pthread_mutex_unlock(&p->lock);
}

void pinguin_mm_forget_pool(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    pthread_mutex_lock(&p->lock);
    remove_range(p, down(start), up(end));
    pthread_mutex_unlock(&p->lock);
}

static void release_range(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    if (!unmap_host_range(p, down(start), up(end) - down(start))) return;
    forget_code(start, end);
    pinguin_watch_range_changed_in(p, start, end, true, 0);
}

// Whether a range of maps other than i, inherited (a frozen parent's) or FEX's code memory, lies in host page pg.
// maps is sorted and its ranges apart: only i's neighbours can.
static bool page_kept_for_others(const struct pinguin_mapping *maps, size_t count, size_t i, uint64_t pg) {
    uint64_t page = pinguin_mm_page();
    for (size_t j = i; j-- > 0 && maps[j].end > pg;)
        if ((maps[j].inherited || maps[j].pool) && maps[j].start < pg + page) return true;
    for (size_t j = i + 1; j < count && maps[j].start < pg + page; j++)
        if ((maps[j].inherited || maps[j].pool) && maps[j].end > pg) return true;
    return false;
}

// The host pages of a process's own ranges go back once each. Two ranges in one host page (4 KiB guest pages on
// 16 KiB host pages: a library's code and its data) were given back one after the other, the page unmapped twice: what
// the host placed there in between went with it. Under qemu on GitHub's runners that was a new thread's stack, whose
// thread faulted at its first store to its TLS, the top 16 KiB of its stack gone (a launch test's dash forking as the
// X server started, 3 runs in 1152). A host page that also holds another's range (a frozen parent's, FEX's code
// memory) stays. Host pages in [room_lo, room_hi), the room after the program image, go back with the room
// (pinguin_mm_release_image). maps is sorted, as p->maps.
static void release_ranges(struct pinguin_proc *p, struct pinguin_mapping *maps, size_t count, uint64_t room_lo,
                           uint64_t room_hi) {
    uint64_t page = pinguin_mm_page(), released_to = 0;
    for (size_t i = 0; i < count; i++) {
        const struct pinguin_mapping *map = &maps[i];
        if (map->sysv) pinguin_shm_unref(map->sysv, p->pid);
        if (map->inherited) continue;
        account(-(int64_t)(map->end - map->start));
        if (map->pool) continue;
        if (p->family) {  // a family member's ranges may be other members' views (core/family.c)
            release_range(p, map->start, map->end);
            continue;
        }
        uint64_t s = down(map->start), e = up(map->end);
        if (s < released_to) s = released_to;
        if (s < e && page_kept_for_others(maps, count, i, s)) s += page;
        if (s < e && page_kept_for_others(maps, count, i, e - page)) e -= page;
        if (s < e) {
            if (s < room_lo) unmap_host_range(p, s, (e < room_lo ? e : room_lo) - s);
            if (e > room_hi) unmap_host_range(p, s > room_hi ? s : room_hi, e - (s > room_hi ? s : room_hi));
            released_to = e;
        }
        forget_code(map->start, map->end);
        pinguin_watch_range_changed_in(p, map->start, map->end, true, 0);
    }
    free(maps);
}

void pinguin_mm_release_mappings(struct pinguin_proc *p, struct pinguin_mapping *maps, size_t count) {
    release_ranges(p, maps, count, 0, 0);
}

// The room after a program image (map_image in core/loader.c), held since the image was loaded: given back whole, once.
static void give_back_room(uint64_t start) {
    uint64_t len = pinguin_brk_room();
    pinguin_filemem_forget(start, len);
    munmap((void *)(uintptr_t)start, len);
    if (pinguin_mm_released_hook) pinguin_mm_released_hook(start, len);
}

// A program image's ranges and the room after it, each host page given back once. The room holds the break and the
// guest's own mappings placed there: their host pages go with it. An exec gave the whole room back first and then each
// range in it again, while another process could already have mapped something there: on GitHub's runners an X server's
// library lost its first page as ld.so read its program headers, while a launch script's shell exec'd the next program.
void pinguin_mm_release_image(struct pinguin_proc *p, struct pinguin_mapping *maps, size_t count, uint64_t room_start,
                              bool room) {
    // A family member's ranges may be other members' views, given back by the family (core/family.c).
    bool apart = room && !p->family;
    release_ranges(p, maps, count, apart ? room_start : 0, apart ? room_start + pinguin_brk_room() : 0);
    if (room) give_back_room(room_start);
}

void pinguin_mm_release_own(struct pinguin_proc *p) {
    pthread_mutex_lock(&p->lock);
    size_t n = p->nmaps;
    struct pinguin_mapping *maps = p->maps;
    uint64_t low_base = p->low_base;
    bool low_inherited = p->low_inherited;
    p->maps = NULL;
    p->nmaps = 0;
    pthread_mutex_unlock(&p->lock);
    // Ranges there may hold other members' memory: they go with the family.
    if (p->family) {
        p->brk_room = false;
        low_inherited = true;
    }
    pinguin_mm_release_image(p, maps, n, p->brk_start, p->brk_room);
    p->brk_room = false;
    p->low_base = 0;
    p->low_inherited = false;
    pinguin_mm_release_low(low_base, low_inherited);
}

static bool overlaps_inherited(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++)
        if (p->maps[i].inherited) return true;
    return false;
}

// FEX's code memory from the layer is given back through PINGUIN_SYS_JIT alone.
static bool overlaps_pool(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++)
        if (p->maps[i].pool) return true;
    return false;
}

static bool owned(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    uint64_t at = start;
    for (size_t i = first_after(p, start); i < p->nmaps && at < end; i++) {
        if (p->maps[i].end <= at) continue;
        if (p->maps[i].start > at) return false;
        at = p->maps[i].end;
    }
    return at >= end;
}

bool pinguin_mm_readable_locked(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    size_t i = first_after(p, addr);
    return i < p->nmaps && p->maps[i].start <= addr && len <= p->maps[i].end - addr && (p->maps[i].prot & PINGUIN_PROT_READ);
}

bool pinguin_mm_readable(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    pthread_mutex_lock(&p->lock);
    bool ok = pinguin_mm_readable_locked(p, addr, len);
    pthread_mutex_unlock(&p->lock);
    return ok;
}

// Writable as the guest sees it, across adjacent mappings: a guard page the guest took write access from is not, even
// where a larger host page around it still is (its host protection is the union of what the page holds).
bool pinguin_mm_writable(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    if (addr + len < addr) return false;
    pthread_mutex_lock(&p->lock);
    uint64_t at = addr, end = addr + len;
    for (size_t i = first_after(p, addr); i < p->nmaps && at < end; i++) {
        if (p->maps[i].start > at || !(p->maps[i].prot & PINGUIN_PROT_WRITE)) break;
        at = p->maps[i].end;
    }
    pthread_mutex_unlock(&p->lock);
    return at >= end;
}

struct pinguin_futex_key pinguin_mm_futex_key(struct pinguin_proc *p, uint64_t host_addr, bool shared) {
    if (!p) return pinguin_futex_key_addr(host_addr);
    if (!shared) return pinguin_futex_key_private(p->mm_id, host_addr);
    // A futex in a private mapping is private whatever the call says, as on Linux; in a shared one it is the file's
    // or, for shared anonymous memory, the address's.
    struct pinguin_futex_key k = pinguin_futex_key_private(p->mm_id, host_addr);
    pthread_mutex_lock(&p->lock);
    size_t i = first_after(p, host_addr);
    if (i < p->nmaps && p->maps[i].start <= host_addr && (p->maps[i].flags & PINGUIN_MAP_SHARED)) {
        k = pinguin_futex_key_addr(host_addr);
        if (p->maps[i].shm_ino) {
            k.dev = p->maps[i].shm_dev;
            k.ino = p->maps[i].shm_ino;
            k.off = p->maps[i].shm_off + (host_addr - p->maps[i].start);
        }
    }
    pthread_mutex_unlock(&p->lock);
    return k;
}

static bool any_overlap(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    size_t i = first_after(p, start);
    return start < end && i < p->nmaps && p->maps[i].start < end;
}

// ---- a parent's own mappings during its fork child's reply turn ----
// The child runs on its parent's host pages until it execs, and the parent can run turns for it before then. A turn's
// mmap, munmap, mremap and brk keep away from what the child still uses: memory it maps or borrows, what the fork saved
// for the exchanges, and what the parent unmapped earlier in a turn. Unmapping such memory drops it from the parent's
// table and frees it once the child stops borrowing; replacing it, or changing its protection, waits for that.

// The child borrowing p's memory while p's calling thread runs a turn for it; NULL outside one.
static struct pinguin_proc *turn_child(struct pinguin_proc *p) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    return ctx && ctx->thread->proc == p && pinguin_fork_on_turn(ctx->thread) ? pinguin_fork_turn_child(p) : NULL;
}

static bool add_turn_range(struct pinguin_range **list, size_t *n, size_t *cap, uint64_t start, uint64_t end) {
    if (*n == *cap) {
        size_t grown_cap = *cap ? *cap * 2 : 16;
        struct pinguin_range *grown = realloc(*list, grown_cap * sizeof(**list));
        if (!grown) return false;
        *list = grown;
        *cap = grown_cap;
    }
    (*list)[(*n)++] = (struct pinguin_range){start, end};
    return true;
}

// Whether [start, end) lies wholly in the ranges of list.
static bool covered(const struct pinguin_range *list, size_t n, uint64_t start, uint64_t end) {
    for (bool moved = true; start < end && moved;) {
        moved = false;
        for (size_t i = 0; i < n; i++)
            if (list[i].start <= start && start < list[i].end) {
                start = list[i].end;
                moved = true;
            }
    }
    return start >= end;
}

static uint64_t lowest_in(const struct pinguin_range *list, size_t n, uint64_t start, uint64_t end) {
    uint64_t from = 0;
    for (size_t i = 0; i < n; i++)
        if (list[i].start < end && start < list[i].end && (!from || list[i].start < from)) from = list[i].start;
    return from;
}

// The lowest start of what the turn's child c holds in the host pages of [start, end), 0 if nothing: for placement,
// which moves below it (caller holds p->lock). lent: count the parent's own turn mappings as held too.
static uint64_t child_held_from(struct pinguin_proc *p, struct pinguin_proc *c, uint64_t start, uint64_t end, bool lent) {
    start = down(start);
    end = up(end);
    const struct pinguin_range *gave = p->turn_lent;
    uint64_t from = 0;
    pthread_mutex_lock(&c->lock);
    for (size_t i = first_after(c, start); i < c->nmaps && c->maps[i].start < end; i++) {
        uint64_t s = c->maps[i].start > start ? c->maps[i].start : start, e = c->maps[i].end < end ? c->maps[i].end : end;
        if (!lent && covered(gave, p->nturn_lent, s, e)) continue;
        from = c->maps[i].start;
        break;
    }
    pthread_mutex_unlock(&c->lock);
    uint64_t dropped = lowest_in(p->turn_dropped, p->nturn_dropped, start, end);
    uint64_t saved = pinguin_fork_saved_from(p, start, end);
    if (dropped && (!from || dropped < from)) from = dropped;
    if (saved && (!from || saved < from)) from = saved;
    return from;
}

// Whether the host pages of [start, end) hold anything the turn's child may use (caller holds p->lock).
static bool child_holds(struct pinguin_proc *p, struct pinguin_proc *c, uint64_t start, uint64_t end) {
    return child_held_from(p, c, start, end, false) != 0;
}

// A mapping the parent made in a turn: taken in the child, which then places nothing of its own there.
static void lend_to_child(struct pinguin_proc *p, struct pinguin_proc *c, uint64_t lo, uint64_t hi, int prot, int flags) {
    if (!add_turn_range(&p->turn_lent, &p->nturn_lent, &p->turn_lent_cap, lo, hi)) return;
    pthread_mutex_lock(&c->lock);
    if (!any_overlap(c, lo, hi) && c->nmaps < PINGUIN_MAX_MAPS) {
        size_t k = c->nmaps;
        while (k > 0 && c->maps[k - 1].start > lo) { c->maps[k] = c->maps[k - 1]; k--; }
        c->maps[k] = (struct pinguin_mapping){lo, hi, prot, flags, false, true, false};
        c->nmaps++;
    }
    pthread_mutex_unlock(&c->lock);
}

// Host pages of the parent's that the child may still use: freed once it stops borrowing (caller holds p->lock).
static void drop_for_child(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    if (start < end && !add_turn_range(&p->turn_dropped, &p->nturn_dropped, &p->turn_dropped_cap, start, end))
        pinguin_log(p, "pid %d: lost track of 0x%llx-0x%llx unmapped during a reply turn", p->pid, (unsigned long long)start,
                    (unsigned long long)end);
}

// A turn mapping the parent frees again: the child never used it, so it goes at once, and the child's mark with it.
static void take_back_lent(struct pinguin_proc *p, struct pinguin_proc *c, uint64_t start, uint64_t end) {
    struct pinguin_range *gave = p->turn_lent;
    size_t out = 0;
    for (size_t i = 0; i < p->nturn_lent; i++)
        if (!(gave[i].start >= start && gave[i].end <= end)) gave[out++] = gave[i];
    p->nturn_lent = out;
    pthread_mutex_lock(&c->lock);
    for (size_t i = first_after(c, start); i < c->nmaps && c->maps[i].start < end;) {
        if (c->maps[i].inherited && c->maps[i].start >= start && c->maps[i].end <= end) {
            memmove(&c->maps[i], &c->maps[i + 1], (c->nmaps - i - 1) * sizeof(*c->maps));
            c->nmaps--;
        } else i++;
    }
    pthread_mutex_unlock(&c->lock);
}

void pinguin_mm_release_dropped(struct pinguin_proc *p) {
    pthread_mutex_lock(&p->lock);
    uint64_t page = pinguin_mm_page();
    const struct pinguin_range *dropped = p->turn_dropped;
    for (size_t i = 0; i < p->nturn_dropped; i++) {
        uint64_t run = 0;  // start of the pages nothing uses now, given back together
        for (uint64_t pg = dropped[i].start; pg <= dropped[i].end; pg += page) {
            bool free_page = pg < dropped[i].end && !any_overlap(p, pg, pg + page);
            if (free_page && !run) run = pg;
            if (!free_page && run) {
                unmap_host_range(p, run, pg - run);
                run = 0;
            }
        }
    }
    free(p->turn_dropped);
    free(p->turn_lent);
    p->turn_dropped = NULL;
    p->turn_lent = NULL;
    p->nturn_dropped = p->turn_dropped_cap = p->nturn_lent = p->turn_lent_cap = 0;
    pthread_mutex_unlock(&p->lock);
}

void pinguin_mm_lend_dropped(struct pinguin_proc *p, struct pinguin_proc *c) {
    pthread_mutex_lock(&p->lock);
    const struct pinguin_range *dropped = p->turn_dropped;
    pthread_mutex_lock(&c->lock);
    for (size_t i = 0; i < p->nturn_dropped && c->nmaps < PINGUIN_MAX_MAPS; i++) {
        if (any_overlap(c, dropped[i].start, dropped[i].end)) continue;
        size_t k = c->nmaps;
        while (k > 0 && c->maps[k - 1].start > dropped[i].start) { c->maps[k] = c->maps[k - 1]; k--; }
        c->maps[k] = (struct pinguin_mapping){dropped[i].start, dropped[i].end, 0,
                                              PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS, false, true, false};
        c->nmaps++;
    }
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_unlock(&p->lock);
}

// ---- operations ----
// The guest map has Linux's 4 KiB granularity while host pages can be larger (16 KiB on iOS). A host page can
// then hold several guest ranges, as ELF images whose segments share a page do: its memory is never replaced while
// another range still uses it, and its host protection is the union of theirs.

static inline uint64_t up4(uint64_t v) { return (v + 4095) & ~4095ull; }

static bool overlaps(const struct pinguin_mapping *m, uint64_t s, uint64_t e) {
    return s < e && m->start < e && m->end > s;
}

// Whether a mapping holds part of the host page [ps, pe) outside [lo, hi).
static bool page_keeps_other(struct pinguin_proc *p, uint64_t ps, uint64_t pe, uint64_t lo, uint64_t hi) {
    uint64_t a_end = pe < lo ? pe : lo, b_start = ps > hi ? ps : hi;
    for (size_t i = first_after(p, ps); i < p->nmaps && p->maps[i].start < pe; i++)
        if (overlaps(&p->maps[i], ps, a_end) || overlaps(&p->maps[i], b_start, pe)) return true;
    return false;
}

// FEX notices a PC program rewriting its code by write-protecting single 4 KiB pages of the program's memory and
// unprotecting each again from the SIGSEGV a write there raises. A larger host page cannot protect one alone: where
// such a page is, the whole host page is kept read-only, and a write to its neighbour is reported as one to the
// protected page (pinguin_mm_write_fault_address), until FEX has released them all. Only for FEX, and only for memory
// that has been writable and executable, protected to read-only exactly: what FEX tracks.
static bool reports_neighbours(const struct pinguin_proc *p) {
    static int forced = -1;
    if (forced < 0) forced = getenv("PINGUIN_NATIVE_SUBPAGE_FAULTS") != NULL;
    const char *name = strrchr(p->exe, '/');
    return forced || (name && !strcmp(name, "/FEX"));
}

static bool tracked(const struct pinguin_mapping *m) { return m->wx && m->prot == PINGUIN_PROT_READ; }

bool pinguin_mm_keeps_unwritable(const struct pinguin_proc *p, const struct pinguin_mapping *m) {
    return tracked(m) && reports_neighbours(p);
}

uint64_t pinguin_mm_write_fault_address(struct pinguin_proc *p, uint64_t addr) {
    // Called while a fault is handled: never wait for the lock. Left alone, the address is the real one, FEX
    // unprotects its page, and the write faults again.
    if (!reports_neighbours(p) || pthread_mutex_trylock(&p->lock)) return addr;
    uint64_t page = pinguin_mm_page(), pg = addr & ~(page - 1), reported = addr;
    const struct pinguin_mapping *own = NULL, *other = NULL;
    for (size_t i = first_after(p, pg); i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (m->start >= pg + page) break;
        if (m->start <= addr && addr < m->end) own = m;
        if (!other && tracked(m)) other = m;
    }
    if (own && (own->prot & PINGUIN_PROT_WRITE) && other) reported = other->start > pg ? other->start : pg;
    if (own && tracked(own)) atomic_fetch_add(&pinguin_stats.smc_faults, 1);
    else if (reported != addr) atomic_fetch_add(&pinguin_stats.smc_neighbour_faults, 1);
    pthread_mutex_unlock(&p->lock);
    return reported;
}

// A store done in place costs a host exception, about 80 us on an iPhone; letting FEX release the protected page
// beside it costs one fault of about a millisecond and compiling that page's code again. A program writing many
// bytes there in a row (Mono writing a compiled method a byte at a time, 6,000 stores a second in People Playground)
// is then better left to FEX: past IN_PLACE_BURST stores on a host page within IN_PLACE_WINDOW_NS, the stores fault
// to FEX again, as writes to the protected page, until it has released them all and the host page is writable. A few
// stores, as Java makes when it patches a call, stay in place.
#define IN_PLACE_BURST 32
#define IN_PLACE_WINDOW_NS 50000000u

static bool in_place_burst(struct pinguin_proc *p, uint64_t page) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    size_t n = sizeof(p->in_place_bursts) / sizeof(p->in_place_bursts[0]), oldest = 0;
    for (size_t i = 0; i < n; i++) {
        if (p->in_place_bursts[i].page == page && now - p->in_place_bursts[i].since < IN_PLACE_WINDOW_NS)
            return ++p->in_place_bursts[i].stores > IN_PLACE_BURST;
        if (p->in_place_bursts[i].since < p->in_place_bursts[oldest].since) oldest = i;
    }
    for (size_t i = 0; i < n; i++)
        if (p->in_place_bursts[i].page == page) oldest = i;  // its window ended: it starts again
    p->in_place_bursts[oldest].page = page;
    p->in_place_bursts[oldest].stores = 1;
    p->in_place_bursts[oldest].since = now;
    return false;
}

// The write is made before the lock is let go. Checked first and written after, it could land just after FEX
// protected that page and read its code to compile it (a thread compiling there while another, Java, patches it): the
// write would then be lost to FEX, which ran the old code for ever (a thread spinning on the `jmp $` Java writes for
// a moment while it patches compiled code).
bool pinguin_mm_neighbour_write(struct pinguin_proc *p, uint64_t addr, uint64_t len, const void *data, bool release) {
    if (!len || !reports_neighbours(p)) return false;
    uint64_t page = pinguin_mm_page(), first = addr & ~(page - 1), last = (addr + len - 1) & ~(page - 1), end = addr + len;
    bool covered = true, protected_near = false;
    pthread_mutex_lock(&p->lock);
    uint64_t at = addr;  // the bytes not yet found in a writable, unprotected mapping
    for (size_t i = first_after(p, first); i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (m->start >= last + page) break;
        if (tracked(m)) {
            protected_near = true;
            if (m->start < end && m->end > addr) covered = false;  // the write itself touches protected code
        }
        if (m->start <= at && at < m->end && (m->prot & PINGUIN_PROT_WRITE) && !tracked(m)) at = m->end < end ? m->end : end;
    }
    bool done = covered && protected_near && at >= end && !in_place_burst(p, first);
    if (done) {
        if (release) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        done = pinguin_host_write_through(addr, data, (size_t)len) == 0;
    }
    pthread_mutex_unlock(&p->lock);
    return done;
}

// Sets one host page's protection to the union of the guest ranges it holds; false if it holds none.
static bool apply_page_prot(struct pinguin_proc *p, uint64_t pg) {
    uint64_t page = pinguin_mm_page();
    int h = 0;
    bool any = false, inherited = false, held = false;
    for (size_t i = first_after(p, pg); i < p->nmaps && p->maps[i].start < pg + page; i++) {
        any = true;
        h |= host_prot(p->maps[i].prot);
        inherited |= p->maps[i].inherited;
        held |= tracked(&p->maps[i]);
    }
    if (held && reports_neighbours(p)) h &= ~PROT_WRITE;
    if (any && !inherited) pinguin_mprotect((void *)(uintptr_t)pg, page, h);
    return any;
}

static bool page_free(uint64_t pg, uint64_t len) {
    void *probe = mmap((void *)(uintptr_t)pg, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    bool free_space = probe == (void *)(uintptr_t)pg;
    if (probe != MAP_FAILED) munmap(probe, len);
    return free_space;
}

// FEX's shadow return stack: 4 MiB with a 4 KiB wall of no access at each end, made as one mapping of no access and
// then opened in the middle. Running into a wall makes FEX reset the stack. On larger host pages each wall would
// share a page with the stack and hold nothing (Minecraft then got the fault FEX's next step past the end raised);
// placed 4 KiB short of a host page boundary, each wall has a page to itself. Returns how far into its first host
// page such a mapping starts.
static uint64_t wall_lead(const struct pinguin_proc *p, uint64_t addr, uint64_t len, int prot, int flags) {
    uint64_t page = pinguin_mm_page(), stack4m = (4u << 20) + 2 * 4096, stack64k = (64u << 10) + 2 * 4096;
    bool plain = (flags & PINGUIN_MAP_ANONYMOUS) && !(flags & (PINGUIN_MAP_SHARED | PINGUIN_MAP_FIXED | PINGUIN_MAP_FIXED_NOREPLACE));
    return page > 4096 && !addr && (len == stack4m || len == stack64k) && !prot && plain && reports_neighbours(p) ? page - 4096 : 0;
}

// The top of the address space as Linux programs see it: a power of two, as on every Linux kernel (39, 42, 47 or 48
// bits), at or above the host's real top. FEX sizes the address space by asking for the top page of each such size in
// turn: on an iPad whose LiveContainer iOS gave a top of 0x7180000000, ENOMEM for the 39-bit one made it settle on 36
// bits, below which iOS's shared cache and guard fill almost everything. It then looked for room for its stack and
// its vDSO under 64 GiB one 4 KiB page at a time (14 million tries each, 18 and 20 s), and kept Java's memory there
// until none was left. Between the host's top and this one, as below it, a fixed mapping finds the place taken; past
// this one there is no place at all (ENOMEM), even where the host could map.
static uint64_t linux_va_top(void) {
    uint64_t top = pinguin_host_va_top(), size = 1ull << 32;
    while (size < top && size < (1ull << 48)) size <<= 1;
    return size;
}

// A family member's mappings in [start, end), whole host pages, that the family now holds as views of its own (core/
// family.c): no longer one mapping it shares with the others, so p protects and gives back its host pages itself.
// The others' host pages around a mapping p shares with them stay as they are. Caller holds p->lock.
static void family_owned(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++)
        if (p->maps[i].inherited && pinguin_family_has_view(p, p->maps[i].start, p->maps[i].end))
            p->maps[i].inherited = false;
}

int64_t pinguin_mm_map(struct pinguin_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int host_fd, uint64_t offset) {
    if (!len) return -PINGUIN_EINVAL;
    struct pinguin_proc *c = turn_child(p);
    uint64_t page = pinguin_mm_page();
    bool fixed = flags & (PINGUIN_MAP_FIXED | PINGUIN_MAP_FIXED_NOREPLACE);
    if (fixed && (addr & 4095)) return -PINGUIN_EINVAL;
    // Past the top of the address space, ENOMEM, as on Linux past TASK_SIZE, whatever room the host has there. Under
    // qemu on an x86-64 host with 5-level paging, the host maps up to 2^48 while the stack, and so the top, is below
    // 2^47: FEX's probe of the top page of 48 bits was given its page, FEX set its 64-bit allocator up in [2^47, 2^48),
    // was refused the room for it, and libc faulted at 0x800004001000 in memory that allocator handed out.
    if (fixed && (len > linux_va_top() || addr > linux_va_top() - len)) return -PINGUIN_ENOMEM;
    bool in_low = false;
    bool want_low32 = !fixed && (flags & PINGUIN_MAP_32BIT) && pinguin_mm_low_emulated();
    bool want_low_fixed = fixed && addr < LOW_APERTURE_SIZE && pinguin_mm_low_emulated();
    bool want_low_hint = !fixed && !want_low32 && pinguin_mm_low_emulated() && addr >= (64u << 10) &&
                         addr < LOW_APERTURE_SIZE && !(addr & 4095) && len <= LOW_APERTURE_SIZE - addr &&
                         __atomic_load_n(&p->low_base, __ATOMIC_ACQUIRE) != 0;
    if (want_low_fixed) {
        if (addr < (64u << 10)) return -PINGUIN_EINVAL;
        if (len > LOW_APERTURE_SIZE - addr) return -PINGUIN_ENOMEM;
        uint64_t low = pinguin_mm_ensure_low(p);
        if (!low) return -PINGUIN_ENOMEM;
        addr = low + addr;
        in_low = true;
    } else if (want_low32) {
        if (len > (1ull << 31) - (64u << 10)) return -PINGUIN_ENOMEM;
        if (!pinguin_mm_ensure_low(p)) return -PINGUIN_ENOMEM;
    }
    uint64_t head = fixed ? addr - down(addr) : 0;
    uint64_t start = fixed ? down(addr) : 0;
    bool anon = flags & PINGUIN_MAP_ANONYMOUS;
    bool shared = flags & PINGUIN_MAP_SHARED;
    // A shared file mapping placed here starts as far into a host page as its offset is into one, so that it maps
    // the file itself. .NET writes its code through such a mapping of a memfd at a 4 KiB offset (its W^X double
    // mapping), and a copy would not show the writes in the executable one.
    if (!fixed && shared && !anon) head = offset & (page - 1);
    // A host mapping needs the file offset congruent with the address modulo the host page. A simulated large
    // page (PINGUIN_NATIVE_PAGE_SIZE) copies file data too: past the end of a file, the real smaller pages fault.
    bool simulated = page != (uint64_t)getpagesize();
    uint64_t align = 0;
    if (!fixed && !want_low32 && anon && !simulated && len >= (1ull << 30)) align = 1ull << (63 - __builtin_clzll(len));
    // A runtime can align the interior of a reservation, with a guest page at the front for metadata.
    // Keep that offset even when the hinted address itself lies outside the host's available regions.
    bool keep_offset = align && !shared && !prot && addr && !(addr & 4095);
    uint64_t residue = keep_offset ? down(addr) & (align - 1) : 0;
    uint64_t lead = keep_offset ? addr - down(addr) : (want_low32 ? 0 : wall_lead(p, addr, len, prot, flags));
    if (len > UINT64_MAX - head - lead - page) return -PINGUIN_ENOMEM;
    uint64_t size = up(len + head + lead);
    uint64_t lo = addr, hi = up4(addr + len);
    bool copy = !anon && (((offset - head) & (page - 1)) || (simulated && !shared));
    // FEX places i386 mappings with MAP_FIXED_NOREPLACE probes, moving one
    // guest page on EEXIST. A file shared at the wrong offset cannot live
    // here. Even a reader needs the real file to see later frame updates.
    bool low_probe = in_low && (flags & PINGUIN_MAP_FIXED_NOREPLACE) && page > 4096;
    if (low_probe && shared && copy) return -PINGUIN_EEXIST;
    // A shared mapping that only reads can be a copy as well (later changes to the file do not show): Java maps the
    // directory of a .jar so, at a 4 KiB offset. Writing, executing, or reserving PROT_NONE to mprotect later cannot,
    // since a private copy would detach from the shared file.
    if (copy && shared && prot != PINGUIN_PROT_READ) return -PINGUIN_EINVAL;
    // Replacing memory the turn's child may use would change it under the child: the turn ends first.
    if (c && fixed && !(flags & PINGUIN_MAP_FIXED_NOREPLACE)) {
        pthread_mutex_lock(&p->lock);
        bool held = child_holds(p, c, start, start + size);
        pthread_mutex_unlock(&p->lock);
        if (held) {
            pinguin_fork_turn_end(pinguin_current_ctx(), "mapping over memory it uses");
            c = NULL;
        }
    }
    pthread_mutex_lock(&p->lock);
    if (want_low_hint && p->low_base) {
        uint64_t hint_lo = p->low_base + addr, hint_hi = up4(hint_lo + len);
        uint64_t hint_start = down(hint_lo), hint_size = up(hint_hi - hint_start);
        uint64_t hint_head = hint_lo - hint_start;
        bool hint_copy = !anon && (((offset - hint_head) & (page - 1)) || (simulated && !shared));
        if (!(hint_copy && shared && prot != PINGUIN_PROT_READ) && !any_overlap(p, hint_lo, hint_hi) &&
            !overlaps_inherited(p, hint_start, hint_start + hint_size) &&
            !overlaps_pool(p, hint_start, hint_start + hint_size) &&
            !(c && child_held_from(p, c, hint_start, hint_start + hint_size, true))) {
            fixed = true;
            in_low = true;
            addr = hint_lo;
            head = hint_head;
            start = hint_start;
            lo = hint_lo;
            hi = hint_hi;
            lead = 0;
            size = hint_size;
            copy = hint_copy;
        }
    }
    if (want_low32) {
        uint64_t slot = find_low_slot(p, size, 1ull << 31);
        // During a turn, below what the child holds there.
        for (uint64_t from; slot && c && (from = child_held_from(p, c, slot, slot + size, true));)
            slot = down(from) > p->low_base ? find_low_slot(p, size, down(from) - p->low_base) : 0;
        if (!slot) { pthread_mutex_unlock(&p->lock); return -PINGUIN_ENOMEM; }
        fixed = true;
        in_low = true;
        start = slot;
        addr = lo = slot + head;
        hi = up4(lo + len);
    }
    if ((flags & PINGUIN_MAP_FIXED_NOREPLACE) && (any_overlap(p, lo, hi) || (c && child_held_from(p, c, lo, hi, true)))) {
        pthread_mutex_unlock(&p->lock);
        return -PINGUIN_EEXIST;
    }
    // The guest range is free, but its edge may share a host page with
    // another mapping. Never copy a shared file into that neighbour or
    // put private data into the unused part of a live shared file page.
    if (low_probe && (lo != start || hi != start + size)) {
        size_t i = first_after(p, start);
        for (; i < p->nmaps && p->maps[i].start < start + size; i++) {
            if ((shared && !anon) || p->maps[i].shm_ino) {
                pthread_mutex_unlock(&p->lock);
                return -PINGUIN_EEXIST;
            }
        }
    }
    // The range asked for, not its host pages: a host page at its edge that also holds an inherited mapping keeps its
    // memory (keep_first and keep_last below). Testing the whole host pages refused FEX's stack for a 32-bit thread of
    // a fork child at 16 KiB, whose last 4 KiB page shared a host page with the parent's read-only data.
    if (fixed && (overlaps_inherited(p, lo, hi) || overlaps_pool(p, lo, hi))) {
        // The range is the frozen parent's memory: replacing it would destroy the parent's data.
        if (p->large_refusals++ < 8)
            for (size_t i = first_after(p, lo); i < p->nmaps && p->maps[i].start < hi; i++)
                if (p->maps[i].inherited || p->maps[i].pool)
                    pinguin_log(p, "pid %d: fixed mapping 0x%llx-0x%llx refused over %s 0x%llx-0x%llx (prot %d, flags 0x%x)",
                                p->pid, (unsigned long long)start, (unsigned long long)(start + size),
                                p->maps[i].pool ? "FEX code memory" : "an inherited mapping",
                                (unsigned long long)p->maps[i].start, (unsigned long long)p->maps[i].end, p->maps[i].prot,
                                p->maps[i].flags);
        pthread_mutex_unlock(&p->lock);
        return -PINGUIN_ENOMEM;
    }
    bool in_brk_room = fixed && p->brk_room && start >= p->brk_start && start + size <= p->brk_start + pinguin_brk_room();
    if (fixed && !in_low && !in_brk_room && !owned(p, lo, hi)) {
        // Fixed mappings may only land in address space the guest already owns or that is free.
        bool ok = true;
        // A range of p's own views is p's: it holds a placeholder where p unmapped part of one (core/family.c).
        if (!any_overlap(p, start, start + size)) ok = page_free(start, size) || pinguin_family_place(p, start, start + size);
        else
            for (uint64_t pg = start; ok && pg < start + size; pg += page) {
                bool used = false;
                for (size_t i = 0; i < p->nmaps && !used; i++) used = overlaps(&p->maps[i], pg, pg + page);
                if (!used) ok = page_free(pg, page) || pinguin_family_place(p, pg, pg + page);
            }
        if (!ok) {
            pthread_mutex_unlock(&p->lock);
            // Linux answers EEXIST when MAP_FIXED_NOREPLACE finds something there, which here can be another guest
            // process's memory: FEX sizes the address space by asking for its top page. Outside the address space,
            // ENOMEM: FEX looks for memory below 4 GiB one page at a time while it is told EEXIST, half a million
            // pages in the range iOS reserves, and stops at once on anything else.
            bool taken = (flags & PINGUIN_MAP_FIXED_NOREPLACE) && start >= pinguin_host_va_bottom() && start + size > start &&
                         start + size <= linux_va_top();
            return taken ? -PINGUIN_EEXIST : -PINGUIN_ENOMEM;
        }
    }
    uint64_t end = start + size;
    if (fixed && p->family) {
        // Memory the family shares as one mapping, or another member placed there: each member keeps its own.
        for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++)
            if (!(p->maps[i].flags & PINGUIN_MAP_SHARED))  // whole host pages, as the family holds memory
                pinguin_family_open(p, down(p->maps[i].start > start ? p->maps[i].start : start),
                                    up(p->maps[i].end < end ? p->maps[i].end : end),
                                    (p->maps[i].flags & PINGUIN_MAP_ANONYMOUS) != 0, p->maps[i].prot);
        pinguin_family_claim(p, start, end);
        family_owned(p, start, end);
    }
    if (fixed && any_overlap(p, lo, hi)) pinguin_mm_note_given(p->pid, lo, hi, 2);
    bool keep_first = fixed && lo != start && page_keeps_other(p, start, start + page, lo, hi);
    bool keep_last = fixed && hi != end && page_keeps_other(p, end - page, end, lo, hi);
    if (keep_first || keep_last) {
        // Shared only when it reads a file: a copy then shows the same bytes (as above). FEX packs a 32-bit program's
        // mappings 4 KiB apart, so Chromium's read-only shared map of icudtl.dat (Tomb Raider's CEF) ended inside a
        // host page another mapping used, and was refused.
        if (shared && (anon || prot != PINGUIN_PROT_READ)) {
            pthread_mutex_unlock(&p->lock);
            pinguin_log(p, "mmap of %llu KiB shared (prot %d) at 0x%llx refused: a host page at its edge holds another "
                        "mapping", (unsigned long long)(len >> 10), (int)prot, (unsigned long long)lo);
            return -PINGUIN_EINVAL;
        }
        // Edge host pages that other ranges still use keep their memory: the new bytes are written in place.
        uint64_t in_s = keep_first ? start + page : start, in_e = keep_last ? end - page : end;
        if (in_s < in_e) pinguin_filemem_forget(in_s, in_e - in_s);
        if (in_s < in_e &&
            mmap((void *)(uintptr_t)in_s, in_e - in_s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0) == MAP_FAILED) {
            int e = HOSTERR();
            pthread_mutex_unlock(&p->lock);
            return e;
        }
        // The interior is private scratch space even for a fixed mapping between two live subpages.
        // Leave those edge pages and their neighbours on their original backing.
        if (!shared && in_s < in_e && pinguin_filemem_wanted(in_e - in_s))
            pinguin_filemem_map(in_s, in_e - in_s, PROT_READ | PROT_WRITE);
        // The interior was just mapped and reads as zero: only the kept edge pages may hold old bytes. Zeroing the
        // whole range wrote every page of a large mapping placed next to another, where Linux writes none. The edge
        // pages are always zeroed: skipping one that the host called absent (never written) corrupted .NET's GC heap
        // on the iPhone (RimWorld, a bad object header in gc_heap::mark_object_simple1).
        if (keep_first) pinguin_mprotect((void *)(uintptr_t)start, page, PROT_READ | PROT_WRITE);
        if (keep_last) pinguin_mprotect((void *)(uintptr_t)(end - page), page, PROT_READ | PROT_WRITE);
        if (keep_first) {
            uint64_t e = start + page < hi ? start + page : hi;
            memset((void *)(uintptr_t)lo, 0, e - lo);
            atomic_fetch_add_explicit(&pinguin_stats.zeros_written, e - lo, memory_order_relaxed);
        }
        if (keep_last && !(keep_first && end - page == start)) {
            uint64_t s = end - page > lo ? end - page : lo;
            memset((void *)(uintptr_t)s, 0, hi - s);
            atomic_fetch_add_explicit(&pinguin_stats.zeros_written, hi - s, memory_order_relaxed);
        }
        for (uint64_t done = 0; !anon && done < len;) {
            ssize_t n = pread(host_fd, (char *)(uintptr_t)lo + done, len - done, (off_t)(offset + done));
            if (n <= 0) break;
            done += (uint64_t)n;
        }
        insert_range(p, lo, hi, prot, flags);
        if (c) lend_to_child(p, c, lo, hi, prot, flags);
        if (p->family) pinguin_family_placed(p, start, end);
        if (in_s < in_e) pinguin_mprotect((void *)(uintptr_t)in_s, in_e - in_s, host_prot(prot));
        if (keep_first) apply_page_prot(p, start);
        if (keep_last) apply_page_prot(p, end - page);
        pthread_mutex_unlock(&p->lock);
        if (anon) atomic_fetch_add_explicit(&pinguin_stats.mmap_anon_fixed, hi - lo, memory_order_relaxed);
        if (anon) atomic_fetch_add_explicit(&pinguin_stats.mmap_anon, hi - lo, memory_order_relaxed);
        pinguin_watch_range_changed(lo, hi, true, prot);
        return (int64_t)(in_low ? lo - p->low_base : lo);
    }
    int hflags = shared && !copy ? MAP_SHARED : MAP_PRIVATE;
    if (anon || copy) hflags |= MAP_ANONYMOUS;
    if (fixed) hflags |= MAP_FIXED;
    int hprot = host_prot(prot);
    int wanted = copy ? PROT_READ | PROT_WRITE : hprot, file = anon || copy ? -1 : host_fd;
    off_t from = anon || copy ? 0 : (off_t)(offset - head);
    size_t length = size + (simulated && !fixed ? page : 0);
    // A runtime can ask for space near its code. Keep the existing limit for guest hints. With simulated large pages
    // too, as iOS honours a free hint: the hint is page-aligned, so the mapping needs no slack to align it there.
    bool preferred = !fixed && addr && size < (256u << 20) && addr <= pinguin_host_va_top() - size;
    void *at = MAP_FAILED;
    if (fixed) pinguin_filemem_forget(start, length);
    bool at_hint = false;  // simulated pages: placed exactly at the hint, already aligned
    if (fixed || preferred) {
        void *hint = (void *)(uintptr_t)(fixed ? start : down(addr));
        size_t hint_length = preferred && simulated ? size : length;
        at = mmap(hint, hint_length, wanted, hflags, file, from);
        if (preferred && simulated && at != MAP_FAILED && !(at_hint = at == hint)) {
            munmap(at, hint_length);
            at = MAP_FAILED;
        }
    }
    if (at == MAP_FAILED && !fixed)
        at = pinguin_host_map_anywhere(length, align, residue, wanted, hflags, file, from);
    if (at == MAP_FAILED) { int e = HOSTERR(); pthread_mutex_unlock(&p->lock); return e; }
    pinguin_prot_note(at, at_hint ? size : length, wanted, 0, "mmap");
    if (simulated && !fixed && !at_hint) {
        // Real hosts with large pages align every mapping to them.
        uint64_t raw = (uint64_t)(uintptr_t)at, aligned = (raw + page - 1) & ~(page - 1);
        if (aligned > raw) munmap(at, aligned - raw);
        if (aligned + size < raw + size + page) munmap((void *)(uintptr_t)(aligned + size), raw + page - aligned);
        if (aligned > raw && !anon && !copy) {
            // Trimming the unaligned prefix shifted the file offset by (aligned - raw); remap at exact `from`.
            if (mmap((void *)(uintptr_t)aligned, size, wanted, hflags | MAP_FIXED, file, from) == MAP_FAILED) {
                int e = HOSTERR();
                munmap((void *)(uintptr_t)aligned, size);
                pthread_mutex_unlock(&p->lock);
                return e;
            }
        }
        at = (void *)(uintptr_t)aligned;
    }
    // A private copy at a misaligned file offset costs as much anonymous RAM as a heap allocation.
    // Leave direct file mappings alone: they already have their original backing.
    if ((anon || copy) && !shared && pinguin_filemem_wanted(size))
        pinguin_filemem_map((uint64_t)(uintptr_t)at, size, wanted);
    if (!anon && !copy && !shared) {
        // A host page that reaches the end of the file is plain memory filled from the file instead: on Darwin a
        // write or read past EOF in a file-backed page faults ("pagein error"), and with 4 KiB guest pages on 16 KiB
        // host pages the loader zero-fills a segment's tail (or maps its .bss) inside such a page.
        struct stat st;
        uint64_t base_off = offset - head;
        if (!fstat(host_fd, &st) && base_off + size > (uint64_t)st.st_size) {
            uint64_t valid = (uint64_t)st.st_size > base_off ? (uint64_t)st.st_size - base_off : 0;
            uint64_t whole = valid & ~(page - 1);  // host pages lying wholly within the file stay file-backed
            char *tail = (char *)at + whole;
            if (mmap(tail, size - whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                int e = HOSTERR();
                unmap_host_range(p, (uint64_t)(uintptr_t)at, size);
                pthread_mutex_unlock(&p->lock);
                return e;
            }
            for (uint64_t done = 0; whole + done < valid;) {
                ssize_t n = pread(host_fd, tail + done, valid - whole - done, (off_t)(base_off + whole + done));
                if (n <= 0) break;
                done += (uint64_t)n;
            }
            if (hprot != (PROT_READ | PROT_WRITE)) pinguin_mprotect(tail, size - whole, hprot);
        }
    }
    if (copy) {
        uint64_t want = len + head;
        ssize_t n = pread(host_fd, at, want - head, (off_t)offset);
        (void)n;
        if (head) memmove((char *)at + head, at, want - head), memset(at, 0, head);
        if (hprot != (PROT_READ | PROT_WRITE)) pinguin_mprotect(at, size, hprot);
    }
    uint64_t base = (uint64_t)(uintptr_t)at;
    if (!fixed) { lo = base + head + lead; hi = lo + up4(len); }
    insert_range(p, lo, hi, prot, flags);
    if (c) lend_to_child(p, c, lo, hi, prot, flags);
    if (fixed && p->family) pinguin_family_placed(p, down(lo), up(hi));
    if (shared && !anon && !copy && host_fd >= 0) {
        struct stat st;
        if (!fstat(host_fd, &st) && st.st_ino) {
            size_t idx = first_after(p, lo);
            if (idx < p->nmaps && p->maps[idx].start == lo) {
                p->maps[idx].shm_dev = (uint64_t)st.st_dev;
                p->maps[idx].shm_ino = (uint64_t)st.st_ino;
                p->maps[idx].shm_off = offset;
            }
        }
    }
    coalesce(p, lo, hi);
    pthread_mutex_unlock(&p->lock);
    if (anon) {
        atomic_fetch_add_explicit(&pinguin_stats.mmap_anon, hi - lo, memory_order_relaxed);
        if (fixed) atomic_fetch_add_explicit(&pinguin_stats.mmap_anon_fixed, hi - lo, memory_order_relaxed);
    }
    if (fixed) pinguin_watch_range_changed(lo, hi, true, prot);
    // Said aloud: a fault past FEX's return stack looks the same whether or not the walls were placed.
    if (lead && !keep_offset)
        pinguin_log(p, "pid %d: return stack walls placed, from 0x%llx", p->pid, (unsigned long long)lo);
    uint64_t ret = base + head + lead;
    return (int64_t)(in_low ? ret - p->low_base : ret);
}

// Gives up host pages of p's: at once, or when the turn's child c no longer uses them (caller holds p->lock).
static void give_up(struct pinguin_proc *p, struct pinguin_proc *c, uint64_t start, uint64_t end) {
    if (c && child_holds(p, c, start, end)) {
        drop_for_child(p, start, end);
        return;
    }
    if (c) take_back_lent(p, c, start, end);
    unmap_host_range(p, start, end - start);
}

// While new mappings go to the file (core/filemem.c), the private anonymous memory the guest gives back: the bytes
// written in RAM, or the size kept in the file. A new mapping may take that much again in RAM instead of passing
// through the file. Not for a family member (core/family.c): what it unmaps another member may keep, and the live
// image there may be another's. Caller holds p->lock.
static void count_given_back(const struct pinguin_mapping *m, uint64_t s, uint64_t e) {
    // A reservation larger than the file's 256 MiB pieces is no buffer: not walked under the lock.
    if (e - s < (128u << 10) || e - s > (256u << 20) || m->inherited || m->pool || (m->flags & PINGUIN_MAP_SHARED) ||
        !(m->flags & PINGUIN_MAP_ANONYMOUS) || !pinguin_filemem_recycling())
        return;
    if (pinguin_filemem_backs(s, e - s)) {
        pinguin_filemem_recycled(e - s, true);
        return;
    }
    uint64_t page = pinguin_host_page_size(), written = 0;
    unsigned char present[1024];
    for (uint64_t at = s; at + page <= e;) {
        uint64_t n = (e - at) / page < sizeof(present) ? (e - at) / page : sizeof(present);
        if (pinguin_host_page_presence((const void *)(uintptr_t)at, n * page, present)) return;
        for (uint64_t k = 0; k < n; k++) written += present[k] ? page : 0;
        at += n * page;
    }
    pinguin_filemem_recycled(written, false);
}

int pinguin_mm_unmap(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    if (addr & 4095) return -PINGUIN_EINVAL;
    struct pinguin_proc *c = turn_child(p);
    addr = pinguin_mm_low_to_host(p, addr);
    uint64_t page = pinguin_mm_page();
    uint64_t lo = addr, hi = up4(addr + len), start = down(lo), end = up(hi);
    pthread_mutex_lock(&p->lock);
    if (overlaps_pool(p, start, end)) { pthread_mutex_unlock(&p->lock); return -PINGUIN_EINVAL; }
    atomic_fetch_add_explicit(&pinguin_stats.munmap_bytes, hi - lo, memory_order_relaxed);
    // Host pages wholly inside the range lose every guest range: release the ones the guest owns. The rest of the
    // address space belongs to the layer, and inherited ranges belong to a frozen parent.
    // Each host page once: two ranges can share one, and the host may place something there as soon as it is given
    // back (pinguin_mm_release_mappings).
    uint64_t in_s = lo == start ? start : start + page, in_e = hi == end ? end : end - page, given_to = 0;
    for (size_t i = in_s < in_e ? first_after(p, in_s) : p->nmaps; i < p->nmaps && p->maps[i].start < in_e; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (m->inherited) continue;
        uint64_t s = down(m->start > in_s ? m->start : in_s), e = up(m->end < in_e ? m->end : in_e);
        if (s < given_to) s = given_to;
        if (s >= e || overlaps_inherited(p, s, e)) continue;
        if (!c && !p->family) count_given_back(m, s, e);
        give_up(p, c, s, e);
        given_to = e;
    }
    bool edge_first = lo != start, edge_last = hi != end && !(edge_first && end - page == start);
    bool first_owned = edge_first && !overlaps_inherited(p, start, start + page);
    bool last_owned = edge_last && !overlaps_inherited(p, end - page, end);
    // During a turn, an edge host page the child may use keeps its access as it is.
    bool hold_first = edge_first && c && child_holds(p, c, start, start + page);
    bool hold_last = edge_last && c && child_holds(p, c, end - page, end);
    remove_range(p, lo, hi);
    // A host page at the range's edge that p still maps there stays placed: another member mapping beside it must
    // keep p's bytes apart. Unplacing it whole let one member's mapping overwrite another's first 4 KiB.
    if (p->family) {
        uint64_t from = edge_first && any_overlap(p, start, start + page) ? start + page : start;
        uint64_t to = edge_last && any_overlap(p, end - page, end) ? end - page : end;
        if (from < to) pinguin_family_unplaced(p, from, to);
    }
    // Edge host pages stay while another range uses them.
    if (edge_first && (hold_first ? !any_overlap(p, start, start + page) : !apply_page_prot(p, start)) && first_owned)
        give_up(p, c, start, start + page);
    if (edge_last && (hold_last ? !any_overlap(p, end - page, end) : !apply_page_prot(p, end - page)) && last_owned)
        give_up(p, c, end - page, end);
    pthread_mutex_unlock(&p->lock);
    forget_code(lo, hi);
    pinguin_watch_range_changed(lo, hi, true, 0);
    return 0;
}

// What a host page holds of p's ranges: the access they give it, and what that means for a fork.
struct held_page {
    int access;
    bool plain;      // only anonymous memory
    bool shared;     // some of it is shared, and a child's writes there are for everyone
    uint64_t saved;  // how many bytes of it the fork's snapshot covers: those private and writable
};

static struct held_page page_holds(struct pinguin_proc *p, uint64_t pg) {
    uint64_t page = pinguin_mm_page();
    struct held_page h = {0, true, false, 0};
    bool held = false;
    for (size_t i = first_after(p, pg); i < p->nmaps && p->maps[i].start < pg + page; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        h.access |= host_prot(m->prot);
        held |= tracked(m);
        h.plain &= (m->flags & PINGUIN_MAP_ANONYMOUS) != 0;
        h.shared |= (m->flags & PINGUIN_MAP_SHARED) != 0;
        if ((m->prot & PINGUIN_PROT_WRITE) && !(m->flags & PINGUIN_MAP_SHARED))
            h.saved += (m->end < pg + page ? m->end : pg + page) - (m->start > pg ? m->start : pg);
    }
    if (held && reports_neighbours(p)) h.access &= ~PROT_WRITE;
    return h;
}

void pinguin_mm_reprotect(struct pinguin_proc *p, uint64_t pg) {
    pthread_mutex_lock(&p->lock);
    pinguin_mprotect((void *)(uintptr_t)pg, pinguin_mm_page(), page_holds(p, pg).access);
    pthread_mutex_unlock(&p->lock);
}

// A fork child changing the protection of memory that is its parent's. Where its parent's protection is not enough for
// it (glibc growing a heap, FEX releasing a page it watches) the host page is opened for it. What a page it may write
// held is kept where the fork's snapshot does not cover it, and the parent gets that and its protection back.
static void open_inherited(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_proc *parent = p->frozen_parent;
    uint64_t page = pinguin_mm_page();
    for (uint64_t pg = start; pg < end; pg += page) {
        if (!overlaps_inherited(p, pg, pg + page)) {
            apply_page_prot(p, pg);
            continue;
        }
        if (!parent) continue;
        pthread_mutex_lock(&parent->lock);
        struct held_page theirs = page_holds(parent, pg);
        pthread_mutex_unlock(&parent->lock);
        struct held_page ours = page_holds(p, pg);
        bool more = ours.access & ~theirs.access;
        bool unsaved = (ours.access & PROT_WRITE) && !theirs.shared && theirs.saved < page;
        if (!p->shares_memory && (more || unsaved) &&
            !pinguin_fork_keep_page(parent, pg, theirs.plain && ours.plain))
            continue;
        if (more) pinguin_mprotect((void *)(uintptr_t)pg, page, ours.access | theirs.access);
    }
}

int pinguin_mm_protect(struct pinguin_proc *p, uint64_t addr, uint64_t len, int prot) {
    if (addr & 4095) return -PINGUIN_EINVAL;
    struct pinguin_proc *c = turn_child(p);
    addr = pinguin_mm_low_to_host(p, addr);
    uint64_t page = pinguin_mm_page();
    uint64_t lo = addr, hi = up4(addr + len), start = down(lo), end = up(hi);
    // The host protection is the child's too: a page it may use keeps it until the child no longer does.
    if (c) {
        pthread_mutex_lock(&p->lock);
        bool held = child_holds(p, c, start, end);
        pthread_mutex_unlock(&p->lock);
        if (held) pinguin_fork_turn_end(pinguin_current_ctx(), "changing the protection of memory it uses");
    }
    // Memory the family shares as one mapping and that p now may write: a view per member first.
    if (p->family && (prot & PINGUIN_PROT_WRITE)) {
        pthread_mutex_lock(&p->lock);
        size_t i = first_after(p, lo);
        bool private = i < p->nmaps && p->maps[i].start < hi && !(p->maps[i].flags & PINGUIN_MAP_SHARED);
        int old = private ? p->maps[i].prot : 0;
        bool anon = private && (p->maps[i].flags & PINGUIN_MAP_ANONYMOUS);
        pthread_mutex_unlock(&p->lock);
        if (private) pinguin_family_open(p, start, end, anon, old);
    }
    pthread_mutex_lock(&p->lock);
    if (!owned(p, lo, hi)) { pthread_mutex_unlock(&p->lock); return -PINGUIN_ENOMEM; }
    if (p->family) family_owned(p, start, end);
    if (overlaps_pool(p, start, end)) { pthread_mutex_unlock(&p->lock); return -PINGUIN_EINVAL; }
    bool inherited = overlaps_inherited(p, start, end);
    // Every entry of the range takes the new protection, keeping its flags and whose memory it is.
    if (!split_at(p, lo) || !split_at(p, hi)) { pthread_mutex_unlock(&p->lock); return -PINGUIN_ENOMEM; }
    for (size_t i = first_after(p, lo); i < p->nmaps && p->maps[i].start < hi; i++)
        if (p->maps[i].start >= lo && p->maps[i].end <= hi) {
            p->maps[i].wx |= (prot & PINGUIN_PROT_WRITE) && (prot & PINGUIN_PROT_EXEC);
            p->maps[i].prot = prot;
        }
    if (inherited && (prot & (PINGUIN_PROT_READ | PINGUIN_PROT_WRITE | PINGUIN_PROT_EXEC))) open_inherited(p, start, end);
    if (!inherited) {
        uint64_t in_s = lo == start ? start : start + page, in_e = hi == end ? end : end - page;
        if (in_s < in_e && pinguin_mprotect((void *)(uintptr_t)in_s, in_e - in_s, host_prot(prot))) {
            int e = HOSTERR();
            pthread_mutex_unlock(&p->lock);
            return e;
        }
        if (lo != start) apply_page_prot(p, start);
        if (hi != end && end - page != start) apply_page_prot(p, end - page);
        else if (hi != end && lo == start) apply_page_prot(p, start);
    }
    coalesce(p, lo, hi);
    pthread_mutex_unlock(&p->lock);
    pinguin_watch_range_changed(lo, hi, false, prot);
    return 0;
}

// Executable file mappings, newest last, so crash logs can name the library and offset of a pc.
struct code_file { uint64_t start, end, offset; char path[200]; };
static struct code_file code_files[4096];
static size_t code_files_next;
static pthread_mutex_t code_files_lock = PTHREAD_MUTEX_INITIALIZER;

void pinguin_mm_note_code(uint64_t start, uint64_t len, uint64_t offset, const char *path) {
    pthread_mutex_lock(&code_files_lock);
    struct code_file *c = &code_files[code_files_next++ % 4096];
    c->start = start;
    c->end = start + len;
    c->offset = offset;
    snprintf(c->path, sizeof(c->path), "%s", path ? path : "?");
    pthread_mutex_unlock(&code_files_lock);
}

// Unmapped code no longer names its range: a later image or JIT buffer there must not be reported as the old file.
static void forget_code(uint64_t start, uint64_t end) {
    pthread_mutex_lock(&code_files_lock);
    size_t n = code_files_next < 4096 ? code_files_next : 4096;
    for (size_t k = 0; k < n; k++) {
        struct code_file *c = &code_files[k];
        if (c->start < end && c->end > start) c->end = c->start;
    }
    pthread_mutex_unlock(&code_files_lock);
}

bool pinguin_mm_describe_pc(uint64_t pc, char *out, size_t cap) {
    bool found = false;
    pthread_mutex_lock(&code_files_lock);
    size_t n = code_files_next < 4096 ? code_files_next : 4096;
    for (size_t k = 0; k < n && !found; k++) {
        struct code_file *c = &code_files[(code_files_next - 1 - k) % 4096];
        if (pc >= c->start && pc < c->end) {
            snprintf(out, cap, "%s+0x%llx", c->path, (unsigned long long)(pc - c->start + c->offset));
            found = true;
        }
    }
    pthread_mutex_unlock(&code_files_lock);
    return found;
}

static void mapping_text(const struct pinguin_mapping *m, char *out, size_t cap) {
    if (!m) { snprintf(out, cap, "nothing"); return; }
    snprintf(out, cap, "0x%llx-0x%llx %c%c%c", (unsigned long long)m->start, (unsigned long long)m->end,
             m->prot & PINGUIN_PROT_READ ? 'r' : '-', m->prot & PINGUIN_PROT_WRITE ? 'w' : '-', m->prot & PINGUIN_PROT_EXEC ? 'x' : '-');
}

bool pinguin_mm_describe_page(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap) {
    pthread_mutex_lock(&p->lock);
    bool writable = pinguin_mm_describe_page_locked(p, addr, out, cap);
    pthread_mutex_unlock(&p->lock);
    return writable;
}

bool pinguin_mm_describe_page_locked(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap) {
    addr = pinguin_mm_low_to_host(p, addr);
    uint64_t page = pinguin_mm_page(), pg = addr & ~(page - 1);
    size_t n = 0;
    bool writable = false;
    out[0] = 0;
    for (size_t i = 0; i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (!overlaps(m, pg, pg + page)) continue;
        if (m->start <= addr && addr < m->end) writable = m->prot & PINGUIN_PROT_WRITE;
        if (n < cap)
            n += (size_t)snprintf(out + n, cap - n, " 0x%llx-0x%llx %c%c%c%s%s", (unsigned long long)m->start,
                                  (unsigned long long)m->end, m->prot & PINGUIN_PROT_READ ? 'r' : '-',
                                  m->prot & PINGUIN_PROT_WRITE ? 'w' : '-', m->prot & PINGUIN_PROT_EXEC ? 'x' : '-',
                                  m->wx ? " wx" : "", m->inherited ? " inherited" : "");
    }
    return writable;
}

void pinguin_mm_describe_addr(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap) {
    addr = pinguin_mm_low_to_host(p, addr);
    const struct pinguin_mapping *below = NULL, *above = NULL;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (addr >= m->start && addr < m->end) { below = above = m; break; }
        if (m->end <= addr && (!below || m->end > below->end)) below = m;
        if (m->start > addr && (!above || m->start < above->start)) above = m;
    }
    char lo[64], hi[64];
    mapping_text(below, lo, sizeof(lo));
    mapping_text(above, hi, sizeof(hi));
    if (below && below == above) snprintf(out, cap, "in %s", lo);
    else snprintf(out, cap, "between %s and %s", lo, hi);
    pthread_mutex_unlock(&p->lock);
}

struct mm_report { char *out; size_t cap, len; uint64_t buckets[5]; };

static void report_proc(struct pinguin_proc *p, void *arg) {
    struct mm_report *r = arg;
    uint64_t total = 0, biggest = 0;
    size_t n = 0;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++) {
        if (p->maps[i].inherited) continue;
        uint64_t s = p->maps[i].end - p->maps[i].start;
        total += s;
        if (s > biggest) biggest = s;
        n++;
        r->buckets[s < (1u << 20) ? 0 : s < (16u << 20) ? 1 : s < (128u << 20) ? 2 : s < (1u << 30) ? 3 : 4] += s;
    }
    pthread_mutex_unlock(&p->lock);
    if (total < (256ull << 20) || r->len >= r->cap) return;
    const char *name = strrchr(p->exe, '/');
    name = name ? name + 1 : p->exe;
    r->len += (size_t)snprintf(r->out + r->len, r->cap - r->len, " %d %s %llu MiB in %zu (largest %llu MiB);", p->pid,
                               name, (unsigned long long)(total >> 20), n, (unsigned long long)(biggest >> 20));
    if (r->len > r->cap) r->len = r->cap;
}

// Guest processes holding 256 MiB or more, and all guest memory by mapping size.
static void mm_report(char *out, size_t cap) {
    struct mm_report r = {out, cap, 0, {0}};
    out[0] = 0;
    pinguin_procs_for_each(report_proc, &r);
    if (r.len < cap)
        snprintf(out + r.len, cap - r.len, " by size: <1M %llu, <16M %llu, <128M %llu, <1G %llu, >=1G %llu MiB",
                 (unsigned long long)(r.buckets[0] >> 20), (unsigned long long)(r.buckets[1] >> 20),
                 (unsigned long long)(r.buckets[2] >> 20), (unsigned long long)(r.buckets[3] >> 20),
                 (unsigned long long)(r.buckets[4] >> 20));
}

SYS(mmap) {
    UNUSED_ARGS;
    pinguin_note_map_call(ctx, 1, a1);
    struct pinguin_proc *p = PROC(ctx);
    int flags = (int)a3;
    int host_fd = -1;
    struct pinguin_file *f = NULL;
    if (!(flags & PINGUIN_MAP_ANONYMOUS)) {
        f = pinguin_fd_get(p, (int)a4);
        if (!f) return -PINGUIN_EBADF;
        // The layer's devices map nothing: alsa-lib then reads a sound card's status through ioctls.
        if (f->kind != PINGUIN_FILE_HOST || f->device) { pinguin_file_unref(f); return -PINGUIN_ENODEV; }
        host_fd = f->host_fd;
    }
    if (a5 & 4095) { if (f) pinguin_file_unref(f); return -PINGUIN_EINVAL; }
    int64_t r = pinguin_mm_map(p, a0, a1, (int)a2, flags, host_fd, a5);
    if (r >= 0) {
        uint64_t at = pinguin_mm_low_to_host(p, (uint64_t)r);
        pinguin_mm_note_given(p->pid, at, at + ((a1 + 4095) & ~4095ull), 4);
    }
    if (pinguin_ipc_trace && f && r != -PINGUIN_EEXIST && a0 < LOW_APERTURE_SIZE && a1 >= (128u << 10) &&
        (flags & PINGUIN_MAP_FIXED_NOREPLACE) && (flags & PINGUIN_MAP_SHARED) &&
        __atomic_fetch_add(&p->ipc_shared, 1, __ATOMIC_RELAXED) < 16)
        pinguin_log(p, "ipc shared: pid %d tid %d bytes %llu prot %d %s result %lld",
                    p->pid, ctx->thread->tid, (unsigned long long)a1, (int)a2,
                    r < 0 ? "failed" : "mapped", (long long)(r < 0 ? r : 0));
    if (f && r >= 0 && (a2 & PINGUIN_PROT_EXEC)) pinguin_mm_note_code((uint64_t)r, a1, a5, f->guest_path);
    // Large requests that fail are worth a line: every guest process shares the host's address space (Chromium
    // reserves gigabytes of it), and the failure otherwise only shows as the program's own out-of-memory error.
    // Reservations of a gigabyte or more are logged with their caller, to see which code holds the address space.
    // Small requests refused for lack of space get a few lines too: Steam's client stopped with "OUT OF MEMORY"
    // after a 15 MiB mapping failed, and nothing here said so.
    static atomic_int small_refusals;
    bool exhausted = r == -PINGUIN_ENOMEM && a1 < (64u << 20) && atomic_fetch_add(&small_refusals, 1) < 3;
    // EEXIST only answers MAP_FIXED_NOREPLACE's question, which a program may ask thousands of times: FEX looks for its
    // stack below another process's one page at a time, and a report for each made starting a program take 7 s.
    bool refused = r < 0 && r != -PINGUIN_EEXIST && a1 >= (64u << 20) &&
                   __atomic_fetch_add(&p->large_refusals, 1, __ATOMIC_RELAXED) < 40;
    if (refused || exhausted || (r >= 0 && a1 >= (1ull << 30))) {
        int64_t mapped, peak;
        pinguin_mm_stats(&mapped, &peak);
        char caller[256] = "";
        if (!pinguin_mm_describe_pc(ctx->x[30], caller, sizeof(caller))) snprintf(caller, sizeof(caller), "%s", p->exe);
        if (r >= 0)
            pinguin_log(p, "pid %d: mmap of %llu MiB (prot %d, flags 0x%x) from %s at 0x%llx; hint 0x%llx; %lld MiB mapped", p->pid,
                   (unsigned long long)(a1 >> 20), (int)a2, flags, caller, (unsigned long long)r,
                   (unsigned long long)a0, (long long)(mapped >> 20));
        else {
            char host[256], limits[256];
            pinguin_host_address_space(host, sizeof(host));
            pinguin_host_raise_limits(limits, sizeof(limits));
            pinguin_log(p, "pid %d: mmap of %llu MiB (prot %d, flags 0x%x) from %s failed with %lld; hint 0x%llx, %llu KiB; "
                        "%lld MiB mapped; %s; %s", p->pid, (unsigned long long)(a1 >> 20), (int)a2, flags, caller,
                        (long long)r, (unsigned long long)a0, (unsigned long long)(a1 >> 10), (long long)(mapped >> 20),
                        host, limits);
            static atomic_int mapped_once;
            if (!atomic_exchange(&mapped_once, 1)) {
                char map[768];
                pinguin_host_address_map(map, sizeof(map));
                pinguin_log(p, "host address space %s", map);
                mm_report(map, sizeof(map));
                pinguin_log(p, "guest memory:%s", map);
            }
        }
    }
    if (f) pinguin_file_unref(f);
    return r;
}

SYS(munmap) {
    UNUSED_ARGS;
    pinguin_note_map_call(ctx, 0, a1);
    return pinguin_mm_unmap(PROC(ctx), a0, a1);
}
SYS(mprotect) { UNUSED_ARGS; return pinguin_mm_protect(PROC(ctx), a0, a1, (int)a2); }

// 1/1024 of the host's address space, between 64 KiB and 512 MiB: 512 MiB with the 512 GiB iOS gives an app that may
// extend it, 64 MiB with 64 GiB.
uint64_t pinguin_brk_room(void) {
    static uint64_t room;
    uint64_t r = __atomic_load_n(&room, __ATOMIC_RELAXED);
    if (r) return r;
    uint64_t top = pinguin_host_va_top(), bottom = pinguin_host_va_bottom();
    r = top > bottom ? (top - bottom) / 1024 : 0;
    if (r > (512ull << 20)) r = 512ull << 20;
    r &= ~((1ull << 20) - 1);
    if (r < (64u << 10)) r = 64u << 10;
    __atomic_store_n(&room, r, __ATOMIC_RELAXED);
    return r;
}

// The break grows into the room held after the program image, until it meets a mapping the guest made there, as on
// Linux. glibc's malloc keeps its main heap in one piece. When brk never grew, that heap was 1 MiB mmap islands, each
// ending at a hole, and a read past the end of a buffer near an island's end faulted where Linux reads on into the
// heap: Steam's window icon (4-byte pixels that libX11 reads as 8-byte longs) crashed the client.
SYS(brk) {
    UNUSED_ARGS;
    static pthread_mutex_t grow = PTHREAD_MUTEX_INITIALIZER;
    struct pinguin_proc *p = PROC(ctx);
    pthread_mutex_lock(&grow);
    pthread_mutex_lock(&p->lock);
    uint64_t start = p->brk_start, cur = p->brk_cur, end = p->brk_end;
    bool own = p->brk_room;  // a fork child only borrows its parent's room
    pthread_mutex_unlock(&p->lock);
    uint64_t want = a0, need = up(want);
    if (!own || want < start || want - start > pinguin_brk_room()) {
        pthread_mutex_unlock(&grow);
        return (long)cur;
    }
    if (need > end &&
        pinguin_mm_map(p, end, need - end, PINGUIN_PROT_READ | PINGUIN_PROT_WRITE,
                       PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | PINGUIN_MAP_FIXED_NOREPLACE, -1, 0) < 0) {
        pthread_mutex_unlock(&grow);
        return (long)cur;
    }
    if (need < end) pinguin_mm_unmap(p, need, end - need);
    pthread_mutex_lock(&p->lock);
    p->brk_cur = want;
    p->brk_end = need;
    pthread_mutex_unlock(&p->lock);
    pthread_mutex_unlock(&grow);
    return (long)want;
}

// mremap's copy into the new mapping. Linux moves the pages; here they are copied, but only the host pages written in
// anonymous memory: one never written reads as zero, as the new mapping does. Copying them all wrote every page of a
// mostly untouched allocation (an allocator grows a large block with mremap), and each became memory the app pays for.
static bool nothing_in(const void *at, size_t len) {
    const uint64_t *w = at;
    for (size_t i = 0; i < len / sizeof(*w); i++)
        if (w[i]) return false;
    return true;
}

static void move_contents(struct pinguin_proc *p, uint64_t to, uint64_t from, uint64_t len) {
    atomic_fetch_add_explicit(&pinguin_stats.mremap_bytes, len, memory_order_relaxed);
    bool anonymous = true;
    pthread_mutex_lock(&p->lock);
    for (size_t i = first_after(p, from); i < p->nmaps && p->maps[i].start < from + len; i++)
        if (!(p->maps[i].flags & PINGUIN_MAP_ANONYMOUS) || (p->maps[i].flags & PINGUIN_MAP_SHARED)) anonymous = false;
    pthread_mutex_unlock(&p->lock);
    uint64_t page = pinguin_host_page_size(), first = down(from), last = up(from + len);
    size_t pages = (size_t)((last - first) / page);
    unsigned char chunk[1024];
    uint64_t rescued = 0;
    for (size_t done = 0; anonymous && done < pages;) {
        size_t n = pages - done < sizeof(chunk) ? pages - done : sizeof(chunk);
        uint64_t at = first + done * page;
        if (pinguin_mm_presence((const void *)(uintptr_t)at, n * page, chunk)) break;
        bool in_file = pinguin_filemem_backs(at, n * page);
        for (size_t i = 0; i < n; i++) {
            uint64_t lo = at + i * page, hi = lo + page;
            if (lo < from) lo = from;
            if (hi > from + len) hi = from + len;
            if (!chunk[i]) {
                // A page of the file called absent is read anyway (a hole reads as zero without costing memory): if
                // SEEK_DATA missed one the system wrote back, the copy would lose what it held.
                if (!in_file || !pinguin_filemem_backs(lo, hi - lo) || nothing_in((const void *)(uintptr_t)lo, hi - lo))
                    continue;
                rescued++;
            }
            memcpy((void *)(uintptr_t)(to + (lo - from)), (const void *)(uintptr_t)lo, hi - lo);
            atomic_fetch_add_explicit(&pinguin_stats.mremap_copied, hi - lo, memory_order_relaxed);
        }
        done += n;
        if (done == pages) {
            if (rescued) pinguin_filemem_rescued(rescued);
            return;
        }
    }
    if (rescued) pinguin_filemem_rescued(rescued);
    memcpy((void *)(uintptr_t)to, (const void *)(uintptr_t)from, len);
    atomic_fetch_add_explicit(&pinguin_stats.mremap_copied, len, memory_order_relaxed);
}

SYS(mremap) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    uint64_t guest_old = a0, old = pinguin_mm_low_to_host(p, a0), old_len = up(a1), new_len = up(a2);
    if (old & 4095) return -PINGUIN_EINVAL;
    // MREMAP_FIXED (2): to new_address (a4), replacing what is there; MREMAP_DONTUNMAP (4) keeps the old range. FEX's
    // 32-bit allocator moves a mapping so: it reserves room below 4 GiB, then asks for the move there. Ignoring the
    // destination gave it a host address above 4 GiB, which it marks in a bitset of the pages of 4 GiB: Tomb Raider
    // aborted on "bitset::set: __position (which is 1302444)".
    if (a3 & 2) {
        uint64_t dest = a4;
        if (!(a3 & 1) || (dest & 4095) || !new_len) return -PINGUIN_EINVAL;
        if (dest < guest_old + old_len && guest_old < dest + new_len) return -PINGUIN_EINVAL;  // ranges overlap
        int prot = PINGUIN_PROT_READ | PINGUIN_PROT_WRITE;
        pthread_mutex_lock(&p->lock);
        bool pool = overlaps_pool(p, old, old + old_len);
        for (size_t i = 0; i < p->nmaps; i++)
            if (p->maps[i].start <= old && p->maps[i].end > old) prot = p->maps[i].prot;
        pthread_mutex_unlock(&p->lock);
        if (pool) return -PINGUIN_EINVAL;
        int64_t moved = pinguin_mm_map(p, dest, new_len, prot | PINGUIN_PROT_WRITE,
                                       PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | PINGUIN_MAP_FIXED, -1, 0);
        if (moved < 0) return moved;
        move_contents(p, pinguin_mm_low_to_host(p, (uint64_t)moved), old, a1 < a2 ? a1 : a2);
        if (!(prot & PINGUIN_PROT_WRITE)) pinguin_mm_protect(p, (uint64_t)moved, new_len, prot);
        if (!(a3 & 4)) pinguin_mm_unmap(p, guest_old, old_len);
        return moved;
    }
    if (new_len <= old_len) {
        if (new_len < old_len) pinguin_mm_unmap(p, guest_old + new_len, old_len - new_len);
        return (long)guest_old;
    }
    if (!(a3 & 1)) return -PINGUIN_ENOMEM;  // MREMAP_MAYMOVE
    int prot = PINGUIN_PROT_READ | PINGUIN_PROT_WRITE;
    pthread_mutex_lock(&p->lock);
    bool pool = overlaps_pool(p, old, old + old_len);
    pthread_mutex_unlock(&p->lock);
    if (pool) return -PINGUIN_EINVAL;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].start <= old && p->maps[i].end > old) prot = p->maps[i].prot;
    pthread_mutex_unlock(&p->lock);
    // A mapping below 4 GiB (the aperture) moves within it: the program may count on its address fitting 32 bits.
    int low = old != guest_old ? PINGUIN_MAP_32BIT : 0;
    int64_t fresh = pinguin_mm_map(p, 0, new_len, prot | PINGUIN_PROT_WRITE, PINGUIN_MAP_PRIVATE | PINGUIN_MAP_ANONYMOUS | low,
                                   -1, 0);
    if (fresh < 0) return fresh;
    move_contents(p, pinguin_mm_low_to_host(p, (uint64_t)fresh), old, a1);
    if (!(prot & PINGUIN_PROT_WRITE)) pinguin_mm_protect(p, (uint64_t)fresh, new_len, prot);
    pinguin_mm_unmap(p, guest_old, old_len);
    return fresh;
}

// Zeroes [lo, hi), which lies within one host page that other memory shares (4 KiB guest pages on 16 KiB host
// pages). The page is made writable first, so this never faults while the process lock is held.
// Always written, as in a fixed mapping's edge pages (pinguin_mm_map): the host's word that a page was never written
// is not trusted to mean it reads as zero.
static void zero_part(struct pinguin_proc *p, uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    uint64_t pg = down(lo);
    atomic_fetch_add_explicit(&pinguin_stats.zeros_written, hi - lo, memory_order_relaxed);
    pinguin_mprotect((void *)(uintptr_t)pg, pinguin_mm_page(), PROT_READ | PROT_WRITE);
    memset((void *)(uintptr_t)lo, 0, hi - lo);
    apply_page_prot(p, pg);
}

static bool discardable(const struct pinguin_mapping *m) {
    return !m->inherited && !m->pool && !(m->flags & PINGUIN_MAP_SHARED) && (m->flags & PINGUIN_MAP_ANONYMOUS);
}

// MADV_DONTNEED and MADV_FREE give private anonymous memory back: it reads as zero afterwards. Whole host pages are
// replaced by fresh ones, which releases them. Writing zeros instead (as before) made every page Chromium or glibc
// returned count against the app's memory, and skipped memory that had been made inaccessible first. Other advice is
// only a hint; shared and file-backed memory keeps its contents.
SYS(madvise) {
    UNUSED_ARGS;
    if (a2 != 4 && a2 != 8) return 0;
    if (a0 & 4095) return -PINGUIN_EINVAL;
    struct pinguin_proc *p = PROC(ctx);
    uint64_t start = pinguin_mm_low_to_host(p, a0), end = up4(start + a1), lo = 0, hi = 0;
    atomic_fetch_add_explicit(&pinguin_stats.madvise_asked, end - start, memory_order_relaxed);
    pthread_mutex_lock(&p->lock);
    // Discard changes bytes, not the guest layout. During a reply the child's writable bytes are
    // saved, including sparse holes. A non-writable range has no such copy: wait before touching it.
    if (pinguin_fork_on_turn(ctx->thread)) {
        for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++) {
            if (!discardable(&p->maps[i]) || (p->maps[i].prot & PINGUIN_PROT_WRITE)) continue;
            pthread_mutex_unlock(&p->lock);
            pinguin_fork_turn_end(ctx, "giving back memory it has no copy of");
            pthread_mutex_lock(&p->lock);
            break;
        }
    }
    for (size_t i = first_after(p, start); i < p->nmaps && p->maps[i].start < end; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (!discardable(m)) continue;
        uint64_t s = m->start > start ? m->start : start, e = m->end < end ? m->end : end;
        uint64_t whole = up(s), whole_end = down(e);
        pinguin_mm_note_given(p->pid, s, e, 1);
        if (whole < whole_end) pinguin_family_covers(p, whole, whole_end);  // a fork now copies those views whole
        if (whole < whole_end) {
            // Memory given back reads as zero: fresh anonymous memory, or fresh file pages while keeping it in RAM
            // would leave too little under the limit (core/filemem.c). The guest uses it again in place, often within
            // frames, and in the file each first touch of a page would be a read through the file system. What the
            // file held is punched out either way.
            // A family member's memory there may be another member's too (core/family.c), which keeps it: fresh
            // pages add to the footprint as a new mapping does.
            bool backed = pinguin_filemem_backs(whole, whole_end - whole);
            bool in_file = (p->family ? backed || pinguin_filemem_wanted(whole_end - whole)
                                      : pinguin_filemem_wanted_in_place(whole_end - whole, backed)) &&
                           pinguin_filemem_map(whole, whole_end - whole, host_prot(m->prot));
            if (!in_file && backed) pinguin_filemem_forget(whole, whole_end - whole);
            if (!in_file && mmap((void *)(uintptr_t)whole, whole_end - whole, host_prot(m->prot),
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                int err = HOSTERR();
                forget_dormant(p, start, end);  // part of it may be fresh pages already
                pthread_mutex_unlock(&p->lock);
                return err;
            }
            pinguin_prot_note((void *)(uintptr_t)whole, whole_end - whole, host_prot(m->prot), 0, "madvise");
            atomic_fetch_add_explicit(&pinguin_stats.madvise_freed, whole_end - whole, memory_order_relaxed);
            zero_part(p, s, whole);
            zero_part(p, whole_end, e);
        } else if (whole == whole_end) {
            zero_part(p, s, whole);
            zero_part(p, whole, e);
        } else {
            zero_part(p, s, e);
        }
        if (!hi || s < lo) lo = s;
        if (e > hi) hi = e;
    }
    // Fresh pages replaced a view kept from p's last family there: after, so that a family ending meanwhile (on
    // another thread) cannot keep the old view.
    if (hi) forget_dormant(p, lo, hi);
    pthread_mutex_unlock(&p->lock);
    // The contents changed: translations of them are stale, and their write protection is gone.
    if (hi) pinguin_watch_range_changed(lo, hi, true, 0);
    return 0;
}

// ---- Where memory was given back lately (PINGUIN_SYS_ZEROS) ----
// A page given back while a program still uses it reads zeros afterwards: a munmap, MADV_DONTNEED or fixed mapping
// rounded to a 16 KiB host page over a neighbour's live 4 KiB, or file blocks punched out under live memory
// (core/filemem.c). Mesa asks when a texture upload's blocks came all zero (tools/mesa/patches/0028): Tomb Raider
// showed black walls on the iPhone, and 52 of its 11656 DXT1 uploads came all zero (build 372). The last GIVEN_RING
// give-backs are kept, host ranges and when, and the guest's mmaps: what was given back before the mapping that holds
// the range now was placed belonged to an earlier mapping (a program's startup unmapping at the same address).
#define GIVEN_RING 4096
struct given_back { uint64_t start, end, ns; int pid, kind; };
static struct given_back given[GIVEN_RING];
static uint64_t given_count;
static pthread_mutex_t given_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *const given_names[] = {"munmap", "madvise", "a fixed mapping over it",
                                          "its file blocks punched out", "mapped"};

static uint64_t given_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void pinguin_mm_note_given(int pid, uint64_t start, uint64_t end, int kind) {
    if (start >= end) return;
    uint64_t ns = given_now();
    pthread_mutex_lock(&given_lock);
    given[given_count++ % GIVEN_RING] = (struct given_back){start, end, ns, pid, kind};
    pthread_mutex_unlock(&given_lock);
}

long pinguin_mm_zeros_asked(pinguin_ctx *ctx) {
    static _Atomic uint64_t asked;
    uint64_t n = atomic_fetch_add_explicit(&asked, 1, memory_order_relaxed);
    if (n >= 64 && (n + 1) % 256) return 0;  // the first 64, then one in 256
    struct pinguin_proc *p = PROC(ctx);
    uint64_t guest = ctx->x[0], len = ctx->x[1], what = ctx->x[2];
    uint64_t lo = pinguin_mm_low_to_host(p, guest), hi = lo + len, now = given_now();
    char seen[640] = "";
    size_t at = 0;
    unsigned found = 0;
    pthread_mutex_lock(&given_lock);
    uint64_t kept = given_count < GIVEN_RING ? given_count : GIVEN_RING;
    double span = kept ? (double)(now - given[(given_count - kept) % GIVEN_RING].ns) / 1e9 : 0;
    double mapped = -1;  // when the mapping there now was placed, as far as the ring goes
    for (uint64_t k = 0; k < kept && found < 4; k++) {
        const struct given_back *g = &given[(given_count - 1 - k) % GIVEN_RING];
        if (g->end <= lo || g->start >= hi) continue;
        if (g->kind == 4) {
            mapped = (double)(now - g->ns) / 1e9;
            break;
        }
        found++;
        at += (size_t)snprintf(seen + at, sizeof(seen) - at, "%s%s of 0x%llx-0x%llx by pid %d %.3f s ago",
                               found > 1 ? ", " : "", given_names[g->kind], (unsigned long long)g->start,
                               (unsigned long long)g->end, g->pid, (double)(now - g->ns) / 1e9);
        if (at >= sizeof(seen)) break;
    }
    char since[64] = "";
    if (mapped >= 0) snprintf(since, sizeof(since), ", since it was mapped %.3f s ago", mapped);
    pthread_mutex_unlock(&given_lock);
    char held[160] = "nothing of the process's";
    pthread_mutex_lock(&p->lock);
    size_t i = first_after(p, lo);
    if (i < p->nmaps && p->maps[i].start < hi) {
        const struct pinguin_mapping *m = &p->maps[i];
        snprintf(held, sizeof(held), "%s %s mapping 0x%llx-0x%llx%s%s",
                 m->flags & PINGUIN_MAP_SHARED ? "a shared" : "a private",
                 m->flags & PINGUIN_MAP_ANONYMOUS ? "anonymous" : "file", (unsigned long long)m->start,
                 (unsigned long long)m->end, m->inherited ? " (a frozen parent's)" : "",
                 p->family ? " (in a family)" : "");
    }
    pthread_mutex_unlock(&p->lock);
    pinguin_log(p, "guest memory: pid %d read zeros at 0x%llx (0x%llx here), %llu bytes, for a %llux%llu level %llu "
                "upload, in %s%s; %s%s%s (the last %llu give-backs and mappings, %.1f s)",
                p->pid, (unsigned long long)guest,
                (unsigned long long)lo, (unsigned long long)len, (unsigned long long)(what & 0xffff),
                (unsigned long long)((what >> 16) & 0xffff), (unsigned long long)(what >> 32), held,
                pinguin_filemem_backs(lo, len) ? ", kept in the file" : "", found ? "given back there: " : "",
                found ? seen : "nothing given back there", since, (unsigned long long)kept, span);
    return 0;
}

SYS(mlock) { UNUSED_ARGS; return 0; }
SYS(msync) { UNUSED_ARGS; return msync((void *)(uintptr_t)pinguin_mm_low_to_host(PROC(ctx), a0), a1, MS_SYNC) ? HOSTERR() : 0; }
SYS(mincore) { UNUSED_ARGS; memset((void *)(uintptr_t)pinguin_mm_low_to_host(PROC(ctx), a2), 1, (a1 + pinguin_mm_page() - 1) / pinguin_mm_page()); return 0; }

struct vm_iovec { uint64_t base, len; };

static long process_vm_rw(pinguin_ctx *ctx, int pid, uint64_t liov_addr, uint64_t liovcnt, uint64_t riov_addr,
                          uint64_t riovcnt, uint64_t flags, bool write_remote) {
    if (flags != 0) return -PINGUIN_EINVAL;
    if (liovcnt > 1024 || riovcnt > 1024) return -PINGUIN_EINVAL;
    if (!liovcnt || !riovcnt) return 0;
    struct pinguin_proc *self = PROC(ctx);
    struct pinguin_proc *target = pid == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find(pid);
    if (!target) return -PINGUIN_ESRCH;
    if (target->state == PINGUIN_PROC_ZOMBIE) { pinguin_proc_unref(target); return -PINGUIN_ESRCH; }
    const struct vm_iovec *liov = (const struct vm_iovec *)(uintptr_t)pinguin_mm_low_to_host(self, liov_addr);
    const struct vm_iovec *riov = (const struct vm_iovec *)(uintptr_t)pinguin_mm_low_to_host(self, riov_addr);
    size_t li = 0, ri = 0;
    uint64_t loff = 0, roff = 0;
    int64_t total = 0;
    long err = 0;
    while (li < liovcnt && ri < riovcnt) {
        if (loff >= liov[li].len) { li++; loff = 0; continue; }
        if (roff >= riov[ri].len) { ri++; roff = 0; continue; }
        uint64_t lrem = liov[li].len - loff, rrem = riov[ri].len - roff;
        uint64_t chunk = lrem < rrem ? lrem : rrem;
        uint64_t laddr = pinguin_mm_low_to_host(self, liov[li].base + loff);
        uint64_t raddr = pinguin_mm_low_to_host(target, riov[ri].base + roff);
        bool lok = write_remote ? pinguin_mm_readable(self, laddr, chunk) : pinguin_mm_writable(self, laddr, chunk);
        bool rok = write_remote ? pinguin_mm_writable(target, raddr, chunk) : pinguin_mm_readable(target, raddr, chunk);
        if (!lok || !rok) { err = -PINGUIN_EFAULT; break; }
        // The target's memory may be in its views aside while another member of its family is in place.
        int r = pinguin_family_copy(target, raddr, (void *)(uintptr_t)laddr, chunk,
                                    PINGUIN_FAMILY_WAIT | (write_remote ? PINGUIN_FAMILY_WRITE : 0));
        if (!r) { err = -PINGUIN_EFAULT; break; }
        if (r == -2 && write_remote) memcpy((void *)(uintptr_t)raddr, (const void *)(uintptr_t)laddr, (size_t)chunk);
        else if (r == -2) memcpy((void *)(uintptr_t)laddr, (const void *)(uintptr_t)raddr, (size_t)chunk);
        total += (int64_t)chunk;
        loff += chunk;
        roff += chunk;
    }
    pinguin_proc_unref(target);
    return total ? (long)total : err;
}

SYS(process_vm_readv) { UNUSED_ARGS; return process_vm_rw(ctx, (int)a0, a1, a2, a3, a4, a5, false); }
SYS(process_vm_writev) { UNUSED_ARGS; return process_vm_rw(ctx, (int)a0, a1, a2, a3, a4, a5, true); }

// NUMA memory policy (mbind, get_mempolicy, set_mempolicy): answered as a single-node kernel without CONFIG_NUMA.
SYS(mempolicy) { UNUSED_ARGS; return -PINGUIN_ENOSYS; }

void pinguin_sys_init_mm(void) {
    REG(222, mmap); REG(215, munmap); REG(226, mprotect); REG(214, brk); REG(216, mremap); REG(233, madvise);
    REG(228, mlock); REG(229, mlock); REG(230, mlock); REG(231, mlock); REG(227, msync); REG(232, mincore);
    pinguin_sys_register(235, "mbind", sys_mempolicy);
    pinguin_sys_register(236, "get_mempolicy", sys_mempolicy);
    pinguin_sys_register(237, "set_mempolicy", sys_mempolicy);
    REG(270, process_vm_readv); REG(271, process_vm_writev);
}
