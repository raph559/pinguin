#define _GNU_SOURCE
#include "codewatch.h"
#include "fdtable.h"
#include "host.h"
#include "procs.h"
#include "linux_abi.h"
#include "mm.h"
#include <stdio.h>
#include "syscall.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define HOSTERR() (-md_host_errno_to_linux(errno))

uint64_t md_mm_page(void) { return md_host_page_size(); }
static inline uint64_t down(uint64_t v) { return v & ~(md_mm_page() - 1); }
static inline uint64_t up(uint64_t v) { return (v + md_mm_page() - 1) & ~(md_mm_page() - 1); }

static int host_prot(int prot) {
    // Guest code is translated, never executed in place: pages need read access, not execute.
    int h = 0;
    if (prot & (MD_PROT_READ | MD_PROT_EXEC)) h |= PROT_READ;
    if (prot & MD_PROT_WRITE) h |= PROT_WRITE;
    return h;
}

// ---- statistics ----

static _Atomic int64_t mapped_bytes, mapped_peak;

static void account(int64_t delta) {
    int64_t now = atomic_fetch_add(&mapped_bytes, delta) + delta;
    int64_t peak = atomic_load(&mapped_peak);
    while (now > peak && !atomic_compare_exchange_weak(&mapped_peak, &peak, now)) {}
}

void md_mm_stats(int64_t *mapped, int64_t *peak) {
    *mapped = atomic_load(&mapped_bytes);
    *peak = atomic_load(&mapped_peak);
}

static void forget_code(uint64_t start, uint64_t end);

// ---- large reservations ----

// Address space given to a large reservation stays with the layer. Every guest process shares the host's address
// space, of which the iPhone leaves about 64 GiB, and Chromium needs aligned ranges of 16 and 32 GiB: after Steam's
// web helper crashed, other allocations had taken 126 MiB of its 32 GiB range, so every restart failed. A slot that
// is unmapped or whose process ends is kept as an inaccessible reservation and serves the next request that fits;
// free slots are returned to the host only when a request cannot be placed otherwise.
enum { MAX_SLOTS = 32 };
#define SLOT_MIN (4ull << 30)
static struct slot { uint64_t start, size; int pid; } slots[MAX_SLOTS];  // size 0: unused entry; pid 0: free slot
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;           // taken after a process's lock

static bool reserve_again(uint64_t start, uint64_t end) {
    return mmap((void *)(uintptr_t)start, end - start, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
           MAP_FAILED;
}

// Returns [start, end) to the host, except the parts inside slots, which stay reserved.
static void release_host(uint64_t start, uint64_t end) {
    pthread_mutex_lock(&slots_lock);
    while (start < end) {
        uint64_t next = end;
        bool inside = false;
        for (int i = 0; i < MAX_SLOTS; i++) {
            const struct slot *s = &slots[i];
            if (!s->size) continue;
            if (s->start <= start && start < s->start + s->size) {
                inside = true;
                next = s->start + s->size < end ? s->start + s->size : end;
                break;
            }
            if (s->start > start && s->start < next) next = s->start;
        }
        if (!inside || !reserve_again(start, next)) munmap((void *)(uintptr_t)start, next - start);
        start = next;
    }
    pthread_mutex_unlock(&slots_lock);
}

// The smallest free slot that holds `size` bytes at its start with the given alignment, now pid's; or 0.
static uint64_t take_slot(uint64_t size, uint64_t align, int pid) {
    pthread_mutex_lock(&slots_lock);
    struct slot *best = NULL;
    for (int i = 0; i < MAX_SLOTS; i++) {
        struct slot *s = &slots[i];
        if (s->size >= size && !s->pid && !(s->start & (align - 1)) && (!best || s->size < best->size)) best = s;
    }
    if (best) best->pid = pid;
    uint64_t at = best ? best->start : 0;
    pthread_mutex_unlock(&slots_lock);
    return at;
}

static void add_slot(uint64_t start, uint64_t size, int pid) {
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < MAX_SLOTS; i++)
        if (!slots[i].size) { slots[i] = (struct slot){start, size, pid}; break; }
    pthread_mutex_unlock(&slots_lock);
}

