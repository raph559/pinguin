#define _GNU_SOURCE
#include "codewatch.h"
#include "protlog.h"
#include "dispatch.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "translate.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// Guest pages with translated code are kept read-only on the host; a write retires their translations. The entry
// stays after a write has opened the page: threads that faulted on it before it was opened must retry, not receive
// the fault. Chromium's JavaScript engine writes code from several threads, and the loser of that race used to get
// a fatal SIGSEGV (Steam's web helper crashed so after signing in).
//
// A page that keeps being written while its code runs (FEX writes and links the code it emits next to code that is
// running) is left writable after its third opening when PINGUIN_NATIVE_SELFCHECK is set (to the number of openings): each
// lock and open used to retire everything translated from the page, and between the open and the retiring other
// threads wrote and ran new code that still had its old translation. Its translations check their guest code each
// time they are entered instead (core/translate.c).
struct watched { uint64_t page; bool guest_writable, open, checked; unsigned retries, openings; struct watched *next; };
enum { BUCKETS = 4096, MAX_RETRIES = 4096 };
static unsigned check_after;  // openings before a page is left writable; 0 never
static struct watched *table[BUCKETS];
// The 2 MiB regions with a watched page (a hash of the region picks the bit), so that a change to a large range (FEX's
// madvise of its 4 MiB return stack, say) skips the rest instead of taking the lock for each of its pages. Bits are
// set under lock and never cleared.
enum { REGION_SHIFT = 21, REGIONS = 1 << 16 };
static _Atomic uint64_t watched_regions[REGIONS / 64];
static inline size_t region_of(uint64_t addr) { return (addr >> REGION_SHIFT) & (REGIONS - 1); }
static bool region_watched(uint64_t addr) {
    return atomic_load_explicit(&watched_regions[region_of(addr) / 64], memory_order_seq_cst) >> (region_of(addr) % 64) & 1;
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // also orders the protection changes below

static inline size_t bucket(uint64_t page) { return (page / pinguin_mm_page()) & (BUCKETS - 1); }

// Whether any guest page of this host page is writable: with 4 KiB guest pages on 16 KiB host pages the host page
// carries the union of their protections.
static bool page_writable(struct pinguin_proc *p, uint64_t page) {
    uint64_t end = page + pinguin_mm_page();
    bool w = false;
    pthread_mutex_lock(&p->lock);
    size_t lo = 0, hi = p->nmaps;  // the entries are sorted: the first one that ends above the page
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->maps[mid].end <= page) lo = mid + 1; else hi = mid;
    }
    for (size_t i = lo; i < p->nmaps && p->maps[i].start < end && !w; i++) w = p->maps[i].prot & PINGUIN_PROT_WRITE;
    pthread_mutex_unlock(&p->lock);
    return w;
}

// Whether the page is memory of a parent a fork child is borrowing. A child that frees such memory (FEX does, with
// the code areas of the threads it does not have) only stops seeing it: the memory stays, and so must the watch that
// write-protects it, or the parent finds a page it may not write and no watch to open it.
static bool borrowed(struct pinguin_proc *p, uint64_t page) {
    uint64_t end = page + pinguin_mm_page();
    bool theirs = false;
    for (struct pinguin_proc *parent = p->frozen_parent; parent && !theirs; parent = parent->frozen_parent) {
        pthread_mutex_lock(&parent->lock);
        for (size_t i = 0; i < parent->nmaps && !theirs; i++)
            theirs = parent->maps[i].start < end && parent->maps[i].end > page;
        pthread_mutex_unlock(&parent->lock);
    }
    return theirs;
}

// Caller holds lock.
static struct watched **find(uint64_t page) {
    struct watched **at = &table[bucket(page)];
    while (*at && (*at)->page != page) at = &(*at)->next;
    return at;
}

// Caller holds lock.
static void protect(struct watched *w) {
    if (w->checked) return;  // left writable: its translations check themselves
    if (w->guest_writable) pinguin_mprotect((void *)(uintptr_t)w->page, pinguin_mm_page(), PROT_READ);
    w->open = false;
    w->retries = 0;
}

void pinguin_watch_init(void) {
    const char *n = getenv("PINGUIN_NATIVE_SELFCHECK");
    check_after = n ? (unsigned)strtoul(n, NULL, 0) : 0;
}

bool pinguin_watch_page(uint64_t page) {
    pinguin_ctx *self = pinguin_current_ctx();
    if (self && pinguin_proc_trusts_ic(self->thread->proc)) return false;  // its ic ivau retires what it rewrites
    // Most translated blocks come from a page already watched: nothing to look up or set then.
    pthread_mutex_lock(&lock);
    const struct watched *known = *find(page);
    bool armed = known && !known->open, checked = known && known->checked;
    pthread_mutex_unlock(&lock);
    if (checked) return true;
    if (armed) return false;
    pinguin_ctx *ctx = pinguin_current_ctx();
    bool writable = ctx ? page_writable(ctx->thread->proc, page) : false;
    pthread_mutex_lock(&lock);
    struct watched **at = find(page), *w = *at;
    if (w) {
        if (w->open) { w->guest_writable = writable; protect(w); }
    } else if ((w = malloc(sizeof(*w)))) {
        *w = (struct watched){.page = page, .guest_writable = writable};
        // The bit before the entry: a range change that sees it clear ran before the page was watched.
        atomic_fetch_or_explicit(&watched_regions[region_of(page) / 64], 1ull << (region_of(page) % 64),
                                 memory_order_seq_cst);
        *at = w;
        protect(w);
    }
    checked = w && w->checked;
    pthread_mutex_unlock(&lock);
    return checked;
}

