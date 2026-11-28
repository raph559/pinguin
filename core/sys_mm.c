#define _GNU_SOURCE
#include "codewatch.h"
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include <stdio.h>
#include "syscall.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

void md_mm_release_range(struct md_proc *p, uint64_t start, uint64_t end) {
    (void)p;
    munmap((void *)(uintptr_t)start, end - start);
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

static bool any_overlap(struct md_proc *p, uint64_t start, uint64_t end) {
    for (size_t i = 0; i < p->nmaps; i++)
        if (p->maps[i].start < end && p->maps[i].end > start) return true;
    return false;
}

// ---- operations ----

int64_t md_mm_map(struct md_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int host_fd, uint64_t offset) {
    if (!len) return -MD_EINVAL;
    uint64_t page = md_mm_page();
    bool fixed = flags & (MD_MAP_FIXED | MD_MAP_FIXED_NOREPLACE);
    if (fixed && (addr & 4095)) return -MD_EINVAL;
    uint64_t head = fixed ? addr - down(addr) : 0;
    uint64_t start = fixed ? down(addr) : 0;
    uint64_t size = up(len + head);
    bool anon = flags & MD_MAP_ANONYMOUS;
    bool shared = flags & MD_MAP_SHARED;
    // A host mapping needs the file offset congruent with the address modulo the host page.
    bool copy = !anon && ((offset - head) & (page - 1));
    if (copy && shared) return -MD_EINVAL;
    pthread_mutex_lock(&p->lock);
    if ((flags & MD_MAP_FIXED_NOREPLACE) && any_overlap(p, start, start + size)) {
        pthread_mutex_unlock(&p->lock);
        return -MD_EEXIST;
    }
    if (fixed && overlaps_inherited(p, start, start + size)) {
        // The range is the frozen parent's memory: replacing it would destroy the parent's data.
        pthread_mutex_unlock(&p->lock);
        return -MD_ENOMEM;
    }
    if (fixed && !owned(p, start, start + size) && any_overlap(p, start, start + size) == false) {
        // Fixed mappings may only land in address space the guest already owns or that is free.
        void *probe = mmap((void *)(uintptr_t)start, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        bool free_space = probe == (void *)(uintptr_t)start;
        if (probe != MAP_FAILED && !free_space) munmap(probe, size);
        if (!free_space) { pthread_mutex_unlock(&p->lock); return -MD_ENOMEM; }
    }
    int hflags = shared ? MAP_SHARED : MAP_PRIVATE;
    if (anon || copy) hflags |= MAP_ANONYMOUS;
    if (fixed) hflags |= MAP_FIXED;
    int hprot = host_prot(prot);
    void *at = mmap(fixed ? (void *)(uintptr_t)start : NULL, size, copy ? PROT_READ | PROT_WRITE : hprot, hflags,
                    anon || copy ? -1 : host_fd, anon || copy ? 0 : (off_t)(offset - head));
    if (at == MAP_FAILED) { int e = HOSTERR(); pthread_mutex_unlock(&p->lock); return e; }
    if (copy) {
        uint64_t want = len + head;
        ssize_t n = pread(host_fd, at, want - head, (off_t)offset);
        (void)n;
        if (head) memmove((char *)at + head, at, want - head), memset(at, 0, head);
        if (hprot != (PROT_READ | PROT_WRITE)) mprotect(at, size, hprot);
    }
    uint64_t base = (uint64_t)(uintptr_t)at;
    insert_range(p, base, base + size, prot, flags);
    pthread_mutex_unlock(&p->lock);
    if (fixed) md_watch_range_changed(base, base + size, true, prot);
    return (int64_t)(base + head);
}

int md_mm_unmap(struct md_proc *p, uint64_t addr, uint64_t len) {
    if (addr & 4095) return -MD_EINVAL;
    uint64_t start = down(addr), end = up(addr + len);
    pthread_mutex_lock(&p->lock);
    // Only release host pages the guest owns: the rest of the address space belongs to the layer, and
    // inherited ranges belong to a frozen parent.
    for (size_t i = 0; i < p->nmaps; i++) {
        uint64_t s = p->maps[i].start > start ? p->maps[i].start : start;
        uint64_t e = p->maps[i].end < end ? p->maps[i].end : end;
        if (s < e && !p->maps[i].inherited) munmap((void *)(uintptr_t)s, e - s);
    }
    remove_range(p, start, end);
    pthread_mutex_unlock(&p->lock);
    md_watch_range_changed(start, end, true, 0);
    return 0;
}

int md_mm_protect(struct md_proc *p, uint64_t addr, uint64_t len, int prot) {
    if (addr & 4095) return -MD_EINVAL;
    uint64_t start = down(addr), end = up(addr + len);
    pthread_mutex_lock(&p->lock);
    if (!owned(p, start, end)) { pthread_mutex_unlock(&p->lock); return -MD_ENOMEM; }
    bool inherited = overlaps_inherited(p, start, end);
    if (!inherited && mprotect((void *)(uintptr_t)start, end - start, host_prot(prot))) {
        int e = HOSTERR();
        pthread_mutex_unlock(&p->lock);
        return e;
    }
    // Keep each overlapping mapping's flags; update prot over the range.
    struct md_mapping pieces[64];
    size_t n = 0;
    for (size_t i = 0; i < p->nmaps && n < 64; i++) {
        struct md_mapping m = p->maps[i];
        if (m.end <= start || m.start >= end) continue;
        pieces[n++] = (struct md_mapping){m.start > start ? m.start : start, m.end < end ? m.end : end, prot, m.flags,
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
    pthread_mutex_unlock(&p->lock);
    md_watch_range_changed(start, end, false, prot);
    return 0;
}

// Executable file mappings, newest last, so crash logs can name the library and offset of a pc.
struct code_file { uint64_t start, end, offset; char path[200]; };
static struct code_file code_files[4096];
static size_t code_files_next;
static pthread_mutex_t code_files_lock = PTHREAD_MUTEX_INITIALIZER;

static void note_code_file(uint64_t start, uint64_t len, uint64_t offset, const char *path) {
    pthread_mutex_lock(&code_files_lock);
    struct code_file *c = &code_files[code_files_next++ % 4096];
    c->start = start;
    c->end = start + len;
    c->offset = offset;
    snprintf(c->path, sizeof(c->path), "%s", path ? path : "?");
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
    if (f && r >= 0 && (a2 & MD_PROT_EXEC)) note_code_file((uint64_t)r, a1, a5, f->guest_path);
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