static bool in_own_slot(int pid, uint64_t start, uint64_t end) {
    pthread_mutex_lock(&slots_lock);
    bool in = false;
    for (int i = 0; i < MAX_SLOTS && !in; i++)
        in = slots[i].size && slots[i].pid == pid && slots[i].start <= start && end <= slots[i].start + slots[i].size;
    pthread_mutex_unlock(&slots_lock);
    return in;
}

// Gives free slots overlapping [start, end) back to the host; returns whether there were any.
static bool drop_free_slots(uint64_t start, uint64_t end) {
    bool any = false;
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < MAX_SLOTS; i++) {
        struct slot *s = &slots[i];
        if (!s->size || s->pid || s->start >= end || s->start + s->size <= start) continue;
        munmap((void *)(uintptr_t)s->start, s->size);
        s->size = 0;
        any = true;
    }
    pthread_mutex_unlock(&slots_lock);
    return any;
}

// ---- map bookkeeping (caller holds p->lock) ----

static void remove_range(struct md_proc *p, uint64_t start, uint64_t end) {
    size_t out = 0;
    struct md_mapping split = {0};
    bool have_split = false;
    for (size_t i = 0; i < p->nmaps; i++) {
        struct md_mapping m = p->maps[i];
        if (m.end <= start || m.start >= end) { p->maps[out++] = m; continue; }
        if (!m.inherited) {
            uint64_t s0 = m.start > start ? m.start : start, e0 = m.end < end ? m.end : end;
            account(-(int64_t)(e0 - s0));
        }
        if (m.start < start && m.end > end) {
            split = m;
            split.start = end;
            have_split = true;
            m.end = start;
            p->maps[out++] = m;
            continue;
        }
        if (m.start < start) { m.end = start; p->maps[out++] = m; }
        else if (m.end > end) { m.start = end; p->maps[out++] = m; }
    }
    p->nmaps = out;
    if (have_split && p->nmaps < MD_MAX_MAPS) {
        size_t k = p->nmaps;
        while (k > 0 && p->maps[k - 1].start > split.start) { p->maps[k] = p->maps[k - 1]; k--; }
        p->maps[k] = split;
        p->nmaps++;
    }
}

static void insert_range(struct md_proc *p, uint64_t start, uint64_t end, int prot, int flags) {
    remove_range(p, start, end);
    if (p->nmaps >= MD_MAX_MAPS) return;
    size_t k = p->nmaps;
    while (k > 0 && p->maps[k - 1].start > start) { p->maps[k] = p->maps[k - 1]; k--; }
    p->maps[k] = (struct md_mapping){start, end, prot, flags, false, false};
    p->nmaps++;
    account((int64_t)(end - start));
}

void md_mm_record(struct md_proc *p, uint64_t start, uint64_t end, int prot, int flags) {
    pthread_mutex_lock(&p->lock);
    insert_range(p, down(start), up(end), prot, flags);
    pthread_mutex_unlock(&p->lock);
}

void md_mm_record_borrowed(struct md_proc *p, uint64_t start, uint64_t end, int prot, int flags) {
    pthread_mutex_lock(&p->lock);
    insert_range(p, down(start), up(end), prot, flags);
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].start == down(start)) {
            p->maps[i].inherited = true;
            account(-(int64_t)(up(end) - down(start)));
        }
    pthread_mutex_unlock(&p->lock);
}

void md_mm_forget_all(struct md_proc *p) {
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++)
        if (!p->maps[i].inherited) account(-(int64_t)(p->maps[i].end - p->maps[i].start));
    p->nmaps = 0;
    pthread_mutex_unlock(&p->lock);
}

// Caller holds p->lock.
static void release_slots_locked(struct md_proc *p) {
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < MAX_SLOTS; i++) {
        struct slot *s = &slots[i];
        if (!s->size || s->pid != p->pid) continue;
        bool used = false;
        for (size_t k = 0; k < p->nmaps && !used; k++)
            used = !p->maps[k].inherited && p->maps[k].start < s->start + s->size && p->maps[k].end > s->start;
        if (!used) s->pid = 0;
    }
    pthread_mutex_unlock(&slots_lock);
}