void pinguin_watch_describe(uint64_t addr, char *out, size_t cap) {
    pthread_mutex_lock(&lock);
    const struct watched *w = *find(addr & ~(pinguin_mm_page() - 1));
    if (!w) snprintf(out, cap, "not watched");
    else snprintf(out, cap, "watched (writable %d, open %d, retries %u, openings %u, checked %d)", w->guest_writable,
                  w->open, w->retries, w->openings, w->checked);
    pthread_mutex_unlock(&lock);
}

// Opens a page for writing; runs under the translator's lock, right after the page's translations were retired.
struct opening { uint64_t page; bool opened; };
static void open_page(void *arg) {
    struct opening *o = arg;
    pthread_mutex_lock(&lock);
    struct watched *w = *find(o->page);
    // Gone or no longer writable meanwhile: the write is tried again and faults on what the page is now.
    if (w && w->guest_writable && !w->open) {
        pinguin_mprotect((void *)(uintptr_t)o->page, pinguin_mm_page(), PROT_READ | PROT_WRITE);
        w->open = true;
        if (check_after && ++w->openings >= check_after && !w->checked) {
            w->checked = true;
            pinguin_stats.pages_checked++;
        }
        o->opened = true;
    }
    pthread_mutex_unlock(&lock);
}

bool pinguin_watch_write_fault(uint64_t addr) {
    uint64_t page = addr & ~(pinguin_mm_page() - 1), began = now();
    pthread_mutex_lock(&lock);
    struct watched *w = *find(page);
    // A bound on retries: a fault that keeps coming back on an opened page is not this one (an unaligned atomic,
    // say), and the program gets it.
    if (!w || !w->guest_writable || (w->open && ++w->retries > MAX_RETRIES)) {
        pthread_mutex_unlock(&lock);
        return false;
    }
    bool open = w->open;
    pthread_mutex_unlock(&lock);
    if (open) return true;
    // The page's translations are retired before it opens, not after: once it is writable, another thread can write
    // new code there and run it at once (FEX reuses its code buffer), and until the retiring it still found the old
    // translation of that address and ran code that was no longer there.
    struct opening o = {page, false};
    pinguin_cache_invalidate_page_then(page, open_page, &o);
    if (o.opened) {
        pinguin_stats.write_faults++;
        pinguin_stats.write_fault_ns += now() - began;
    }
    return true;
}

// No translation may outlive the code it came from, and no page may stay write-protected in an image that no watch
// answers for: the watch follows addresses, not the image that holds them.
uint64_t pinguin_watch_forget_range(uint64_t start, uint64_t end) {
    uint64_t pagesz = pinguin_mm_page();
    start &= ~(pagesz - 1);
    end = (end + pagesz - 1) & ~(pagesz - 1);
    uint64_t retired = pinguin_cache_invalidate_range(start, end);
    for (uint64_t page = start; page < end; page += pagesz) {
        if (!region_watched(page)) {
            uint64_t next = ((page >> REGION_SHIFT) + 1) << REGION_SHIFT;
            if (next <= page) break;
            page = next - pagesz;
            continue;
        }
        pthread_mutex_lock(&lock);
        struct watched **at = find(page), *w = *at;
        if (w) *at = w->next;
        if (w && w->guest_writable && !w->open && !w->checked)
            pinguin_mprotect((void *)(uintptr_t)page, pagesz, PROT_READ | PROT_WRITE);
        pthread_mutex_unlock(&lock);
        free(w);
    }
    return retired;
}

void pinguin_watch_range_changed(uint64_t start, uint64_t end, bool removed, int new_prot) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    pinguin_watch_range_changed_in(ctx ? ctx->thread->proc : NULL, start, end, removed, new_prot);
}

void pinguin_watch_range_changed_in(struct pinguin_proc *p, uint64_t start, uint64_t end, bool removed, int new_prot) {
    uint64_t pagesz = pinguin_mm_page();
    // Pages of a process that keeps its instruction cache coherent are not watched, but what was translated from
    // memory unmapped, replaced or no longer executable must not run again all the same.
    if (p && pinguin_proc_trusts_ic(p) && (removed || !(new_prot & (PINGUIN_PROT_READ | PINGUIN_PROT_EXEC))) &&
        !(removed && borrowed(p, start & ~(pagesz - 1))))
        pinguin_cache_invalidate_range(start & ~(pagesz - 1), (end + pagesz - 1) & ~(pagesz - 1));
    for (uint64_t page = start & ~(pagesz - 1); page < end; page += pagesz) {
        if (!region_watched(page)) {
            uint64_t next = ((page >> REGION_SHIFT) + 1) << REGION_SHIFT;
            if (next <= page) break;
            page = next - pagesz;  // the loop steps on to the next region
            continue;
        }
        pthread_mutex_lock(&lock);
        bool watched = *find(page) != NULL;
        pthread_mutex_unlock(&lock);
        if (!watched || (removed && p && borrowed(p, page))) continue;
        bool writable = !removed && (p ? page_writable(p, page) : (new_prot & PINGUIN_PROT_WRITE) != 0);
        pthread_mutex_lock(&lock);
        struct watched **at = find(page), *w = *at;
        if (w && removed) {
            *at = w->next;
            free(w);
        } else if (w) {
            // The protection just set may have made a watched page writable again.
            w->guest_writable = writable;
            protect(w);
        }
        pthread_mutex_unlock(&lock);
        // Gone, or no longer readable or executable: what was translated from it must not run again.
        if (removed || !(new_prot & (PINGUIN_PROT_READ | PINGUIN_PROT_EXEC))) pinguin_cache_invalidate_page(page);
    }
}