void md_mm_release_slots(struct md_proc *p) {
    pthread_mutex_lock(&p->lock);
    release_slots_locked(p);
    pthread_mutex_unlock(&p->lock);
}

void md_mm_release_range(struct md_proc *p, uint64_t start, uint64_t end) {
    (void)p;
    release_host(down(start), up(end));
    forget_code(start, end);
    md_watch_range_changed(start, end, true, 0);
}

void md_mm_release_own(struct md_proc *p) {
    pthread_mutex_lock(&p->lock);
    size_t n = p->nmaps;
    struct md_mapping *copy = malloc(n * sizeof(*copy) + 1);
    if (copy) memcpy(copy, p->maps, n * sizeof(*copy));
    pthread_mutex_unlock(&p->lock);
    md_mm_forget_all(p);
    for (size_t i = 0; copy && i < n; i++)
        if (!copy[i].inherited) md_mm_release_range(p, copy[i].start, copy[i].end);
    free(copy);
    md_mm_release_slots(p);
}

static bool overlaps_inherited(struct md_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].inherited && p->maps[i].start < end && p->maps[i].end > start) return true;
    return false;
}

static bool owned(struct md_proc *p, uint64_t start, uint64_t end) {
    uint64_t at = start;
    for (size_t i = 0; i < p->nmaps && at < end; i++) {
        if (p->maps[i].end <= at) continue;
        if (p->maps[i].start > at) return false;
        at = p->maps[i].end;
    }
    return at >= end;
}

bool md_mm_readable(struct md_proc *p, uint64_t addr, uint64_t len) {
    bool ok = false;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps && !ok; i++)
        ok = p->maps[i].start <= addr && addr + len <= p->maps[i].end && (p->maps[i].prot & MD_PROT_READ);
    pthread_mutex_unlock(&p->lock);
    return ok;
}

static bool any_overlap(struct md_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].start < end && p->maps[i].end > start) return true;
    return false;
}

// ---- operations ----
// The guest map has Linux's 4 KiB granularity while host pages can be larger (16 KiB on iOS). A host page can
// then hold several guest ranges, as ELF images whose segments share a page do: its memory is never replaced while
// another range still uses it, and its host protection is the union of theirs.

static inline uint64_t up4(uint64_t v) { return (v + 4095) & ~4095ull; }

static bool overlaps(const struct md_mapping *m, uint64_t s, uint64_t e) {
    return s < e && m->start < e && m->end > s;
}

// Whether a mapping holds part of the host page [ps, pe) outside [lo, hi).
static bool page_keeps_other(struct md_proc *p, uint64_t ps, uint64_t pe, uint64_t lo, uint64_t hi) {
    uint64_t a_end = pe < lo ? pe : lo, b_start = ps > hi ? ps : hi;
    for (size_t i = 0; i < p->nmaps; i++)
        if (overlaps(&p->maps[i], ps, a_end) || overlaps(&p->maps[i], b_start, pe)) return true;
    return false;
}

// Sets one host page's protection to the union of the guest ranges it holds; false if it holds none.
static bool apply_page_prot(struct md_proc *p, uint64_t pg) {
    uint64_t page = md_mm_page();
    int h = 0;
    bool any = false, inherited = false;
    for (size_t i = 0; i < p->nmaps; i++) {
        if (!overlaps(&p->maps[i], pg, pg + page)) continue;
        any = true;
        h |= host_prot(p->maps[i].prot);
        inherited |= p->maps[i].inherited;
    }
    if (any && !inherited) mprotect((void *)(uintptr_t)pg, page, h);
    return any;
}

static bool page_free(uint64_t pg, uint64_t len) {
    void *probe = mmap((void *)(uintptr_t)pg, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    bool free_space = probe == (void *)(uintptr_t)pg;
    if (probe != MAP_FAILED) munmap(probe, len);
    return free_space;
}

// Large anonymous reservations are placed on a boundary of their own size (a power of two, at most 16 GiB).
// Allocators such as Chromium's PartitionAlloc need pools aligned to their size: given an unaligned range they unmap
// it and reserve twice the size to trim, which needs twice the free space. Every guest process shares the host's
// address space, and on the iPhone about 64 GiB of it is left for guest memory.
static uint64_t alignment_for(uint64_t size) {
    uint64_t align = 1ull << 30;
    while (align * 2 <= size && align < (16ull << 30)) align *= 2;
    return align;
}

static void *place_aligned(uint64_t size, int hprot, int hflags) {
    uint64_t align = alignment_for(size);
    void *first = mmap(NULL, size, hprot, hflags, -1, 0);
    if (first == MAP_FAILED) return MAP_FAILED;
    uint64_t got = (uint64_t)(uintptr_t)first;
    if (!(got & (align - 1))) return first;
    munmap(first, size);
    // Aligned addresses upward from where the host put it, then from the bottom. Without MAP_FIXED an address is
    // only a hint, so occupied ranges are never replaced.
    uint64_t top = md_host_va_top(), from = (got + align - 1) & ~(align - 1);
    for (int pass = 0; pass < 2; pass++) {
        uint64_t c = pass ? align : from, stop = pass ? from : top;
        for (int tries = 0; c + size <= stop && tries < 1024; c += align, tries++) {
            void *at = mmap((void *)(uintptr_t)c, size, hprot, hflags, -1, 0);
            if (at == (void *)(uintptr_t)c) return at;
            if (at != MAP_FAILED) munmap(at, size);
        }
    }
    return MAP_FAILED;
}

int64_t md_mm_map(struct md_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int host_fd, uint64_t offset) {
    if (!len) return -MD_EINVAL;
    uint64_t page = md_mm_page();
    bool fixed = flags & (MD_MAP_FIXED | MD_MAP_FIXED_NOREPLACE);
    if (fixed && (addr & 4095)) return -MD_EINVAL;
    uint64_t head = fixed ? addr - down(addr) : 0;
    uint64_t start = fixed ? down(addr) : 0;
    uint64_t size = up(len + head);
    uint64_t lo = addr, hi = up4(addr + len);
    bool anon = flags & MD_MAP_ANONYMOUS;
    bool shared = flags & MD_MAP_SHARED;
    // A host mapping needs the file offset congruent with the address modulo the host page. A simulated large
    // page (MD_NATIVE_PAGE_SIZE) copies file data too: past the end of a file, the real smaller pages fault.
    bool simulated = page != (uint64_t)getpagesize();
    bool copy = !anon && (((offset - head) & (page - 1)) || (simulated && !shared));
    if (copy && shared) return -MD_EINVAL;
    pthread_mutex_lock(&p->lock);
    if ((flags & MD_MAP_FIXED_NOREPLACE) && any_overlap(p, lo, hi)) {
        pthread_mutex_unlock(&p->lock);
        return -MD_EEXIST;
    }
    if (fixed && overlaps_inherited(p, start, start + size)) {
        // The range is the frozen parent's memory: replacing it would destroy the parent's data.
        pthread_mutex_unlock(&p->lock);
        return -MD_ENOMEM;
    }
    if (fixed && !owned(p, lo, hi) && !in_own_slot(p->pid, start, start + size)) {
        // Fixed mappings may only land in address space the guest already owns or that is free.
        drop_free_slots(start, start + size);
        bool ok = true;
        if (!any_overlap(p, start, start + size)) ok = page_free(start, size);
        else
            for (uint64_t pg = start; ok && pg < start + size; pg += page) {
                bool used = false;
                for (size_t i = 0; i < p->nmaps && !used; i++) used = overlaps(&p->maps[i], pg, pg + page);
                if (!used) ok = page_free(pg, page);
            }
        if (!ok) { pthread_mutex_unlock(&p->lock); return -MD_ENOMEM; }
    }
    uint64_t end = start + size;
    bool keep_first = fixed && lo != start && page_keeps_other(p, start, start + page, lo, hi);
    bool keep_last = fixed && hi != end && page_keeps_other(p, end - page, end, lo, hi);
    if (keep_first || keep_last) {
        if (shared) { pthread_mutex_unlock(&p->lock); return -MD_EINVAL; }
        // Edge host pages that other ranges still use keep their memory: the new bytes are written in place.
        uint64_t in_s = keep_first ? start + page : start, in_e = keep_last ? end - page : end;
        if (in_s < in_e &&
            mmap((void *)(uintptr_t)in_s, in_e - in_s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0) == MAP_FAILED) {
            int e = HOSTERR();
            pthread_mutex_unlock(&p->lock);
            return e;
        }
        if (keep_first) mprotect((void *)(uintptr_t)start, page, PROT_READ | PROT_WRITE);
        if (keep_last) mprotect((void *)(uintptr_t)(end - page), page, PROT_READ | PROT_WRITE);
        memset((void *)(uintptr_t)lo, 0, hi - lo);
        for (uint64_t done = 0; !anon && done < len;) {
            ssize_t n = pread(host_fd, (char *)(uintptr_t)lo + done, len - done, (off_t)(offset + done));
            if (n <= 0) break;
            done += (uint64_t)n;
        }
        insert_range(p, lo, hi, prot, flags);
        if (in_s < in_e) mprotect((void *)(uintptr_t)in_s, in_e - in_s, host_prot(prot));
        if (keep_first) apply_page_prot(p, start);
        if (keep_last) apply_page_prot(p, end - page);
        pthread_mutex_unlock(&p->lock);
        md_watch_range_changed(lo, hi, true, prot);
        return (int64_t)lo;
    }
    int hflags = shared ? MAP_SHARED : MAP_PRIVATE;
    if (anon || copy) hflags |= MAP_ANONYMOUS;
    if (fixed) hflags |= MAP_FIXED;
    int hprot = host_prot(prot);
    void *at = MAP_FAILED;
    bool large = !fixed && anon && !simulated && size >= (1ull << 30), slotted = false;
    if (large) {
        uint64_t align = alignment_for(size);
        uint64_t slot = size >= SLOT_MIN ? take_slot(size, align, p->pid) : 0;
        if (slot) at = mmap((void *)(uintptr_t)slot, size, hprot, hflags | MAP_FIXED, -1, 0);
        slotted = at != MAP_FAILED;
        if (at == MAP_FAILED) at = place_aligned(size, hprot, hflags);
        if (at == MAP_FAILED && drop_free_slots(0, UINT64_MAX)) at = place_aligned(size, hprot, hflags);
    }
    if (at == MAP_FAILED)
        at = mmap(fixed ? (void *)(uintptr_t)start : NULL, size + (simulated && !fixed ? page : 0),
                  copy ? PROT_READ | PROT_WRITE : hprot, hflags, anon || copy ? -1 : host_fd,
                  anon || copy ? 0 : (off_t)(offset - head));
    if (at == MAP_FAILED && !fixed && drop_free_slots(0, UINT64_MAX))
        at = mmap(NULL, size + (simulated ? page : 0), copy ? PROT_READ | PROT_WRITE : hprot, hflags,
                  anon || copy ? -1 : host_fd, anon || copy ? 0 : (off_t)(offset - head));
    if (at == MAP_FAILED) { int e = HOSTERR(); pthread_mutex_unlock(&p->lock); return e; }
    if (large && !slotted && size >= SLOT_MIN) add_slot((uint64_t)(uintptr_t)at, size, p->pid);
    if (simulated && !fixed) {
        // Real hosts with large pages align every mapping to them.
        uint64_t raw = (uint64_t)(uintptr_t)at, aligned = (raw + page - 1) & ~(page - 1);
        if (aligned > raw) munmap(at, aligned - raw);
        if (aligned + size < raw + size + page) munmap((void *)(uintptr_t)(aligned + size), raw + page - aligned);
        at = (void *)(uintptr_t)aligned;
    }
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
                munmap(at, size);
                pthread_mutex_unlock(&p->lock);
                return e;
            }
            for (uint64_t done = 0; whole + done < valid;) {
                ssize_t n = pread(host_fd, tail + done, valid - whole - done, (off_t)(base_off + whole + done));
                if (n <= 0) break;
                done += (uint64_t)n;
            }
            if (hprot != (PROT_READ | PROT_WRITE)) mprotect(tail, size - whole, hprot);
        }
    }
    if (copy) {
        uint64_t want = len + head;
        ssize_t n = pread(host_fd, at, want - head, (off_t)offset);
        (void)n;
        if (head) memmove((char *)at + head, at, want - head), memset(at, 0, head);
        if (hprot != (PROT_READ | PROT_WRITE)) mprotect(at, size, hprot);
    }
    uint64_t base = (uint64_t)(uintptr_t)at;
    if (!fixed) { lo = base; hi = base + up4(len); }
    insert_range(p, lo, hi, prot, flags);
    pthread_mutex_unlock(&p->lock);
    if (fixed) md_watch_range_changed(lo, hi, true, prot);
    return (int64_t)(base + head);
}

int md_mm_unmap(struct md_proc *p, uint64_t addr, uint64_t len) {
    if (addr & 4095) return -MD_EINVAL;
    uint64_t page = md_mm_page();
    uint64_t lo = addr, hi = up4(addr + len), start = down(lo), end = up(hi);
    pthread_mutex_lock(&p->lock);
    // Host pages wholly inside the range lose every guest range: release the ones the guest owns. The rest of the
    // address space belongs to the layer, and inherited ranges belong to a frozen parent.
    uint64_t in_s = lo == start ? start : start + page, in_e = hi == end ? end : end - page;
    for (size_t i = 0; i < p->nmaps && in_s < in_e; i++) {
        const struct md_mapping *m = &p->maps[i];
        if (m->inherited || !overlaps(m, in_s, in_e)) continue;
        uint64_t s = down(m->start > in_s ? m->start : in_s), e = up(m->end < in_e ? m->end : in_e);
        if (!overlaps_inherited(p, s, e)) release_host(s, e);
    }
    bool edge_first = lo != start, edge_last = hi != end && !(edge_first && end - page == start);
    bool first_owned = edge_first && !overlaps_inherited(p, start, start + page);
    bool last_owned = edge_last && !overlaps_inherited(p, end - page, end);
    remove_range(p, lo, hi);
    // Edge host pages stay while another range uses them.
    if (edge_first && !apply_page_prot(p, start) && first_owned) release_host(start, start + page);
    if (edge_last && !apply_page_prot(p, end - page) && last_owned) release_host(end - page, end);
    release_slots_locked(p);
    pthread_mutex_unlock(&p->lock);
    forget_code(lo, hi);
    md_watch_range_changed(lo, hi, true, 0);
    return 0;
}

int md_mm_protect(struct md_proc *p, uint64_t addr, uint64_t len, int prot) {
    if (addr & 4095) return -MD_EINVAL;
    uint64_t page = md_mm_page();
    uint64_t lo = addr, hi = up4(addr + len), start = down(lo), end = up(hi);
    pthread_mutex_lock(&p->lock);
    if (!owned(p, lo, hi)) { pthread_mutex_unlock(&p->lock); return -MD_ENOMEM; }
    bool inherited = overlaps_inherited(p, start, end);
    // Keep each overlapping mapping's flags; update prot over the range.
    struct md_mapping pieces[64];
    size_t n = 0;
    for (size_t i = 0; i < p->nmaps && n < 64; i++) {
        struct md_mapping m = p->maps[i];
        if (m.end <= lo || m.start >= hi) continue;
        pieces[n++] = (struct md_mapping){m.start > lo ? m.start : lo, m.end < hi ? m.end : hi, prot, m.flags,
                                          false, m.inherited};
    }
    for (size_t i = 0; i < n; i++) {
        insert_range(p, pieces[i].start, pieces[i].end, prot, pieces[i].flags);
        if (pieces[i].inherited) {
            // Keep the parent's ownership of the range: the child only records its own view of the protection.
            for (size_t k = 0; k < p->nmaps; k++)
                if (p->maps[k].start == pieces[i].start && p->maps[k].end == pieces[i].end) {
                    p->maps[k].inherited = true;
                    account(-(int64_t)(pieces[i].end - pieces[i].start));
                }
        }
    }
    if (!inherited) {
        uint64_t in_s = lo == start ? start : start + page, in_e = hi == end ? end : end - page;
        if (in_s < in_e && mprotect((void *)(uintptr_t)in_s, in_e - in_s, host_prot(prot))) {
            int e = HOSTERR();
            pthread_mutex_unlock(&p->lock);
            return e;
        }
        if (lo != start) apply_page_prot(p, start);
        if (hi != end && end - page != start) apply_page_prot(p, end - page);
        else if (hi != end && lo == start) apply_page_prot(p, start);
    }
    pthread_mutex_unlock(&p->lock);
    md_watch_range_changed(lo, hi, false, prot);
    return 0;
}

// Executable file mappings, newest last, so crash logs can name the library and offset of a pc.
struct code_file { uint64_t start, end, offset; char path[200]; };
static struct code_file code_files[4096];
static size_t code_files_next;
static pthread_mutex_t code_files_lock = PTHREAD_MUTEX_INITIALIZER;

void md_mm_note_code(uint64_t start, uint64_t len, uint64_t offset, const char *path) {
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

bool md_mm_describe_pc(uint64_t pc, char *out, size_t cap) {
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

static void mapping_text(const struct md_mapping *m, char *out, size_t cap) {
    if (!m) { snprintf(out, cap, "nothing"); return; }
    snprintf(out, cap, "0x%llx-0x%llx %c%c%c", (unsigned long long)m->start, (unsigned long long)m->end,
             m->prot & MD_PROT_READ ? 'r' : '-', m->prot & MD_PROT_WRITE ? 'w' : '-', m->prot & MD_PROT_EXEC ? 'x' : '-');
}

void md_mm_describe_addr(struct md_proc *p, uint64_t addr, char *out, size_t cap) {
    const struct md_mapping *below = NULL, *above = NULL;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++) {
        const struct md_mapping *m = &p->maps[i];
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

static void report_proc(struct md_proc *p, void *arg) {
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
    md_procs_for_each(report_proc, &r);
    if (r.len < cap)
        snprintf(out + r.len, cap - r.len, " by size: <1M %llu, <16M %llu, <128M %llu, <1G %llu, >=1G %llu MiB",
                 (unsigned long long)(r.buckets[0] >> 20), (unsigned long long)(r.buckets[1] >> 20),
                 (unsigned long long)(r.buckets[2] >> 20), (unsigned long long)(r.buckets[3] >> 20),
                 (unsigned long long)(r.buckets[4] >> 20));
}

SYS(mmap) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    int flags = (int)a3;
    int host_fd = -1;
    struct md_file *f = NULL;
    if (!(flags & MD_MAP_ANONYMOUS)) {
        f = md_fd_get(p, (int)a4);
        if (!f) return -MD_EBADF;
        if (f->kind != MD_FILE_HOST) { md_file_unref(f); return -MD_ENODEV; }
        host_fd = f->host_fd;
    }
    if (a5 & 4095) { if (f) md_file_unref(f); return -MD_EINVAL; }
    int64_t r = md_mm_map(p, a0, a1, (int)a2, flags, host_fd, a5);
    if (f && r >= 0 && (a2 & MD_PROT_EXEC)) md_mm_note_code((uint64_t)r, a1, a5, f->guest_path);
    // Large requests that fail are worth a line: every guest process shares the host's address space (Chromium
    // reserves gigabytes of it), and the failure otherwise only shows as the program's own out-of-memory error.
    // Reservations of a gigabyte or more are logged with their caller, to see which code holds the address space.
    if ((r < 0 && a1 >= (64u << 20)) || (r >= 0 && a1 >= (1ull << 30))) {
        int64_t mapped, peak;
        md_mm_stats(&mapped, &peak);
        char caller[256] = "";
        if (!md_mm_describe_pc(ctx->x[30], caller, sizeof(caller))) snprintf(caller, sizeof(caller), "%s", p->exe);
        if (r >= 0)
            md_log(p, "pid %d: mmap of %llu MiB (prot %d, flags 0x%x) from %s at 0x%llx; %lld MiB mapped", p->pid,
                   (unsigned long long)(a1 >> 20), (int)a2, flags, caller, (unsigned long long)r,
                   (long long)(mapped >> 20));
        else {
            char host[256], limits[256];
            md_host_address_space(host, sizeof(host));
            md_host_raise_limits(limits, sizeof(limits));
            md_log(p, "pid %d: mmap of %llu MiB (prot %d, flags 0x%x) from %s failed with %lld; %lld MiB mapped; %s; %s",
                   p->pid, (unsigned long long)(a1 >> 20), (int)a2, flags, caller, (long long)r,
                   (long long)(mapped >> 20), host, limits);
            static atomic_int mapped_once;
            if (!atomic_exchange(&mapped_once, 1)) {
                char map[768];
                md_host_address_map(map, sizeof(map));
                md_log(p, "host address space %s", map);
                mm_report(map, sizeof(map));
                md_log(p, "guest memory:%s", map);
            }
        }
    }
    if (f) md_file_unref(f);
    return r;
}

SYS(munmap) { UNUSED_ARGS; return md_mm_unmap(PROC(ctx), a0, a1); }
SYS(mprotect) { UNUSED_ARGS; return md_mm_protect(PROC(ctx), a0, a1, (int)a2); }

SYS(brk) {
    UNUSED_ARGS;
    // brk never grows: glibc's malloc then takes its memory from mmap, which the map tracks.
    return (long)PROC(ctx)->brk_cur;
}

SYS(mremap) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    uint64_t old = a0, old_len = up(a1), new_len = up(a2);
    if (old & 4095) return -MD_EINVAL;
    if (new_len <= old_len) {
        if (new_len < old_len) md_mm_unmap(p, old + new_len, old_len - new_len);
        return (long)old;
    }
    if (!(a3 & 1)) return -MD_ENOMEM;  // MREMAP_MAYMOVE
    int prot = MD_PROT_READ | MD_PROT_WRITE;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].start <= old && p->maps[i].end > old) prot = p->maps[i].prot;
    pthread_mutex_unlock(&p->lock);
    int64_t fresh = md_mm_map(p, 0, new_len, prot | MD_PROT_WRITE, MD_MAP_PRIVATE | MD_MAP_ANONYMOUS, -1, 0);
    if (fresh < 0) return fresh;
    memcpy((void *)(uintptr_t)fresh, (void *)(uintptr_t)old, a1);
    if (!(prot & MD_PROT_WRITE)) md_mm_protect(p, (uint64_t)fresh, new_len, prot);
    md_mm_unmap(p, old, old_len);
    return fresh;
}

SYS(madvise) {
    UNUSED_ARGS;
    if (a2 == 4) {  // MADV_DONTNEED: private anonymous pages read back as zero
        struct md_proc *p = PROC(ctx);
        uint64_t start = a0, end = a0 + a1;
        pthread_mutex_lock(&p->lock);
        for (size_t i = 0; i < p->nmaps; i++) {
            struct md_mapping *m = &p->maps[i];
            uint64_t s = m->start > start ? m->start : start, e = m->end < end ? m->end : end;
            if (s < e && (m->prot & MD_PROT_WRITE) && (m->flags & MD_MAP_ANONYMOUS)) memset((void *)(uintptr_t)s, 0, e - s);
        }
        pthread_mutex_unlock(&p->lock);
    }
    return 0;
}

SYS(mlock) { UNUSED_ARGS; return 0; }
SYS(msync) { UNUSED_ARGS; return msync((void *)(uintptr_t)a0, a1, MS_SYNC) ? HOSTERR() : 0; }
SYS(mincore) { UNUSED_ARGS; memset((void *)(uintptr_t)a2, 1, (a1 + md_mm_page() - 1) / md_mm_page()); return 0; }

void md_sys_init_mm(void) {
    REG(222, mmap); REG(215, munmap); REG(226, mprotect); REG(214, brk); REG(216, mremap); REG(233, madvise);
    REG(228, mlock); REG(229, mlock); REG(230, mlock); REG(231, mlock); REG(227, msync); REG(232, mincore);
}
