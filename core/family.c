#define _GNU_SOURCE
#include "family.h"
#include "codewatch.h"
#include "filemem.h"
#include "host.h"
#include "jitpool.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif
#endif

// Memory: each range a member shares with others by address is a region. Every member that has the range holds a
// view of it: a private mapping of a file (memfd) that held the range when the region was made, to which its own
// writes are copied on first write. The view of the member in place sits at the region's start; the others' wait at
// addresses of their own. A switch moves the outgoing view to its waiting address and the incoming one into place,
// page tables and all, leaving the range it comes from mapped (MREMAP_DONTUNMAP), so no address of a region is ever
// free. FEX's code memory (core/jitpool.c) cannot be remapped on iOS: its bytes are copied instead. A fork from a
// member gives the child a view of the same file plus a copy of the pages the member wrote, which pagemap tells from
// the file's; a range the member replaced in part is copied whole into a new file.
//
// Scheduling: a thread holds its process's memory while it runs guest code or touches guest memory, and releases it in
// its waits (pinguin_signal_interrupt_check, which every wait of the layer goes through). The member in place keeps
// the memory while any of its threads holds it; another member's thread that needs it waits, and takes it once no
// thread holds it. A member that has had it for a slice while another waited is asked to give it up: its running
// threads release it at their next safe point and wait their turn. No thread waits for the memory while it waits for
// anything else, so a member whose threads all wait costs nothing and a switch happens only for a thread with work.

enum { MAX_MEMBERS = 16, MAX_FILES = 512 };
static const uint64_t SLICE_NS = 20000000;

// file -1: the member has no view of the region; -2: its view is memory of its own with no file behind it (a range
// two members placed at the same address after the fork, see pinguin_family_claim).
struct view { uint64_t at; int file; uint64_t off; };
enum { NO_VIEW = -1, OWN_VIEW = -2 };
struct region {
    uint64_t start, len;
    int prot;      // host protection
    bool pool;     // FEX's code memory: bytes, not views
    int in_place;  // whose view or bytes are at start; -1: those of a member gone
    struct view v[MAX_MEMBERS];
    bool mixed[MAX_MEMBERS];  // the member replaced part of its view: a fork copies the range whole
    char *bytes[MAX_MEMBERS];  // pool: a member's bytes while another's are in place
    bool has[MAX_MEMBERS];     // pool: the member has bytes here
};

static inline bool has(const struct region *g, int s) { return g->v[s].file != NO_VIEW; }

struct pinguin_family {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct pinguin_proc *member[MAX_MEMBERS];
    int members, live, active;
    int waiting[MAX_MEMBERS];  // threads of each member waiting for the memory
    uint64_t live_since;
    bool yield_asked, dead;
    struct region *r;
    size_t nr, cap;
    // Mappings no member writes on its own (code, read-only data, shared memory): one host mapping for all, which no
    // member unmaps while others may use it.
    struct { uint64_t start, end; uint32_t members; } *common;
    size_t ncommon, common_cap;
    // What members mapped at fixed addresses since they joined, outside their views: FEX's allocator for a 32-bit
    // program picks the same free addresses in every member, whose memories share one 4 GiB aperture.
    struct { uint64_t start, end; int slot; } *places;
    size_t nplaces, places_cap;
    // Parts of a member's views it unmapped, each held by a placeholder: unmapped for good when the family ends.
    struct { uint64_t start, end; int slot; } *holes;
    size_t nholes, holes_cap;
    int files[MAX_FILES];
    bool adopted[MAX_FILES];  // kept from the family before, holding what other views no longer use: never grown
    int nfiles;
    uint64_t switches, switch_ns, moves, pool_bytes, copied, reused, forks, longest_wait_ns;
    uint64_t unaligned;  // regions not on whole host pages of the layer's size: a 16 KiB host cannot move those
    uint64_t watch_ns, move_ns, prot_ns, pool_ns;  // where switches spend their time
};

static char *pool_copy(uint64_t len);
static uint64_t pool_sync(char *to, const char *from, uint64_t len, bool jit);

struct region;
static inline bool has(const struct region *g, int s);
static bool probe_required(void);
static void reprotect(const struct pinguin_proc *m, uint64_t start, uint64_t end);
struct pinguin_family;
static void cut_places(struct pinguin_family *F, uint64_t start, uint64_t end, int s);
static bool views_for_placed(struct pinguin_family *F, struct region *g);

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

bool pinguin_family_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("PINGUIN_NATIVE_FAMILY");
        enabled = v && !strcmp(v, "1");
        // Where the probe is required (always on Darwin, whose moves and copies are not proven on every device): a
        // family only if it passed in this engine, else processes forked without exec keep the reply turns.
        if (enabled && probe_required() && !pinguin_family_probe(NULL)) enabled = 0;
    }
    return enabled;
}

#ifdef __linux__
static int memfd(void) { return (int)syscall(SYS_memfd_create, "pinguin-family", 1u /* MFD_CLOEXEC */); }
#else
static int memfd(void) { return -1; }  // copy-on-write duplicates instead (pinguin_host_copy_pages)
#endif
static bool move_range(uint64_t from, uint64_t to, uint64_t len) { return pinguin_host_move_pages(from, to, len); }

static int host_prot(int prot) {
    return (prot & PINGUIN_PROT_READ ? PROT_READ : 0) | (prot & PINGUIN_PROT_WRITE ? PROT_WRITE : 0) |
           (prot & PINGUIN_PROT_EXEC ? PROT_EXEC : 0);
}

static void fatal(struct pinguin_family *F, const char *what, uint64_t at) {
    pinguin_log(F->member[F->live >= 0 ? F->live : 0], "family: %s at 0x%llx failed (%d)", what,
                (unsigned long long)at, errno);
    abort();
}

// ---- memory ----

static int add_file(struct pinguin_family *F) {
    if (F->nfiles == MAX_FILES) return -1;
    int fd = memfd();
    if (fd < 0) return -1;
    F->files[F->nfiles] = fd;
    F->adopted[F->nfiles] = false;
    return F->nfiles++;
}

// The file new memory goes at the end of: the last one made, never one kept from the family before (its dead parts
// would live as long as its live ones).
static int growing_file(struct pinguin_family *F) {
    return F->nfiles && !F->adopted[F->nfiles - 1] ? F->nfiles - 1 : add_file(F);
}

static bool write_all(int fd, uint64_t off, uint64_t from, uint64_t to, uint64_t *copied) {
    for (uint64_t at = from; at < to;) {
        ssize_t n = pwrite(fd, (const void *)(uintptr_t)at, to - at, (off_t)(off + (at - from)));
        if (n <= 0) return false;
        at += (uint64_t)n;
        *copied += (uint64_t)n;
    }
    return true;
}

// Writes [start, end) into the file at off: for anonymous memory only the host pages holding something.
static bool put_range(int fd, uint64_t off, uint64_t start, uint64_t end, bool sparse, uint64_t *copied) {
    if (ftruncate(fd, (off_t)(off + (end - start)))) return false;
    if (!sparse) return write_all(fd, off, start, end, copied);
    // pinguin_mm_presence answers for whole pages of the layer's size, and a mapping can begin and end inside one (4 KiB
    // in 16): ask about the pages around it and write only what lies within.
    uint64_t page = pinguin_mm_page(), base = start & ~(page - 1), limit = (end + page - 1) & ~(page - 1);
    enum { CHUNK = 4096 };
    unsigned char present[CHUNK];
    for (uint64_t at = base; at < limit; at += CHUNK * page) {
        uint64_t n = (limit - at) / page < CHUNK ? (limit - at) / page : CHUNK;
        if (pinguin_mm_presence((const void *)(uintptr_t)at, n * page, present)) memset(present, 1, n);
        for (uint64_t i = 0, j; i < n; i = j) {
            for (j = i; j < n && !present[j] == !present[i]; j++) {}
            uint64_t from = at + i * page > start ? at + i * page : start, to = at + j * page < end ? at + j * page : end;
            if (present[i] && from < to && !write_all(fd, off + (from - start), from, to, copied)) return false;
        }
    }
    return true;
}

static void *map_view(struct pinguin_family *F, int file, uint64_t off, uint64_t len, int prot, uint64_t at) {
    void *v = mmap((void *)(uintptr_t)at, len, prot, MAP_PRIVATE | (at ? MAP_FIXED : 0), F->files[file], (off_t)off);
    return v == MAP_FAILED ? NULL : v;
}

static uint64_t file_end(struct pinguin_family *F, int file) {
    off_t end = lseek(F->files[file], 0, SEEK_END);
    return end < 0 ? 0 : ((uint64_t)end + pinguin_mm_page() - 1) & ~(pinguin_mm_page() - 1);
}

// Gives the member in slot `to` a view of g holding what the member in place (slot `from`, which is running) holds:
// the same file and the pages `from` wrote, or a copy of the whole range.
static bool copy_view(struct pinguin_family *F, struct region *g, int from, int to) {
    const struct view *src = &g->v[from];
    uint64_t hp = (uint64_t)getpagesize();
    // A copy-on-write duplicate of what is in place (Darwin): no file, no copy.
    uint64_t dup = pinguin_host_copy_pages(g->start, g->len);
    if (dup) {
        g->v[to] = (struct view){dup, OWN_VIEW, 0};
        g->mixed[to] = true;
        return true;
    }
    if (g->mixed[from] || src->file < 0) {
        // Its pages may be inaccessible to the member: readable for the copy (the member is forking, its other threads
        // stopped), then its own protections again.
        int file = add_file(F);
        uint64_t copied = 0;
        mprotect((void *)(uintptr_t)g->start, g->len, PROT_READ);
        bool put = file >= 0 && put_range(F->files[file], 0, g->start, g->start + g->len, false, &copied);
        mprotect((void *)(uintptr_t)g->start, g->len, g->prot);
        reprotect(F->member[from], g->start, g->start + g->len);
        if (!put) return false;
        void *at = map_view(F, file, 0, g->len, g->prot, 0);
        if (!at) return false;
        g->v[to] = (struct view){(uint64_t)(uintptr_t)at, file, 0};
        F->copied += copied;
        return true;
    }
    char *at = map_view(F, src->file, src->off, g->len, g->prot, 0);
    if (!at) return false;
    uint64_t n = g->len / hp, chunk = 8192;
    uint64_t *map = malloc(chunk * sizeof(*map));
    int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    bool whole = pm < 0 || !map;
    for (uint64_t i = 0; i < n && !whole; i += chunk) {
        uint64_t k = n - i < chunk ? n - i : chunk;
        if (pread(pm, map, k * sizeof(*map), (off_t)((g->start / hp + i) * sizeof(*map))) != (ssize_t)(k * sizeof(*map))) {
            whole = true;
            break;
        }
        // Written by the member: an anonymous page in memory or swapped out. A page of the file has no entry once the
        // system took it back, and the child maps the same file.
        for (uint64_t j = 0; j < k; j++)
            if (((map[j] >> 63 & 1) && !(map[j] >> 61 & 1)) || (map[j] >> 62 & 1)) {
                memcpy(at + (i + j) * hp, (const void *)(uintptr_t)(g->start + (i + j) * hp), hp);
                F->copied += hp;
            }
    }
    if (whole) {
        memcpy(at, (const void *)(uintptr_t)g->start, g->len);
        F->copied += g->len;
    }
    if (pm >= 0) close(pm);
    free(map);
    g->v[to] = (struct view){(uint64_t)(uintptr_t)at, src->file, src->off};
    return true;
}

// What the member in place wrote into its view of g: what a fork from it copies (pagemap, as copy_view reads it).
static uint64_t written_range(uint64_t start, uint64_t len) {
    uint64_t hp = (uint64_t)getpagesize(), n = len / hp, chunk = 8192, bytes = 0;
    uint64_t *map = malloc(chunk * sizeof(*map));
    int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    for (uint64_t i = 0; i < n && pm >= 0 && map; i += chunk) {
        uint64_t k = n - i < chunk ? n - i : chunk;
        if (pread(pm, map, k * sizeof(*map), (off_t)((start / hp + i) * sizeof(*map))) != (ssize_t)(k * sizeof(*map))) {
            bytes = len;
            break;
        }
        for (uint64_t j = 0; j < k; j++)
            if (((map[j] >> 63 & 1) && !(map[j] >> 61 & 1)) || (map[j] >> 62 & 1)) bytes += hp;
    }
    if (pm < 0 || !map) bytes = len;
    if (pm >= 0) close(pm);
    free(map);
    return bytes;
}

static uint64_t written(const struct region *g) { return written_range(g->start, g->len); }

// Regions are moved, mapped and protected as wholes: on a host with 16 KiB pages (Darwin) only whole host pages can be.
// The PC's 16 KiB layer runs on 4 KiB pages and would not notice: counted, and the first few said aloud.
static void check_bounds(struct pinguin_family *F, const struct region *g, const char *what) {
    uint64_t page = pinguin_mm_page();
    if (!((g->start | g->len) & (page - 1))) return;
    if (F->unaligned++ < 8 && F->member[0])
        pinguin_log(F->member[0], "family: %s 0x%llx-0x%llx is not on whole %llu KiB host pages", what,
                    (unsigned long long)g->start, (unsigned long long)(g->start + g->len),
                    (unsigned long long)(page >> 10));
}

static struct region *add_region(struct pinguin_family *F) {
    if (F->nr == F->cap) {
        size_t cap = F->cap ? F->cap * 2 : 64;
        struct region *grown = realloc(F->r, cap * sizeof(*grown));
        if (!grown) return NULL;
        F->r = grown;
        F->cap = cap;
    }
    struct region *g = &F->r[F->nr++];
    memset(g, 0, sizeof(*g));
    for (int s = 0; s < MAX_MEMBERS; s++) g->v[s].file = NO_VIEW;
    return g;
}

struct span { uint64_t start, end; };

static int by_start(const void *a, const void *b) {
    const struct span *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static bool add_span(struct span **v, size_t *n, size_t *cap, uint64_t start, uint64_t end, uint64_t lo, uint64_t hi) {
    if (start < lo) start = lo;
    if (end > hi) end = hi;
    if (start >= end) return true;
    if (*n == *cap) {
        size_t grown_cap = *cap ? *cap * 2 : 64;
        struct span *grown = realloc(*v, grown_cap * sizeof(**v));
        if (!grown) return false;
        *v = grown;
        *cap = grown_cap;
    }
    (*v)[(*n)++] = (struct span){start, end};
    return true;
}

// Appends [start, end) to spans sorted by start, merging it with the last one it touches.
static bool push_span(struct span **v, size_t *n, size_t *cap, uint64_t start, uint64_t end) {
    if (start >= end) return true;
    if (*n && start <= (*v)[*n - 1].end) {
        if (end > (*v)[*n - 1].end) (*v)[*n - 1].end = end;
        return true;
    }
    return add_span(v, n, cap, start, end, 0, UINT64_MAX);
}

// a less b, both sorted and merged.
static bool cut_spans(const struct span *a, size_t na, const struct span *b, size_t nb, struct span **out, size_t *n) {
    size_t cap = 0, j = 0;
    *out = NULL;
    *n = 0;
    for (size_t i = 0; i < na; i++) {
        uint64_t at = a[i].start;
        while (j < nb && b[j].end <= at) j++;
        for (size_t k = j; k < nb && b[k].start < a[i].end; k++) {
            if (!push_span(out, n, &cap, at, b[k].start < a[i].end ? b[k].start : a[i].end)) return false;
            if (b[k].end > at) at = b[k].end;
        }
        if (at < a[i].end && !push_span(out, n, &cap, at, a[i].end)) return false;
    }
    return true;
}

// The views a process kept when its family ended: private mappings of the family's files in place, which its next fork
// gives the child a view of (the same file and the pages written since) instead of copying those ranges again. One
// descriptor per file of the old family, shared by its entries.
struct pinguin_dormant {
    size_t n;
    struct { uint64_t start, len, off; int file; } *v;  // len 0: the range changed since
    int fds[MAX_FILES];                                  // -1: not kept, or given to the new family
    int taken[MAX_FILES];                                // the file's index in the new family, -1 if not given yet
    uint64_t reused[MAX_FILES];                          // what the coming fork would reuse of each file
    bool refused[MAX_FILES];                             // mostly what nothing uses any more: copied afresh instead
};

static void drop_dormant(struct pinguin_proc *p) {
    struct pinguin_dormant *d = p->family_dormant;
    if (!d) return;
    for (int i = 0; i < MAX_FILES; i++)
        if (d->fds[i] >= 0) close(d->fds[i]);
    free(d->v);
    free(d);
    p->family_dormant = NULL;
}

void pinguin_family_drop_dormant(struct pinguin_proc *p) { drop_dormant(p); }

void pinguin_family_forget_dormant(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_dormant *d = p->family_dormant;
    for (size_t i = 0; d && i < d->n; i++)  // the range changed: the file and what pagemap shows no longer make it
        if (d->v[i].len && d->v[i].start < end && start < d->v[i].start + d->v[i].len) d->v[i].len = 0;
}

static ssize_t find_dormant(const struct pinguin_proc *p, uint64_t start, uint64_t end) {
    const struct pinguin_dormant *d = p->family_dormant;
    for (size_t i = 0; d && i < d->n; i++)
        if (d->v[i].len && d->v[i].start == start && d->v[i].len == end - start && !d->refused[d->v[i].file])
            return (ssize_t)i;
    return -1;
}

static bool tally_dormant(struct pinguin_family *F, uint64_t start, uint64_t end, void *arg) {
    (void)F;
    struct pinguin_proc *p = arg;
    ssize_t i = find_dormant(p, start, end);
    if (i >= 0) p->family_dormant->reused[p->family_dormant->v[i].file] += end - start;
    return true;
}

// A file of the family before is taken only if at least half of it would be used again: what nothing uses any more
// stays in it as long as it lives.
static void choose_dormant(struct pinguin_family *F, struct pinguin_proc *p, const struct span *views,
                           size_t nviews);

// The dormant view of exactly [start, end), its file given to F: the file's index in F, -1 if none.
static int take_dormant(struct pinguin_family *F, struct pinguin_proc *p, uint64_t start, uint64_t end, uint64_t *off) {
    ssize_t i = find_dormant(p, start, end);
    if (i < 0) return -1;
    struct pinguin_dormant *d = p->family_dormant;
    int k = d->v[i].file;
    if (d->taken[k] < 0) {
        if (F->nfiles == MAX_FILES || d->fds[k] < 0) return -1;
        F->files[F->nfiles] = d->fds[k];
        F->adopted[F->nfiles] = true;
        d->fds[k] = -1;
        d->taken[k] = F->nfiles++;
    }
    *off = d->v[i].off;
    d->v[i].len = 0;
    return d->taken[k];
}

// Keeps member r's views in place as p's dormant views when its family ends (caller holds F->lock, r in place).
static void keep_dormant(struct pinguin_family *F, int r, struct pinguin_proc *p) {
    drop_dormant(p);
    size_t kept = 0;
    for (size_t i = 0; i < F->nr; i++)
        kept += !F->r[i].pool && has(&F->r[i], r) && F->r[i].v[r].file >= 0 && !F->r[i].mixed[r];
    if (!kept) return;
    struct pinguin_dormant *d = calloc(1, sizeof(*d));
    if (!d || !(d->v = calloc(kept, sizeof(*d->v)))) {
        free(d);
        return;
    }
    for (int k = 0; k < MAX_FILES; k++) d->fds[k] = d->taken[k] = -1;
    for (size_t i = 0; i < F->nr; i++) {
        const struct region *g = &F->r[i];
        if (g->pool || !has(g, r) || g->v[r].file < 0 || g->mixed[r]) continue;
        int k = g->v[r].file;
        if (d->fds[k] < 0 && (d->fds[k] = fcntl(F->files[k], F_DUPFD_CLOEXEC, 0)) < 0) continue;
        d->v[d->n].start = g->start;
        d->v[d->n].len = g->len;
        d->v[d->n].off = g->v[r].off;
        d->v[d->n++].file = k;
    }
    __atomic_store_n(&p->family_dormant, d, __ATOMIC_RELEASE);  // its threads may be running
}

static bool copy_view(struct pinguin_family *F, struct region *g, int from, int to);

// A range of the forking member p (slot ps) no region holds yet: into a file, p's view in place, c's (slot cs) aside.
static bool new_region(struct pinguin_family *F, const struct pinguin_mapping *m, uint64_t start, uint64_t end, int ps,
                       int cs) {
    uint64_t len = end - start;
    int prot = host_prot(m->prot);
    struct region *g = add_region(F);
    if (!g) return false;
    g->start = start;
    g->len = len;
    g->prot = prot;
    g->in_place = ps;
    check_bounds(F, g, m->pool ? "FEX code memory" : "a view");
    if (m->pool) {
        g->pool = true;
        g->bytes[cs] = pool_copy(len);
        if (!g->bytes[cs]) { F->nr--; return false; }
        pool_sync(g->bytes[cs], (const char *)(uintptr_t)start, len, false);
        g->has[ps] = g->has[cs] = true;
        F->copied += len;
        return true;
    }
    // A copy-on-write duplicate for the child (Darwin): p's memory stays in place as it is.
    uint64_t dup = pinguin_host_copy_pages(start, len);
    if (dup) {
        void *hold = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (hold == MAP_FAILED) {
            munmap((void *)(uintptr_t)dup, len);
            F->nr--;
            return false;
        }
        g->v[ps] = (struct view){(uint64_t)(uintptr_t)hold, OWN_VIEW, 0};
        g->v[cs] = (struct view){dup, OWN_VIEW, 0};
        g->mixed[ps] = g->mixed[cs] = true;
        return true;
    }
    // Held as a view when p's last family ended and unchanged since: the child gets a view of the same file and what
    // p wrote since; nothing is copied for the rest.
    uint64_t reused_off = 0;
    int reused = take_dormant(F, F->member[ps], start, end, &reused_off);
    if (reused >= 0) {
        void *hold = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (hold == MAP_FAILED) { F->nr--; return false; }
        g->v[ps] = (struct view){(uint64_t)(uintptr_t)hold, reused, reused_off};
        if (!copy_view(F, g, ps, cs)) {
            munmap(hold, len);
            F->nr--;
            return false;
        }
        F->reused += len;
        return true;
    }
    int file = growing_file(F);
    if (file < 0) { F->nr--; return false; }
    uint64_t off = file_end(F, file);
    if (off > (1ull << 40)) {  // a file per terabyte of address space
        file = add_file(F);
        off = 0;
        if (file < 0) { F->nr--; return false; }
    }
    uint64_t copied = 0;
    bool sparse = (m->flags & PINGUIN_MAP_ANONYMOUS) && !m->viewed;
    if (!put_range(F->files[file], off, start, end, sparse, &copied)) { F->nr--; return false; }
    void *child = map_view(F, file, off, len, prot, 0);
    void *hold = child ? mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) : MAP_FAILED;
    if (hold == MAP_FAILED) {
        if (child) munmap(child, len);
        F->nr--;
        return false;
    }
    pinguin_watch_forget_range(start, end);
    bool in_file = pinguin_filemem_backs(start, len);
    if (!map_view(F, file, off, len, prot, start)) fatal(F, "putting a view in place", start);
    if (in_file) pinguin_filemem_forget(start, len);  // copied into the view: the old file pages go
    g->v[ps] = (struct view){(uint64_t)(uintptr_t)hold, file, off};
    g->v[cs] = (struct view){(uint64_t)(uintptr_t)child, file, off};
    F->copied += copied;
    return true;
}

static void add_hole(struct pinguin_family *F, uint64_t start, uint64_t end, int s) {
    if (F->nholes == F->holes_cap) {
        size_t cap = F->holes_cap ? F->holes_cap * 2 : 32;
        void *grown = realloc(F->holes, cap * sizeof(*F->holes));
        if (!grown) return;  // the placeholder then stays until the process ends
        F->holes = grown;
        F->holes_cap = cap;
    }
    F->holes[F->nholes].start = start;
    F->holes[F->nholes].end = end;
    F->holes[F->nholes++].slot = s;
}

// Member s maps over [start, end), or leaves: no hole of its there any more (caller holds F->lock).
static void fill_holes(struct pinguin_family *F, uint64_t start, uint64_t end, int s) {
    for (size_t i = 0; i < F->nholes; i++) {
        if (F->holes[i].slot != s || F->holes[i].end <= start || end <= F->holes[i].start) continue;
        uint64_t a = F->holes[i].start, b = F->holes[i].end;
        F->holes[i--] = F->holes[--F->nholes];
        if (a < start) add_hole(F, a, start, s);
        if (end < b) add_hole(F, end, b, s);
    }
}

// A member's copy of FEX's code memory: anonymous memory of its own, whose pages exist only where something was
// written, as in the live range (most of a code buffer is never used).
static char *pool_copy(uint64_t len) {
    void *at = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return at == MAP_FAILED ? NULL : at;
}

// Makes to's copy of len bytes hold what from holds, looking only at the pages either side holds (pinguin_mm_presence,
// per page of the layer's size; a page neither holds reads as zero on both). Returns the bytes written.
static uint64_t pool_sync(char *to, const char *from, uint64_t len, bool jit) {
    uint64_t page = pinguin_mm_page(), written = 0;
    enum { CHUNK = 1024 };
    unsigned char in_from[CHUNK], in_to[CHUNK];
    for (uint64_t at = 0; at < len; at += CHUNK * page) {
        uint64_t n = (len - at + page - 1) / page < CHUNK ? (len - at + page - 1) / page : CHUNK;
        if (pinguin_mm_presence(from + at, n * page, in_from)) memset(in_from, 1, n);
        if (pinguin_mm_presence(to + at, n * page, in_to)) memset(in_to, 1, n);
        for (uint64_t i = 0; i < n; i++) {
            if (!in_from[i] && !in_to[i]) continue;  // nothing on either side: zero on both
            uint64_t off = at + i * page, k = len - off < page ? len - off : page;
            if (in_from[i] && !memcmp(to + off, from + off, k)) continue;
            if (in_from[i]) memcpy(to + off, from + off, k);
            else {
                const uint64_t *w = (const uint64_t *)(to + off);
                size_t z = 0;
                while (z < k / 8 && !w[z]) z++;
                if (z == k / 8) continue;
                memset(to + off, 0, k);
            }
            if (jit) pinguin_jit_exchanged((uint64_t)(uintptr_t)(to + off), k);
            written += k;
        }
    }
    return written;
}

// Member s keeps no bytes of FEX's code memory g any longer; what is in place stays until another member's replace it.
static void drop_pool_bytes(struct region *g, int s) {
    if (g->bytes[s]) munmap(g->bytes[s], g->len);
    g->bytes[s] = NULL;
    g->has[s] = false;
    if (g->in_place == s) g->in_place = -1;
}

// A member other than s that still has bytes of g, or -1.
static int pool_heir(const struct pinguin_family *F, const struct region *g, int s) {
    for (int k = 0; k < MAX_MEMBERS; k++)
        if (k != s && g->has[k] && F->member[k]) return k;
    return -1;
}

// Regions of FEX's code memory no member has bytes of: they go, their memory goes back to the layer, and code
// memory given there later is the taker's own until a fork shares it.
static void forget_empty_pools(struct pinguin_family *F) {
    size_t n = 0;
    for (size_t i = 0; i < F->nr; i++) {
        bool kept = !F->r[i].pool;
        for (int k = 0; k < MAX_MEMBERS && !kept; k++) kept = F->r[i].has[k];
        if (kept) F->r[n++] = F->r[i];
    }
    F->nr = n;
}

static void pool_switch(struct pinguin_family *F, struct region *g, int s) {
    if (g->in_place == s || !g->has[s]) return;
    char *live = (char *)(uintptr_t)g->start;
    int out = g->in_place;
    if (out >= 0 && F->member[out]) {  // the outgoing member's bytes, kept up to date where they changed
        if (!g->bytes[out] && !(g->bytes[out] = pool_copy(g->len))) fatal(F, "saving FEX's code memory", g->start);
        pool_sync(g->bytes[out], live, g->len, false);
    }
    F->pool_bytes += pool_sync(live, g->bytes[s], g->len, true);
    g->in_place = s;
}

// Gives [start, end), whole host pages, member m's protections again after a move: each host page the union of what m
// maps in it, as the layer does outside a family (a host with 16 KiB pages protects only whole ones). The host moved
// each mapping with its own protection already; qemu-user, which runs the PC's tests, gives a moved range the
// protection of its first page in its own records. m's maps are sorted, and its threads hold no memory now, so none
// changes them meanwhile.
static void reprotect(const struct pinguin_proc *m, uint64_t start, uint64_t end) {
    uint64_t page = pinguin_mm_page(), pending = UINT64_MAX;  // a host page more maps may still share, and its access
    int pending_prot = 0;
    bool pending_kept = false;  // it holds code FEX protects: unwritable whatever its neighbours (as page_holds)
#define FLUSH() mprotect((void *)(uintptr_t)pending, page, pending_kept ? pending_prot & ~PROT_WRITE : pending_prot)
    for (size_t i = 0; i < m->nmaps; i++) {
        const struct pinguin_mapping *map = &m->maps[i];
        uint64_t a = map->start > start ? map->start : start, b = map->end < end ? map->end : end;
        if (a >= b) continue;
        int prot = host_prot(map->prot);
        bool kept = pinguin_mm_keeps_unwritable(m, map);
        uint64_t first = a & ~(page - 1), last = (b - 1) & ~(page - 1);
        if (first == pending) {
            pending_prot |= prot;
            pending_kept |= kept;
        } else {
            if (pending != UINT64_MAX) FLUSH();
            pending = first;
            pending_prot = prot;
            pending_kept = kept;
        }
        if (last == first) continue;
        FLUSH();  // no later map reaches back into it
        if (first + page < last)
            mprotect((void *)(uintptr_t)(first + page), last - first - page, kept ? prot & ~PROT_WRITE : prot);
        pending = last;
        pending_prot = prot;
        pending_kept = kept;
    }
    if (pending != UINT64_MAX) FLUSH();
#undef FLUSH
}

// Puts member s's views in place (caller holds F->lock; no thread holds the memory).
static void switch_to(struct pinguin_family *F, int s) {
    uint64_t began = now_ns();
    for (size_t i = 0; i < F->nr; i++) {
        struct region *g = &F->r[i];
        if (g->pool) {
            uint64_t t = now_ns();
            pool_switch(F, g, s);
            F->pool_ns += now_ns() - t;
            continue;
        }
        if (!has(g, s) || g->in_place == s) continue;
        uint64_t t0 = now_ns();
        pinguin_watch_forget_range(g->start, g->start + g->len);
        uint64_t t1 = now_ns();
        if (g->in_place >= 0 && !move_range(g->start, g->v[g->in_place].at, g->len)) fatal(F, "moving a view out", g->start);
        if (!move_range(g->v[s].at, g->start, g->len)) fatal(F, "moving a view in", g->start);
        uint64_t t2 = now_ns();
        reprotect(F->member[s], g->start, g->start + g->len);
        uint64_t t3 = now_ns();
        F->watch_ns += t1 - t0;
        F->move_ns += t2 - t1;
        F->prot_ns += t3 - t2;
        F->moves += g->in_place >= 0 ? 2 : 1;
        g->in_place = s;
    }
    uint64_t now = now_ns();
    if (F->live != s) F->switches++;
    F->switch_ns += now - began;
    F->live = s;
    F->live_since = now;
    F->yield_asked = false;
    pthread_cond_broadcast(&F->changed);
}

// Calls `each` for every part of [start, end) that no region holds.
static bool uncovered(struct pinguin_family *F, uint64_t start, uint64_t end,
                      bool (*each)(struct pinguin_family *, uint64_t, uint64_t, void *), void *arg) {
    uint64_t at = start;
    while (at < end) {
        uint64_t next = end;
        bool inside = false;
        for (size_t i = 0; i < F->nr && !inside; i++) {
            const struct region *g = &F->r[i];
            if (g->start <= at && at < g->start + g->len) {
                at = g->start + g->len;
                inside = true;
            } else if (g->start > at && g->start < next) {
                next = g->start;
            }
        }
        if (inside) continue;
        if (!each(F, at, next, arg)) return false;
        at = next;
    }
    return true;
}

struct fork_arg { const struct pinguin_mapping *m, *maps; size_t nmaps; int ps, cs; };

// What new_region needs to know of the part [start, end) of p's host pages (maps sorted): the access of what it holds,
// whether all of it is anonymous memory, whether some was held as a view before.
static struct pinguin_mapping part_of(const struct pinguin_mapping *maps, size_t n, uint64_t start, uint64_t end) {
    struct pinguin_mapping m = {.start = start, .end = end, .flags = PINGUIN_MAP_ANONYMOUS};
    for (size_t i = 0; i < n; i++) {
        if (maps[i].end <= start || maps[i].start >= end) continue;
        m.prot |= maps[i].prot;
        if (!(maps[i].flags & PINGUIN_MAP_ANONYMOUS)) m.flags &= ~PINGUIN_MAP_ANONYMOUS;
        m.viewed |= maps[i].viewed;
        m.pool |= maps[i].pool;
    }
    return m;
}

// What new_region would write for a part of m: the pages holding something of anonymous memory, all of the rest.
// m is the mapping itself (FEX's code memory), or NULL for a part of the views' host pages (found in maps).
struct need_arg { const struct pinguin_mapping *m, *maps; size_t nmaps; uint64_t need; struct pinguin_proc *p; };
static bool count_part(struct pinguin_family *F, uint64_t start, uint64_t end, void *arg) {
    struct need_arg *a = arg;
    (void)F;
    if (find_dormant(a->p, start, end) >= 0) {  // a view of p's from its last family: what p wrote since
        a->need += written_range(start, end - start);
        return true;
    }
    struct pinguin_mapping part = a->m ? *a->m : part_of(a->maps, a->nmaps, start, end);
    if (part.pool || !(part.flags & PINGUIN_MAP_ANONYMOUS) || part.viewed) {
        a->need += end - start;
        return true;
    }
    uint64_t page = pinguin_mm_page(), base = start & ~(page - 1), limit = (end + page - 1) & ~(page - 1);
    enum { CHUNK = 4096 };
    unsigned char present[CHUNK];
    for (uint64_t at = base; at < limit; at += CHUNK * page) {
        uint64_t n = (limit - at) / page < CHUNK ? (limit - at) / page : CHUNK;
        if (pinguin_mm_presence((const void *)(uintptr_t)at, n * page, present)) memset(present, 1, n);
        for (uint64_t i = 0; i < n; i++) a->need += present[i] ? page : 0;
    }
    return true;
}
static bool fork_part(struct pinguin_family *F, uint64_t start, uint64_t end, void *arg) {
    struct fork_arg *a = arg;
    struct pinguin_mapping part = a->m ? *a->m : part_of(a->maps, a->nmaps, start, end);
    return new_region(F, &part, start, end, a->ps, a->cs);
}

// Private memory each member writes on its own, anonymous memory kept in a file (core/filemem.c) included: its view
// is a private mapping of the family's file like any other's.
static bool debug_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("PINGUIN_NATIVE_FAMILY_DEBUG") != NULL;
    return on;
}

static bool shareable(const struct pinguin_mapping *m) {
    return (m->prot & PINGUIN_PROT_WRITE) && (m->prot & PINGUIN_PROT_READ) && !(m->flags & PINGUIN_MAP_SHARED) && !m->sysv;
}

bool pinguin_family_viewed(const struct pinguin_mapping *m) { return shareable(m); }

// FEX's code memory is exchanged by bytes where it is written. A host that maps it twice (iOS: code runs from an alias
// the process may not write, and is written through another, core/jitpool.c) records both; the alias it runs from is
// the same memory and stays as it is. Writing there faulted on an iPad (KERN_PROTECTION_FAILURE in pool_sync).
static bool exchanged_code(const struct pinguin_mapping *m) { return m->pool && (m->prot & PINGUIN_PROT_WRITE); }

static bool push_common(struct pinguin_family *F, uint64_t start, uint64_t end, uint32_t members) {
    if (F->ncommon == F->common_cap) {
        size_t cap = F->common_cap ? F->common_cap * 2 : 64;
        void *grown = realloc(F->common, cap * sizeof(*F->common));
        if (!grown) return false;
        F->common = grown;
        F->common_cap = cap;
    }
    F->common[F->ncommon].start = start;
    F->common[F->ncommon].end = end;
    F->common[F->ncommon++].members = members;
    return true;
}

// c (slot cs) shares with p (slot ps) what p shares as one mapping in [start, end): entries p is in take c in too, the
// rest of the range becomes a new entry for both (caller holds F->lock).
static bool cover_common(struct pinguin_family *F, uint64_t start, uint64_t end, int ps, int cs) {
    struct span *mine = NULL, *rest = NULL;
    size_t n = 0, cap = 0, nrest = 0;
    bool ok = true;
    for (size_t i = 0; i < F->ncommon && ok; i++) {
        if (!(F->common[i].members >> ps & 1) || F->common[i].end <= start || end <= F->common[i].start) continue;
        F->common[i].members |= 1u << cs;
        ok = add_span(&mine, &n, &cap, F->common[i].start, F->common[i].end, start, end);
    }
    if (ok) {
        qsort(mine, n, sizeof(*mine), by_start);
        struct span *merged = NULL, whole = {start, end};
        size_t nmerged = 0, mcap = 0;
        for (size_t i = 0; i < n && ok; i++) ok = push_span(&merged, &nmerged, &mcap, mine[i].start, mine[i].end);
        ok = ok && cut_spans(&whole, 1, merged, nmerged, &rest, &nrest);
        for (size_t i = 0; i < nrest && ok; i++) ok = push_common(F, rest[i].start, rest[i].end, 1u << ps | 1u << cs);
        free(merged);
    }
    free(mine);
    free(rest);
    return ok;
}
static bool common_part(struct pinguin_family *F, uint64_t start, uint64_t end, void *arg) {
    const struct fork_arg *a = arg;
    return cover_common(F, start, end, a->ps, a->cs);
}

// The host pages p maps, as sorted, merged spans of whole host pages: those holding private writable memory and no
// shared memory become a view per member; all the others are one mapping for the family. FEX's code memory is left
// out: its regions are its allocations. A host page holding both private writable memory and shared memory stays one
// mapping (said aloud): the private part is then not each member's own.
static bool host_spans(struct pinguin_proc *p, const struct pinguin_mapping *maps, size_t n, struct span **views,
                       size_t *nviews, struct span **common, size_t *ncommon) {
    uint64_t page = pinguin_mm_page();
    struct span *want = NULL, *shared = NULL, *other = NULL;
    size_t nwant = 0, nshared = 0, nother = 0, cw = 0, cs = 0, co = 0;
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        if (maps[i].pool) continue;
        uint64_t a = maps[i].start & ~(page - 1), b = (maps[i].end + page - 1) & ~(page - 1);
        if (shareable(&maps[i])) ok = push_span(&want, &nwant, &cw, a, b);
        else ok = push_span(&other, &nother, &co, a, b);
        if (ok && ((maps[i].flags & PINGUIN_MAP_SHARED) || maps[i].sysv)) ok = push_span(&shared, &nshared, &cs, a, b);
    }
    *views = *common = NULL;
    *nviews = *ncommon = 0;
    ok = ok && cut_spans(want, nwant, shared, nshared, views, nviews);
    if (ok && *nviews != nwant) {
        static bool said;
        if (!said) {
            said = true;
            pinguin_log(p, "family: pid %d has private writable memory in a host page with shared memory: kept as one "
                        "mapping for its family", p->pid);
        }
    }
    // Everything else it maps: what is not private writable, and private writable memory beside shared memory.
    struct span *all = NULL;
    size_t nall = 0, ca = 0;
    for (size_t i = 0, j = 0; ok && (i < nother || j < nwant);) {
        bool from_other = j >= nwant || (i < nother && other[i].start < want[j].start);
        const struct span *next = from_other ? &other[i++] : &want[j++];
        ok = push_span(&all, &nall, &ca, next->start, next->end);
    }
    ok = ok && cut_spans(all, nall, *views, *nviews, common, ncommon);
    free(want);
    free(shared);
    free(other);
    free(all);
    return ok;
}

// Takes [start, end) out of the common entries (caller holds F->lock).
static bool cut_common(struct pinguin_family *F, uint64_t start, uint64_t end) {
    for (size_t i = 0; i < F->ncommon; i++) {
        uint64_t a = F->common[i].start, b = F->common[i].end;
        if (b <= start || end <= a) continue;
        uint32_t members = F->common[i].members;
        F->common[i] = F->common[--F->ncommon];
        i--;
        if (a < start && !push_common(F, a, start, members)) return false;
        if (end < b && !push_common(F, end, b, members)) return false;
    }
    return true;
}

static void dissolve(struct pinguin_family *F);

static void choose_dormant(struct pinguin_family *F, struct pinguin_proc *p, const struct span *views,
                           size_t nviews) {
    struct pinguin_dormant *d = p->family_dormant;
    if (!d) return;
    for (size_t i = 0; i < nviews; i++) uncovered(F, views[i].start, views[i].end, tally_dormant, p);
    for (int k = 0; k < MAX_FILES; k++) {
        if (d->fds[k] < 0) continue;
        off_t size = lseek(d->fds[k], 0, SEEK_END);
        d->refused[k] = size > 0 && d->reused[k] * 2 < (uint64_t)size;
    }
}

// Whether the host makes copy-on-write copies of a range (pinguin_host_copy_pages): tried once on a page of its own.
static bool host_copies(void) {
    static int known = -1;
    if (known < 0) {
        uint64_t page = pinguin_mm_page();
        void *one = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint64_t dup = one != MAP_FAILED ? pinguin_host_copy_pages((uint64_t)(uintptr_t)one, page) : 0;
        if (dup) munmap((void *)(uintptr_t)dup, page);
        if (one != MAP_FAILED) munmap(one, page);
        known = dup != 0;
    }
    return known;
}

bool pinguin_family_fork(struct pinguin_proc *p, struct pinguin_proc *c) {
    // p's mappings as they are (its other threads are stopped): the family's lock is never taken before p's.
    pthread_mutex_lock(&p->lock);
    size_t nmaps = p->nmaps;
    struct pinguin_mapping *maps = malloc((nmaps + 1) * sizeof(*maps));
    if (maps) memcpy(maps, p->maps, nmaps * sizeof(*maps));
    pthread_mutex_unlock(&p->lock);
    if (!maps) return false;
    struct pinguin_family *F = p->family;
    if (!F) {
        F = calloc(1, sizeof(*F));
        if (!F) { free(maps); return false; }
        pthread_mutex_init(&F->lock, NULL);
        pthread_cond_init(&F->changed, NULL);
        F->member[0] = p;
        F->members = 1;
        F->live = 0;
        F->live_since = now_ns();
        // Every thread of p counts as holding the memory: those in a wait release it at their next check.
        pthread_mutex_lock(&p->lock);
        for (struct pinguin_thread *t = p->threads; t; t = t->next) {
            t->family_held = F;
            F->active++;
        }
        p->family_slot = 0;
        __atomic_store_n(&p->family, F, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_lock(&F->lock);
    int cs = -1, ps = p->family_slot;
    for (int s = 0; s < MAX_MEMBERS && cs < 0; s++)
        if (!F->member[s]) cs = s;
    bool ok = cs >= 0 && F->live == ps;
    // Whole host pages: a host with 16 KiB pages moves and protects only those, so what shares one with private
    // writable memory (a program's read-only GOT beside its data) becomes part of that view.
    struct span *views = NULL, *commons = NULL;
    size_t nviews = 0, ncommons = 0;
    ok = ok && host_spans(p, maps, nmaps, &views, &nviews, &commons, &ncommons);
    if (ok) choose_dormant(F, p, views, nviews);
    // Only new storage competes with the app for headroom: check before copying anything. Where the host makes
    // copy-on-write copies (Darwin), only FEX's code memory is copied: the views cost nothing until written. Counting
    // them as copies refused Tomb Raider's forks on an iPad ("would copy 2883 MiB with 2553 MiB of memory left").
    uint64_t need = 0;
    bool copies = host_copies();
    for (size_t i = 0; ok && i < F->nr; i++) {
        const struct region *g = &F->r[i];
        if (g->pool ? g->has[ps] : !copies && has(g, ps) && (g->mixed[ps] || g->v[ps].file < 0)) need += g->len;
        else if (!g->pool && !copies && has(g, ps)) need += written(g);
    }
    for (size_t i = 0; ok && i < nmaps; i++) {
        struct need_arg a = {&maps[i], maps, nmaps, 0, p};
        if (exchanged_code(&maps[i]) && uncovered(F, maps[i].start, maps[i].end, count_part, &a)) need += a.need;
    }
    for (size_t i = 0; ok && !copies && i < nviews; i++) {
        struct need_arg a = {NULL, maps, nmaps, 0, p};
        if (uncovered(F, views[i].start, views[i].end, count_part, &a)) need += a.need;
    }
    uint64_t available = pinguin_host_memory_available();
    if (ok && available != UINT64_MAX && need + (128ull << 20) > available) {
        pinguin_log(p, "pid %d: fork refused: it would copy %llu MiB with %llu MiB of memory left", p->pid,
                    (unsigned long long)(need >> 20), (unsigned long long)(available >> 20));
        errno = ENOMEM;
        ok = false;
    }
    // What p shares with others already: c gets p's content, which is in place (p's forking thread holds it).
    size_t before = F->nr;
    for (size_t i = 0; ok && i < before; i++) {
        struct region *g = &F->r[i];
        if (g->pool) {
            if (!g->has[ps]) continue;
            ok = (g->bytes[cs] = pool_copy(g->len)) != NULL;
            if (ok) {
                pool_sync(g->bytes[cs], (const char *)(uintptr_t)g->start, g->len, false);
                g->has[cs] = true;
                F->copied += g->len;
            }
        } else if (has(g, ps)) {
            ok = copy_view(F, g, ps, cs);
        }
    }
    if (debug_log())
        for (size_t i = 0; i < nmaps; i++)
            pinguin_log(p, "family: fork of pid %d: 0x%llx-0x%llx prot %d flags 0x%x%s%s%s", p->pid,
                        (unsigned long long)maps[i].start, (unsigned long long)maps[i].end, maps[i].prot, maps[i].flags,
                        shareable(&maps[i]) ? " viewed" : " common", maps[i].pool ? " pool" : "",
                        maps[i].inherited ? " inherited" : "");
    // What nobody shared yet: FEX's code memory as it is allocated, then the views' host pages, then the rest.
    for (size_t i = 0; ok && i < nmaps; i++) {
        struct fork_arg a = {&maps[i], maps, nmaps, ps, cs};
        if (exchanged_code(&maps[i])) ok = uncovered(F, maps[i].start, maps[i].end, fork_part, &a);
    }
    for (size_t i = 0; ok && i < nviews; i++) {
        struct fork_arg a = {NULL, maps, nmaps, ps, cs};
        ok = uncovered(F, views[i].start, views[i].end, fork_part, &a);
    }
    for (size_t i = 0; ok && i < ncommons; i++) {
        struct fork_arg a = {NULL, maps, nmaps, ps, cs};
        ok = uncovered(F, commons[i].start, commons[i].end, common_part, &a);
    }
    // Host pages of p's made regions here may hold what other members placed beside p's memory: theirs too.
    for (size_t i = before; ok && i < F->nr; i++)
        if (!F->r[i].pool && views_for_placed(F, &F->r[i])) reprotect(p, F->r[i].start, F->r[i].start + F->r[i].len);
    free(views);
    free(commons);
    if (ok) {
        F->member[cs] = c;
        F->members++;
        F->forks++;
        c->family_slot = cs;
        __atomic_store_n(&c->family, F, __ATOMIC_RELEASE);
    } else {
        pinguin_log(p, "family: pid %d cannot share its memory with pid %d (%d)", p->pid, c->pid, errno);
        for (size_t i = 0; i < F->nr; i++) {  // drop what c got
            struct region *g = &F->r[i];
            if (g->pool) {
                if (g->bytes[cs]) munmap(g->bytes[cs], g->len);
                g->bytes[cs] = NULL;
                g->has[cs] = false;
            } else if (cs >= 0 && has(g, cs)) {
                munmap((void *)(uintptr_t)g->v[cs].at, g->len);
                g->v[cs].file = NO_VIEW;
            }
        }
        if (F->members <= 1) dissolve(F);  // a family made for this fork
    }
    pthread_mutex_unlock(&F->lock);
    free(maps);
    drop_dormant(p);  // what was not taken belongs to no view any more
    if (ok) {  // held as views from now on: a later copy reads all of it
        pthread_mutex_lock(&p->lock);
        for (size_t i = 0; i < p->nmaps; i++)
            if (shareable(&p->maps[i]) && !p->maps[i].pool) p->maps[i].viewed = true;
        pthread_mutex_unlock(&p->lock);
    }
    return ok;
}

// The last member keeps its views in place for good: the family goes (caller holds F->lock).
static void dissolve(struct pinguin_family *F) {
    int r = -1;
    for (int s = 0; s < MAX_MEMBERS; s++)
        if (F->member[s]) r = s;
    if (r >= 0) {
        if (F->live != r) switch_to(F, r);
        struct pinguin_proc *p = F->member[r];
        pinguin_log(p, "family: pid %d alone again after %llu forks: %llu switches in %llu ms, %llu moves, "
                    "%llu MiB copied, %llu MiB of earlier views reused, %llu KiB of FEX code copied, longest wait for "
                    "the memory %llu ms, %llu regions not on whole host pages; switches spent %llu ms forgetting code "
                    "watches, %llu ms moving, %llu ms protecting, %llu ms on FEX's code memory",
                    p->pid, (unsigned long long)F->forks, (unsigned long long)F->switches,
                    (unsigned long long)(F->switch_ns / 1000000), (unsigned long long)F->moves,
                    (unsigned long long)(F->copied >> 20), (unsigned long long)(F->reused >> 20),
                    (unsigned long long)(F->pool_bytes >> 10),
                    (unsigned long long)(F->longest_wait_ns / 1000000), (unsigned long long)F->unaligned,
                    (unsigned long long)(F->watch_ns / 1000000), (unsigned long long)(F->move_ns / 1000000),
                    (unsigned long long)(F->prot_ns / 1000000), (unsigned long long)(F->pool_ns / 1000000));
        keep_dormant(F, r, p);
        for (size_t i = 0; i < F->nr; i++) {
            struct region *g = &F->r[i];
            if (!g->pool && has(g, r)) munmap((void *)(uintptr_t)g->v[r].at, g->len);
            if (g->bytes[r]) munmap(g->bytes[r], g->len);
        }
        // What it unmapped while it shared: whole host pages of it go as outside a family (inside the low 4 GiB
        // aperture they stay reserved).
        uint64_t page = pinguin_mm_page();
        for (size_t i = 0; i < F->nholes; i++) {
            uint64_t a = (F->holes[i].start + page - 1) & ~(page - 1), b = F->holes[i].end & ~(page - 1);
            if (F->holes[i].slot == r && a < b) pinguin_mm_release_host(p, a, b - a);
        }
        __atomic_store_n(&p->family, NULL, __ATOMIC_RELEASE);  // what its threads held goes with it
        F->member[r] = NULL;
    }
    for (int i = 0; i < F->nfiles; i++) close(F->files[i]);
    free(F->common);
    F->common = NULL;
    F->ncommon = F->common_cap = 0;
    free(F->holes);
    F->holes = NULL;
    F->nholes = F->holes_cap = 0;
    free(F->places);
    F->places = NULL;
    F->nplaces = F->places_cap = 0;
    free(F->r);
    F->r = NULL;
    F->nr = F->cap = 0;
    F->nfiles = 0;
    F->members = 0;
    F->live = -1;
    F->active = 0;
    F->dead = true;  // kept: a thread may still be waking in pinguin_family_hold
    pthread_cond_broadcast(&F->changed);
}

void pinguin_family_leave(struct pinguin_proc *p) {
    struct pinguin_family *F = p->family;
    if (!F) return;
    int holding = 0;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next)
        if (t->family_held == F) {
            t->family_held = NULL;
            holding++;
        }
    pthread_mutex_unlock(&p->lock);
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->nr; i++) {
        struct region *g = &F->r[i];
        if (g->pool) {
            // Code memory p was given that another member still runs from its own copy stays the latter's: the
            // layer would give it to another process, whose code the family's switches would then overwrite.
            int k = g->has[s] ? pool_heir(F, g, s) : -1;
            if (k >= 0) pinguin_jit_hand_over(p, g->start, g->start + g->len, F->member[k]);
            drop_pool_bytes(g, s);
        } else if (has(g, s)) {
            munmap((void *)(uintptr_t)g->v[s].at, g->len);  // its view, or what holds its place while it is in place
            g->v[s].file = NO_VIEW;
            g->mixed[s] = false;
        }
        if (g->in_place == s) g->in_place = -1;  // stays until another view replaces it
    }
    forget_empty_pools(F);
    for (size_t i = 0; i < F->ncommon; i++) F->common[i].members &= ~(1u << s);
    fill_holes(F, 0, UINT64_MAX, s);
    cut_places(F, 0, UINT64_MAX, s);
    if (F->live == s) {
        F->active -= holding;
        if (F->active != 0) pinguin_log(p, "family: pid %d leaves with %d threads holding the memory", p->pid, F->active);
        F->live = -1;
        F->active = 0;
    }
    F->member[s] = NULL;
    F->members--;
    __atomic_store_n(&p->family, NULL, __ATOMIC_RELEASE);
    if (F->members <= 1) dissolve(F);
    pthread_cond_broadcast(&F->changed);
    pthread_mutex_unlock(&F->lock);
}

// ---- scheduling ----

static bool others_waiting(const struct pinguin_family *F, int s) {
    for (int k = 0; k < MAX_MEMBERS; k++)
        if (k != s && F->waiting[k]) return true;
    return false;
}

void pinguin_family_hold(struct pinguin_thread *t) {
    struct pinguin_proc *p = t->proc;
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F || t->family_held == F) return;
    pthread_mutex_lock(&F->lock);
    uint64_t began = 0;
    struct pinguin_proc *ask = NULL;
    for (;;) {
        if (F->dead || p->family != F) {
            pthread_mutex_unlock(&F->lock);
            return;
        }
        int s = p->family_slot;
        if (F->live == s && !(F->yield_asked && others_waiting(F, s))) break;
        // Its process freezing for a fork (core/procs.c, freeze_others): the forking thread holds the memory and waits
        // for this one to stop, which it does here. Waiting on, it never would, and the fork gave up after 2 s.
        if (__atomic_load_n(&p->freezing, __ATOMIC_ACQUIRE) && p->freezer != t) {
            pthread_mutex_unlock(&F->lock);
            pinguin_proc_park(&t->ctx);
            pthread_mutex_lock(&F->lock);
            continue;
        }
        if (F->live != s && F->active == 0) {
            switch_to(F, s);
            break;
        }
        uint64_t now = now_ns();
        if (!began) began = now;
        if (F->live >= 0 && F->live != s && !F->yield_asked && now - F->live_since > SLICE_NS) {
            F->yield_asked = true;
            ask = F->member[F->live];
        }
        F->waiting[s]++;
        if (ask) {  // out of its translated code, to its next safe point
            pthread_mutex_unlock(&F->lock);
            pinguin_request_exits(ask);
            ask = NULL;
            pthread_mutex_lock(&F->lock);
        } else {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 5000000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&F->changed, &F->lock, &until);
        }
        if (p->family == F) F->waiting[p->family_slot]--;
    }
    if (began && now_ns() - began > F->longest_wait_ns) F->longest_wait_ns = now_ns() - began;
    F->active++;
    t->family_held = F;
    pthread_mutex_unlock(&F->lock);
}

void pinguin_family_release(struct pinguin_thread *t) {
    struct pinguin_family *F = __atomic_load_n(&t->proc->family, __ATOMIC_ACQUIRE);
    if (!F || t->family_held != F) return;
    pthread_mutex_lock(&F->lock);
    if (t->family_held == F && t->proc->family == F) {
        t->family_held = NULL;
        if (--F->active == 0) pthread_cond_broadcast(&F->changed);
    }
    pthread_mutex_unlock(&F->lock);
}

bool pinguin_family_in_place(const struct pinguin_thread *t) {
    struct pinguin_family *F = __atomic_load_n(&t->proc->family, __ATOMIC_ACQUIRE);
    return !F || __atomic_load_n(&F->live, __ATOMIC_ACQUIRE) == t->proc->family_slot;
}

bool pinguin_family_held(const struct pinguin_thread *t) {
    struct pinguin_family *F = __atomic_load_n(&t->proc->family, __ATOMIC_ACQUIRE);
    return !F || t->family_held == F;
}

void pinguin_family_yield_point(struct pinguin_thread *t) {
    struct pinguin_family *F = __atomic_load_n(&t->proc->family, __ATOMIC_ACQUIRE);
    if (!F || t->family_held != F || !__atomic_load_n(&F->yield_asked, __ATOMIC_ACQUIRE)) return;
    pinguin_family_release(t);
    pinguin_family_hold(t);
}

bool pinguin_family_covers(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return false;
    bool found = false;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->nr && !found; i++) {
        struct region *g = &F->r[i];
        if (g->start < end && start < g->start + g->len && (g->pool ? g->has[s] : has(g, s))) {
            found = true;
            g->mixed[s] = true;  // what follows replaces part of p's view
        }
    }
    pthread_mutex_unlock(&F->lock);
    return found;
}

// The range may run past what p unmaps to whole host pages (16 KiB pages hold 4 KiB guest ranges, and a process's
// last host page around its program holds a library's read-only data next to its own writable data): only what is p's
// goes. Other members' memory stays as it is: one mapping others still use, a region p has no view of or another's view
// is in place in, what another placed since it joined. p's view in place gives way to a placeholder of its exact range;
// the rest, p's own, goes as whole host pages, as outside a family.
int pinguin_family_unmap(struct pinguin_proc *p, uint64_t start, uint64_t len) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return -1;
    uint64_t end = start + len, page = pinguin_mm_page();
    struct span *kept = NULL;  // what is not p's alone, and p's views (placeholders, not freed)
    size_t nkept = 0, cap = 0;
    bool theirs = false, ok = true;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->ncommon && ok; i++) {
        uint64_t a = F->common[i].start, b = F->common[i].end;
        uint32_t members = F->common[i].members;
        if (b <= start || end <= a || !members) continue;
        if (members & ~(1u << s)) {
            theirs = true;
            ok = add_span(&kept, &nkept, &cap, a, b, start, end);
        }
        if (start <= a && b <= end) F->common[i].members &= ~(1u << s);  // p no longer uses it
    }
    for (size_t i = 0; i < F->nplaces && ok; i++)
        if (F->places[i].slot != s && F->places[i].start < end && start < F->places[i].end) {
            theirs = true;
            ok = add_span(&kept, &nkept, &cap, F->places[i].start, F->places[i].end, start, end);
        }
    for (size_t i = 0; i < F->nr && ok; i++) {
        struct region *g = &F->r[i];
        uint64_t a = g->start, b = g->start + g->len;
        if (b <= start || end <= a) continue;
        ok = add_span(&kept, &nkept, &cap, a, b, start, end);
        bool mine = g->pool ? g->has[s] : has(g, s);
        if (!mine || g->in_place != s) {  // not p's, or p's view is aside and goes when p leaves
            theirs = true;
            if (mine) g->mixed[s] = true;
            continue;
        }
        g->mixed[s] = true;
        if (g->pool) continue;  // FEX's code memory goes through PINGUIN_SYS_JIT alone
        uint64_t from = a > start ? a : start, to = b < end ? b : end;
        mmap((void *)(uintptr_t)from, to - from, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
             0);
        add_hole(F, from, to, s);
    }
    if (ok) {
        // What is left is p's own: whole host pages of it go.
        qsort(kept, nkept, sizeof(*kept), by_start);
        uint64_t at = start;
        for (size_t i = 0; i <= nkept; i++) {
            uint64_t next = i < nkept ? kept[i].start : end;
            uint64_t from = (at + page - 1) & ~(page - 1), to = next & ~(page - 1);
            if (from < to) pinguin_mm_release_host(p, from, to - from);
            if (i < nkept && kept[i].end > at) at = kept[i].end;
        }
    } else {
        theirs = true;  // out of memory for the list: nothing more is touched
    }
    pthread_mutex_unlock(&F->lock);
    free(kept);
    return theirs ? 0 : 1;
}

bool pinguin_family_pool_drop(struct pinguin_proc *p, uint64_t start, uint64_t end, struct pinguin_proc **heir) {
    *heir = NULL;
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return false;
    bool had = false;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->nr; i++) {
        struct region *g = &F->r[i];
        if (!g->pool || !g->has[s] || g->start >= end || start >= g->start + g->len) continue;
        had = true;
        drop_pool_bytes(g, s);
        int k = pool_heir(F, g, s);
        if (k >= 0 && !*heir) *heir = F->member[k];
    }
    forget_empty_pools(F);
    pthread_mutex_unlock(&F->lock);
    return had;
}

bool pinguin_family_place(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return false;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    uint64_t at = start;
    for (bool found = true; at < end && found;) {
        found = false;
        for (size_t i = 0; i < F->nr && !found; i++) {
            struct region *g = &F->r[i];
            if (g->pool || !has(g, s) || g->in_place != s || at < g->start || at >= g->start + g->len) continue;
            g->mixed[s] = true;
            at = g->start + g->len;
            found = true;
        }
    }
    if (at >= end) fill_holes(F, start, end, s);  // p maps there now
    pthread_mutex_unlock(&F->lock);
    return at >= end;
}

bool pinguin_family_has_view(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return false;
    bool found = false;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->nr && !found; i++)
        found = !F->r[i].pool && has(&F->r[i], s) && F->r[i].start < end && start < F->r[i].start + F->r[i].len;
    pthread_mutex_unlock(&F->lock);
    return found;
}

// [a, b), one mapping for the members in `members` until now, becomes a region: p (slot s) keeps the mapping in place,
// every other member gets a copy-on-write duplicate of it. false, changing nothing, where the host makes none (Linux).
static bool open_by_duplicates(struct pinguin_family *F, struct pinguin_proc *p, int s, uint64_t a, uint64_t b,
                               uint32_t members, int hp) {
    uint64_t first = pinguin_host_copy_pages(a, b - a);
    if (!first) return false;
    struct region *g = add_region(F);
    void *hold = g ? mmap(NULL, b - a, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) : MAP_FAILED;
    if (hold == MAP_FAILED) fatal(F, "giving a member a view", a);
    g->start = a;
    g->len = b - a;
    g->prot = hp;
    g->in_place = s;
    check_bounds(F, g, "a view of shared memory made writable");
    bool used = false;
    for (int k = 0; k < MAX_MEMBERS; k++) {
        if (!(members >> k & 1) || !F->member[k]) continue;
        uint64_t at = (uint64_t)(uintptr_t)hold;
        if (k != s) at = used ? pinguin_host_copy_pages(a, b - a) : first;
        if (!at) fatal(F, "giving a member a view", a);
        used |= k != s;
        g->v[k] = (struct view){at, OWN_VIEW, 0};
        g->mixed[k] = true;
    }
    if (!used) munmap((void *)(uintptr_t)first, b - a);
    views_for_placed(F, g);
    reprotect(p, a, b);
    return true;
}

void pinguin_family_open(struct pinguin_proc *p, uint64_t start, uint64_t end, bool anonymous, int old_prot) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    for (size_t i = 0; i < F->ncommon; i++) {
        uint64_t a = F->common[i].start > start ? F->common[i].start : start;
        uint64_t b = F->common[i].end < end ? F->common[i].end : end;
        uint32_t members = F->common[i].members;
        if (a >= b || !(members >> s & 1)) continue;
        if (debug_log())
            pinguin_log(p, "family: pid %d makes shared 0x%llx-0x%llx writable: a view per member", p->pid,
                        (unsigned long long)a, (unsigned long long)b);
        // Copy-on-write duplicates for the others where the host makes them (Darwin): p keeps the mapping in place.
        if (open_by_duplicates(F, p, s, a, b, members, host_prot(old_prot))) {
            if (!cut_common(F, a, b)) fatal(F, "splitting what members share", a);
            i = (size_t)-1;
            continue;
        }
        // One host mapping for all until now: every member that has it gets a view of what it holds. Its pages may
        // be inaccessible (a heap's reservation): readable for the copy, which no other member can watch (p holds the
        // memory).
        int hp = host_prot(old_prot), file = growing_file(F);
        uint64_t off = file >= 0 ? file_end(F, file) : 0, copied = 0;
        struct region *g = file >= 0 ? add_region(F) : NULL;
        mprotect((void *)(uintptr_t)a, b - a, PROT_READ);
        bool ok = g && put_range(F->files[file], off, a, b, anonymous, &copied);
        reprotect(p, a, b);
        if (!ok) {
            if (g) F->nr--;
            pinguin_log(p, "family: pid %d cannot give 0x%llx-0x%llx a view per process (%d)", p->pid,
                        (unsigned long long)a, (unsigned long long)b, errno);
            continue;
        }
        g->start = a;
        g->len = b - a;
        check_bounds(F, g, "a view of shared memory made writable");
        g->prot = hp;
        g->in_place = s;
        for (int k = 0; k < MAX_MEMBERS && ok; k++) {
            if (!(members >> k & 1) || !F->member[k]) continue;
            void *at = k == s ? mmap(NULL, b - a, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)
                              : map_view(F, file, off, b - a, hp, 0);
            if (!at || at == MAP_FAILED) fatal(F, "giving a member a view", a);
            g->v[k] = (struct view){(uint64_t)(uintptr_t)at, file, off};
        }
        pinguin_watch_forget_range(a, b);
        if (!map_view(F, file, off, b - a, hp, a)) fatal(F, "putting a view in place", a);
        views_for_placed(F, g);
        // [start, end) runs to whole host pages: the entry may be another mapping than the one p opens, in the same
        // host page (a program's read-only GOT beside a reservation p makes writable). Each keeps its protection.
        reprotect(p, a, b);
        F->copied += copied;
        if (!cut_common(F, a, b)) fatal(F, "splitting what members share", a);
        i = (size_t)-1;  // the entries moved: from the start again
    }
    pthread_mutex_unlock(&F->lock);
}

static void add_place(struct pinguin_family *F, uint64_t start, uint64_t end, int s) {
    if (F->nplaces == F->places_cap) {
        size_t cap = F->places_cap ? F->places_cap * 2 : 64;
        void *grown = realloc(F->places, cap * sizeof(*F->places));
        if (!grown) return;
        F->places = grown;
        F->places_cap = cap;
    }
    F->places[F->nplaces].start = start;
    F->places[F->nplaces].end = end;
    F->places[F->nplaces++].slot = s;
}

// Takes [start, end) out of member s's places, or of every member's when s < 0 (caller holds F->lock).
static void cut_places(struct pinguin_family *F, uint64_t start, uint64_t end, int s) {
    for (size_t i = 0; i < F->nplaces; i++) {
        if ((s >= 0 && F->places[i].slot != s) || F->places[i].end <= start || end <= F->places[i].start) continue;
        uint64_t a = F->places[i].start, b = F->places[i].end;
        int slot = F->places[i].slot;
        F->places[i--] = F->places[--F->nplaces];
        if (a < start) add_place(F, a, start, slot);
        if (end < b) add_place(F, end, b, slot);
    }
}

// Whether member k placed memory in [a, b) since it joined (outside its views).
static bool has_place(const struct pinguin_family *F, int k, uint64_t a, uint64_t b) {
    for (size_t i = 0; i < F->nplaces; i++)
        if (F->places[i].slot == k && F->places[i].start < b && a < F->places[i].end) return true;
    return false;
}

// What [a, a + len), whole host pages in place, holds now, as memory of its own aside: the host's copy-on-write
// duplicate where it makes one (Darwin), else anonymous memory given the pages that hold something. The range may be
// unreadable in parts (a reservation): it is left readable, and the caller gives the member in place its protection
// back (reprotect), as pinguin_family_open does.
static uint64_t own_copy(uint64_t a, uint64_t len) {
    uint64_t dup = pinguin_host_copy_pages(a, len);
    if (dup) return dup;
    char *at = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (at == MAP_FAILED) return 0;
    mprotect((void *)(uintptr_t)a, len, PROT_READ);
    uint64_t page = pinguin_mm_page();
    enum { CHUNK = 256 };
    unsigned char present[CHUNK];
    for (uint64_t off = 0; off < len; off += CHUNK * page) {
        uint64_t n = (len - off) / page < CHUNK ? (len - off) / page : CHUNK;
        if (pinguin_mm_presence((const void *)(uintptr_t)(a + off), n * page, present)) memset(present, 1, n);
        for (uint64_t k = 0; k < n; k++)
            if (present[k]) memcpy(at + off + k * page, (const void *)(uintptr_t)(a + off + k * page), page);
    }
    return (uint64_t)(uintptr_t)at;
}

// Members without a view of g that placed memory in its range get a copy of what is in place, which holds their bytes
// too: FEX packs a 32-bit program's mappings 4 KiB apart, so the members' fixed mappings share 16 KiB host pages, and a
// region made there for two of them took a third's bytes into one of their views. Caller holds F->lock; where this
// returns true, it gives the member in place its protection back (reprotect).
static bool views_for_placed(struct pinguin_family *F, struct region *g) {
    bool copied = false;
    for (int k = 0; k < MAX_MEMBERS; k++) {
        if (!F->member[k] || has(g, k) || !has_place(F, k, g->start, g->start + g->len)) continue;
        uint64_t dup = own_copy(g->start, g->len);
        if (!dup) fatal(F, "giving a member a copy of the host pages it shares", g->start);
        g->v[k] = (struct view){dup, OWN_VIEW, 0};
        g->mixed[k] = true;
        cut_places(F, g->start, g->start + g->len, k);
        copied = true;
    }
    return copied;
}

// [a, b) becomes a region whose views are memory of each member's own. Member s, about to map over part of it, keeps
// what is there in place; member q, and any other member that placed memory there, gets a copy. These host pages may
// hold bytes of s's own beside q's (FEX packs 32-bit mappings 4 KiB apart): moving all of them into q's view lost
// those of s and of a third member. Caller holds F->lock; s's threads hold the memory.
static void own_region(struct pinguin_family *F, struct pinguin_proc *p, uint64_t a, uint64_t b, int s, int q) {
    uint64_t len = b - a;
    struct region *g = add_region(F);
    void *hold = g ? mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) : MAP_FAILED;
    uint64_t theirs = hold != MAP_FAILED ? own_copy(a, len) : 0;
    if (!theirs) fatal(F, "giving two members their own memory", a);
    g->start = a;
    g->len = len;
    check_bounds(F, g, "memory a member keeps its own");
    g->prot = PROT_READ | PROT_WRITE;
    g->v[q] = (struct view){theirs, OWN_VIEW, 0};
    g->v[s] = (struct view){(uint64_t)(uintptr_t)hold, OWN_VIEW, 0};
    g->mixed[q] = g->mixed[s] = true;
    g->in_place = s;
    views_for_placed(F, g);
    cut_places(F, a, b, s);  // in its view now
    reprotect(p, a, b);
}

struct own_arg { struct pinguin_proc *p; int s, q; };
static bool own_part(struct pinguin_family *F, uint64_t start, uint64_t end, void *arg) {
    const struct own_arg *o = arg;
    own_region(F, o->p, start, end, o->s, o->q);
    return true;
}

void pinguin_family_claim(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    // p maps there now: what it unmapped there before is no longer a hole. Left as one, the family's end gave the host
    // pages back under p's new mapping (dissolve), and a 32-bit program's memory there read as zeros.
    fill_holes(F, start, end, s);
    // What another member placed there since it joined: each keeps its own.
    for (size_t i = 0; i < F->nplaces; i++) {
        int q = F->places[i].slot;
        uint64_t a = F->places[i].start > start ? F->places[i].start : start;
        uint64_t b = F->places[i].end < end ? F->places[i].end : end;
        if (q == s || a >= b || !F->member[q]) continue;
        if (debug_log())
            pinguin_log(p, "family: pid %d maps over 0x%llx-0x%llx that pid %d placed", p->pid, (unsigned long long)a,
                        (unsigned long long)b, F->member[q]->pid);
        struct own_arg o = {p, s, q};
        uncovered(F, a, b, own_part, &o);  // a region's pages are moved as the region's
        cut_places(F, a, b, q);
        i = (size_t)-1;  // the entries moved: from the start again
    }
    // A region p has no view of: p gets one of its own, and the member whose view is in place moves it aside.
    for (size_t i = 0; i < F->nr; i++) {
        struct region *g = &F->r[i];
        if (g->pool || has(g, s) || g->start >= end || start >= g->start + g->len) continue;
        if (debug_log())
            pinguin_log(p, "family: pid %d maps over region 0x%llx-0x%llx it has no view of", p->pid,
                        (unsigned long long)g->start, (unsigned long long)(g->start + g->len));
        void *hold = mmap(NULL, g->len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (hold == MAP_FAILED) fatal(F, "giving a member its own view", g->start);
        // What p placed there before the region was made is in place as well: p keeps a copy of it.
        uint64_t mine = has_place(F, s, g->start, g->start + g->len) ? own_copy(g->start, g->len) : 0;
        pinguin_watch_forget_range(g->start, g->start + g->len);
        if (g->in_place >= 0 && !move_range(g->start, g->v[g->in_place].at, g->len)) fatal(F, "moving a view out", g->start);
        if (mine) {
            if (!move_range(mine, g->start, g->len)) fatal(F, "putting a member's memory in place", g->start);
            munmap((void *)(uintptr_t)mine, g->len);
            cut_places(F, g->start, g->start + g->len, s);
            reprotect(p, g->start, g->start + g->len);
        }
        g->v[s] = (struct view){(uint64_t)(uintptr_t)hold, OWN_VIEW, 0};
        g->mixed[s] = true;
        g->in_place = s;
    }
    pthread_mutex_unlock(&F->lock);
}

void pinguin_family_placed(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return;
    pthread_mutex_lock(&F->lock);
    int s = p->family_slot;
    bool inside = false;  // in a view of p's: p's already
    for (size_t i = 0; i < F->nr && !inside; i++)
        inside = !F->r[i].pool && has(&F->r[i], s) && F->r[i].start <= start && end <= F->r[i].start + F->r[i].len;
    if (!inside) {
        cut_places(F, start, end, s);
        add_place(F, start, end, s);
    }
    pthread_mutex_unlock(&F->lock);
}

void pinguin_family_unplaced(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return;
    pthread_mutex_lock(&F->lock);
    cut_places(F, start, end, p->family_slot);
    pthread_mutex_unlock(&F->lock);
}

uint64_t pinguin_family_address_in(struct pinguin_proc *c, uint64_t addr) {
    struct pinguin_family *F = __atomic_load_n(&c->family, __ATOMIC_ACQUIRE);
    if (!F) return addr;
    uint64_t at = addr;
    pthread_mutex_lock(&F->lock);
    int s = c->family_slot;
    for (size_t i = 0; i < F->nr; i++) {
        const struct region *g = &F->r[i];
        if (addr - g->start >= g->len || g->in_place == s) continue;
        if (g->pool) at = g->bytes[s] ? (uint64_t)(uintptr_t)g->bytes[s] + (addr - g->start) : addr;
        else if (has(g, s)) at = g->v[s].at + (addr - g->start);
        break;
    }
    pthread_mutex_unlock(&F->lock);
    return at;
}

bool pinguin_family_load_u32(struct pinguin_proc *p, uint64_t addr, uint32_t *value) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) {
        *value = __atomic_load_n((const uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST);
        return true;
    }
    pthread_mutex_lock(&F->lock);  // no switch moves the word meanwhile
    int s = p->family_slot;
    uint64_t at = addr;
    bool ok = !F->dead;
    for (size_t i = 0; ok && i < F->nholes; i++)  // what p unmapped holds no word of its
        if (F->holes[i].slot == s && F->holes[i].start <= addr && addr < F->holes[i].end) ok = false;
    for (size_t i = 0; ok && i < F->nr; i++) {
        const struct region *g = &F->r[i];
        if (addr - g->start >= g->len || g->in_place == s) continue;
        if (g->pool) ok = false;  // not a futex's
        else if (has(g, s)) at = g->v[s].at + (addr - g->start);
        else ok = false;
        break;
    }
    if (ok) *value = __atomic_load_n((const uint32_t *)(uintptr_t)at, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&F->lock);
    return ok;
}

int pinguin_family_copy(struct pinguin_proc *p, uint64_t addr, void *buf, uint64_t len, unsigned flags) {
    struct pinguin_family *F = __atomic_load_n(&p->family, __ATOMIC_ACQUIRE);
    if (!F) return -2;
    if (flags & PINGUIN_FAMILY_WAIT) pthread_mutex_lock(&F->lock);  // no switch moves the memory meanwhile
    else if (pthread_mutex_trylock(&F->lock)) return -1;
    bool write = flags & PINGUIN_FAMILY_WRITE, ok = !F->dead && __atomic_load_n(&p->family, __ATOMIC_ACQUIRE) == F;
    int s = p->family_slot;
    uint64_t end = addr + len, page = pinguin_host_page_size();
    for (uint64_t a = addr; ok && a < end;) {
        // [a, to): within one region, or between regions; p has it at from.
        uint64_t to = end, from = a;
        const struct region *g = NULL;
        for (size_t i = 0; i < F->nr && !g; i++) {
            const struct region *r = &F->r[i];
            if (a - r->start < r->len) g = r;
            else if (r->start > a && r->start < to) to = r->start;
        }
        if (g && g->start + g->len < to) to = g->start + g->len;
        if (g && g->in_place != s) {
            if (g->pool) {
                ok = !write && g->has[s] && g->bytes[s];
                from = (uint64_t)(uintptr_t)g->bytes[s] + (a - g->start);
            } else if (has(g, s)) {
                from = g->v[s].at + (a - g->start);
            } else {
                ok = false;
            }
        }
        for (size_t i = 0; ok && i < F->nholes; i++)  // what p unmapped holds nothing of its
            if (F->holes[i].slot == s && F->holes[i].start < to && a < F->holes[i].end) ok = false;
        for (uint64_t pg = from & ~(page - 1); ok && (flags & PINGUIN_FAMILY_CHECK) && pg < from + (to - a); pg += page) {
            int prot = pinguin_host_page_protection(pg);
            ok = prot >= 0 && (prot & (write ? PROT_WRITE : PROT_READ));
        }
        if (ok && write) memcpy((void *)(uintptr_t)from, (const char *)buf + (a - addr), (size_t)(to - a));
        else if (ok) memcpy((char *)buf + (a - addr), (const void *)(uintptr_t)from, (size_t)(to - a));
        a = to;
    }
    pthread_mutex_unlock(&F->lock);
    return ok ? 1 : 0;
}

// ---- the probe ----

struct probe {
    struct pinguin_proc *p;
    uint64_t page;
    bool host_copies;  // the host makes copy-on-write copies (Darwin); else a file and private views, as the family
    bool ok;
    char failed[160];
};

static void probe_say(struct probe *pr, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void probe_say(struct probe *pr, const char *fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    pinguin_log(pr->p, "family probe: %s", line);
}

static bool probe_fail(struct probe *pr, const char *test, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool probe_fail(struct probe *pr, const char *test, const char *fmt, ...) {
    char why[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(why, sizeof(why), fmt, args);
    va_end(args);
    if (pr->ok) snprintf(pr->failed, sizeof(pr->failed), "%s: %s", test, why);
    pr->ok = false;
    probe_say(pr, "%s: FAILED, %s", test, why);
    return false;
}

// Whether the probe may touch the host page at `at` with `need` (PROT_READ, PROT_WRITE), as the host protects it. On
// Darwin a protection the host cannot tell fails the probe, which then touches nothing there; on Linux, where it reads
// /proc/self/maps (qemu's records on the PC), an unknown one is taken as allowed.
static bool probe_may(uint64_t at, int need) {
    int prot = pinguin_host_page_protection(at);
#ifdef __linux__
    if (prot < 0) return true;
#endif
    return prot >= 0 && (prot & need) == need;
}

static bool probe_denied(struct probe *pr, const char *test, uint64_t at, const char *what) {
    return probe_fail(pr, test, "cannot %s 0x%llx (host protection %d): not touched", what, (unsigned long long)at,
                      pinguin_host_page_protection(at));
}

// Marks pages [from, to) of an area with tag: three words a page (start, middle, end) naming the page and the tag.
// false, writing nothing more, at the first page the host does not let it write.
static bool probe_fill(struct probe *pr, const char *test, uint64_t at, int from, int to, uint32_t tag) {
    for (int i = from; i < to; i++) {
        uint64_t pg = at + (uint64_t)i * pr->page, v = (uint64_t)tag << 32 | (uint32_t)i;
        if (!probe_may(pg, PROT_WRITE)) return probe_denied(pr, test, pg, "write");
        uint64_t *w = (uint64_t *)(uintptr_t)pg;
        w[0] = v;
        w[pr->page / 16] = v;
        w[pr->page / 8 - 1] = v;
    }
    return true;
}

enum { PROBE_DENIED = -2 };

// The first page of [from, to) not holding tag, -1 if all do; PROBE_DENIED (the failure said) at the first page the
// host does not let it read.
static int probe_check(struct probe *pr, const char *test, uint64_t at, int from, int to, uint32_t tag) {
    for (int i = from; i < to; i++) {
        uint64_t pg = at + (uint64_t)i * pr->page, v = (uint64_t)tag << 32 | (uint32_t)i;
        if (!probe_may(pg, PROT_READ)) {
            probe_denied(pr, test, pg, "read");
            return PROBE_DENIED;
        }
        const uint64_t *w = (const uint64_t *)(uintptr_t)pg;
        if (w[0] != v || w[pr->page / 16] != v || w[pr->page / 8 - 1] != v) return i;
    }
    return -1;
}

static uint64_t probe_map(uint64_t len, int prot, int flags, int fd) {
    void *at = mmap(NULL, len, prot, flags, fd, 0);
    return at == MAP_FAILED ? 0 : (uint64_t)(uintptr_t)at;
}

// A file of len bytes for memory, removed from its folder: where the layer keeps guest memory (core/filemem.c).
static int probe_file(uint64_t len) {
    const char *dir = getenv("PINGUIN_NATIVE_FILE_MEMORY_DIR");
    if (!dir || !*dir) dir = getenv("TMPDIR");
#ifdef __APPLE__
    static char temporary[512];
    if ((!dir || !*dir) && confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof(temporary)) > 0) dir = temporary;
#endif
    if (!dir || !*dir) dir = "/tmp";
    char path[1024];
    snprintf(path, sizeof(path), "%s%sPinguin-probe-XXXXXX", dir, dir[strlen(dir) - 1] == '/' ? "" : "/");
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (ftruncate(fd, (off_t)len)) {
        close(fd);
        return -1;
    }
    return fd;
}

// A copy of [at, at + len) the way a fork gives one to a family member: the host's copy-on-write copy where it makes
// them; else (Linux) a file holding the bytes, mapped privately for the copy and in place of the original.
static uint64_t probe_copy(struct probe *pr, uint64_t at, uint64_t len, int prot, int *file) {
    *file = -1;
    if (pr->host_copies) return pinguin_host_copy_pages(at, len);
    int fd = memfd();
    uint64_t copied = 0;
    if (fd < 0 || !put_range(fd, 0, at, at + len, false, &copied)) {
        if (fd >= 0) close(fd);
        return 0;
    }
    void *copy = mmap(NULL, len, prot, MAP_PRIVATE, fd, 0);
    if (copy == MAP_FAILED || mmap((void *)(uintptr_t)at, len, prot, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED) {
        if (copy != MAP_FAILED) munmap(copy, len);
        close(fd);
        return 0;
    }
    *file = fd;
    return (uint64_t)(uintptr_t)copy;
}

enum { PROBE_PAGES = 32 };

// Writes on either side after a copy stay on that side, before and after both have written; the rest stays as it was.
// Fails the test unless pages [from, to) of the area at `at` hold tag.
static bool probe_holds(struct probe *pr, const char *test, uint64_t at, int from, int to, uint32_t tag,
                        const char *what) {
    int bad = probe_check(pr, test, at, from, to, tag);
    return bad == -1 || (bad != PROBE_DENIED && probe_fail(pr, test, "%s (page %d)", what, bad));
}

static bool probe_apart(struct probe *pr, const char *test, uint64_t a, uint64_t b, uint32_t base) {
    if (!probe_holds(pr, test, b, 0, PROBE_PAGES, base, "the copy differs")) return false;
    if (!probe_fill(pr, test, b, 0, 8, base + 1) ||   // the copy writes
        !probe_fill(pr, test, a, 8, 16, base + 2))    // the original writes
        return false;
    if (!probe_holds(pr, test, a, 0, 8, base, "the copy's write reached the original") ||
        !probe_holds(pr, test, b, 8, 16, base, "the original's write reached the copy") ||
        !probe_holds(pr, test, a, 8, 16, base + 2, "the original lost its write") ||
        !probe_holds(pr, test, b, 0, 8, base + 1, "the copy lost its write"))
        return false;
    if (!probe_fill(pr, test, a, 0, 8, base + 3) ||   // over pages the copy wrote
        !probe_fill(pr, test, b, 16, 24, base + 4))   // pages nobody wrote yet
        return false;
    return probe_holds(pr, test, b, 0, 8, base + 1, "a later write reached the copy") &&
           probe_holds(pr, test, a, 16, 24, base, "a later write reached the original") &&
           probe_holds(pr, test, a, 24, PROBE_PAGES, base, "pages nobody wrote changed in the original") &&
           probe_holds(pr, test, b, 24, PROBE_PAGES, base, "pages nobody wrote changed in the copy");
}

static void probe_copies(struct probe *pr) {
    uint64_t len = PROBE_PAGES * pr->page;
    int file = -1, fd = -1;
    // Anonymous memory.
    uint64_t a = probe_map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1), b = 0;
    if (a && probe_fill(pr, "anonymous copies", a, 0, PROBE_PAGES, 10))
        b = probe_copy(pr, a, len, PROT_READ | PROT_WRITE, &file);
    if (!a || !b) probe_fail(pr, "anonymous copies", "no copy (%d)", errno);
    else if (probe_apart(pr, "anonymous copies", a, b, 10))
        probe_say(pr, "anonymous copies: ok, writes stay apart both ways (%d pages)", PROBE_PAGES);
    if (b) munmap((void *)(uintptr_t)b, len);
    if (a) munmap((void *)(uintptr_t)a, len);
    if (file >= 0) close(file);
    // Shared file memory: how the layer keeps a guest's anonymous memory (core/filemem.c).
    fd = probe_file(len);
    a = fd >= 0 ? probe_map(len, PROT_READ | PROT_WRITE, MAP_SHARED, fd) : 0;
    b = 0;
    if (a && probe_fill(pr, "copies of shared file memory", a, 0, PROBE_PAGES, 20))
        b = probe_copy(pr, a, len, PROT_READ | PROT_WRITE, &file);
    if (!a || !b) {
        probe_fail(pr, "copies of shared file memory", "no copy (%d)", errno);
    } else if (probe_apart(pr, "copies of shared file memory", a, b, 20)) {
        // What the copy wrote never reaches the file; where the original is still the shared mapping, its writes do.
        uint64_t word = 0;
        bool ok = true;
        if (pread(fd, &word, sizeof(word), 0) != sizeof(word) || word == ((uint64_t)21 << 32))
            ok = probe_fail(pr, "copies of shared file memory", "the copy's write reached the file");
        if (ok && pr->host_copies && (pread(fd, &word, sizeof(word), (off_t)(8 * pr->page)) != sizeof(word) ||
                                      word != ((uint64_t)22 << 32 | 8)))
            ok = probe_fail(pr, "copies of shared file memory", "the original's write did not reach the file");
        if (ok)
            probe_say(pr, "copies of shared file memory: ok, writes stay apart both ways, the copy's never reach the "
                      "file%s", pr->host_copies ? ", the original's do" : "");
    }
    if (b) munmap((void *)(uintptr_t)b, len);
    if (a) munmap((void *)(uintptr_t)a, len);
    if (file >= 0) close(file);
    if (fd >= 0) close(fd);
    // Private file memory, partly written before the copy: a program's data.
    fd = probe_file(len);
    a = 0;
    b = 0;
    if (fd >= 0) {
        uint64_t buf = probe_map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        if (buf) {
            uint64_t copied = 0;
            if (probe_fill(pr, "copies of private file memory", buf, 0, PROBE_PAGES, 30) &&
                write_all(fd, 0, buf, buf + len, &copied))
                a = probe_map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd);
            munmap((void *)(uintptr_t)buf, len);
        }
    }
    // Written before the copy: the same bytes, now private.
    if (a && probe_fill(pr, "copies of private file memory", a, PROBE_PAGES - 4, PROBE_PAGES, 30))
        b = probe_copy(pr, a, len, PROT_READ | PROT_WRITE, &file);
    if (!a || !b) probe_fail(pr, "copies of private file memory", "no copy (%d)", errno);
    else if (probe_apart(pr, "copies of private file memory", a, b, 30))
        probe_say(pr, "copies of private file memory: ok, writes stay apart both ways");
    if (b) munmap((void *)(uintptr_t)b, len);
    if (a) munmap((void *)(uintptr_t)a, len);
    if (file >= 0) close(file);
    if (fd >= 0) close(fd);
}

// None of what a member wrote stays where its view was moved from: the source is reserved (Darwin), or shows what was
// there before (Linux: nothing, or the file a private view maps). Only pages the host says are readable are read; on
// Darwin a page whose protection it cannot tell fails the probe unread.
static bool probe_vacated(struct probe *pr, const char *test, uint64_t at, const uint32_t *tags) {
    for (int i = 0; i < PROBE_PAGES; i++) {
        uint64_t pg = at + (uint64_t)i * pr->page;
        int prot = pinguin_host_page_protection(pg);
#ifndef __linux__
        if (prot < 0) return probe_fail(pr, test, "the host cannot tell the protection of a moved-from page: not read");
#endif
        if ((prot >= 0 && !(prot & PROT_READ)) || tags[i] < 50) continue;
        const uint64_t *w = (const uint64_t *)(uintptr_t)pg;
        if (w[0] == ((uint64_t)tags[i] << 32 | (uint32_t)i))
            return probe_fail(pr, test, "a member's writes stayed where its view was (page %d)", i);
    }
    return true;
}

// Two members' views of one range switched as a family does it: in and out of place, each writing between switches.
static void probe_moves(struct probe *pr) {
    const char *test = "moves";
    enum { SWITCHES = 20 };
    uint64_t len = PROBE_PAGES * pr->page;
    int file = -1;
    uint64_t place = probe_map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1), other = 0, aside = 0;
    if (place && probe_fill(pr, test, place, 0, PROBE_PAGES, 40)) {
        other = probe_copy(pr, place, len, PROT_READ | PROT_WRITE, &file);  // the second member's view, aside
        aside = probe_map(len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1);  // where the first's goes when out
    }
    if (!place || !other || !aside) {
        probe_fail(pr, test, "no views (%d)", errno);
    } else if (probe_fill(pr, test, other, 0, PROBE_PAGES, 41)) {
        uint32_t tag[2][PROBE_PAGES];  // what each member's view holds, page by page
        for (int i = 0; i < PROBE_PAGES; i++) tag[0][i] = 40, tag[1][i] = 41;
        int live = 0;
        bool ok = true;
        for (int k = 0; k < SWITCHES && ok; k++) {
            // Out: the member in place to its slot; in: the other from its slot.
            uint64_t out = live ? other : aside, in = live ? aside : other;
            if (!pinguin_host_move_pages(place, out, len) || !pinguin_host_move_pages(in, place, len)) {
                ok = probe_fail(pr, test, "switch %d: the host refused a move (%d)", k, errno);
                break;
            }
            if (mprotect((void *)(uintptr_t)place, len, PROT_READ | PROT_WRITE)) {
                ok = probe_fail(pr, test, "switch %d: the host refused the protection (%d)", k, errno);
                break;
            }
            live = !live;
            ok = probe_vacated(pr, test, in, tag[live]);
            for (int i = 0; ok && i < PROBE_PAGES; i++) {
                int here = probe_check(pr, test, place, i, i + 1, tag[live][i]);
                int there = here == -1 ? probe_check(pr, test, out, i, i + 1, tag[!live][i]) : -1;
                if (here == PROBE_DENIED || there == PROBE_DENIED)
                    ok = false;
                else if (here >= 0)
                    ok = probe_fail(pr, test, "switch %d: page %d of the member in place is not its own", k, i);
                else if (there >= 0)
                    ok = probe_fail(pr, test, "switch %d: page %d of the member aside is not its own", k, i);
            }
            // The member in place writes, and the other's view aside.
            int w = k % PROBE_PAGES, v = (w + 5) % PROBE_PAGES;
            ok = ok && probe_fill(pr, test, place, w, w + 1, 50 + (uint32_t)k) &&
                 probe_fill(pr, test, out, v, v + 1, 80 + (uint32_t)k);
            tag[live][w] = 50 + (uint32_t)k;
            tag[!live][v] = 80 + (uint32_t)k;
        }
        if (ok)
            probe_say(pr, "moves: ok, %d switches of two members' views, each kept its own writes; a moved-from range "
                      "holds nothing", SWITCHES);
    }
    if (place) munmap((void *)(uintptr_t)place, len);
    if (other) munmap((void *)(uintptr_t)other, len);
    if (aside) munmap((void *)(uintptr_t)aside, len);
    if (file >= 0) close(file);
}

// What a copy costs the process, and that unmapping gives it back. The host counts the whole process, whose other
// threads allocate meanwhile (the app starting, its UI): a copy kept after unmapping would leave at least the 4 MiB the
// copy wrote, so up to half of that is taken for their allocations, and a try over it is made once more before the
// check fails. A leftover of 1056 KiB once failed it on an iPhone, which kept the family off for the whole run.
// PINGUIN_NATIVE_FAMILY_PROBE_NOISE=<KiB> writes that much memory of the process's own during the first try, as such a
// thread would (tests/test_native_family.py).
enum { RELEASE_SETUP_FAILED = -1, RELEASE_UNKNOWN = 0, RELEASE_MEASURED = 1 };

static int release_try(struct probe *pr, uint64_t len, bool noisy, long long *grew, long long *left) {
    const char *test = "release";
    uint64_t half = len / 2;
    const char *noise_env = noisy ? getenv("PINGUIN_NATIVE_FAMILY_PROBE_NOISE") : NULL;
    uint64_t noise_len = noise_env ? strtoull(noise_env, NULL, 10) << 10 : 0, noise = 0;
    uint64_t before = pinguin_host_footprint();
    int file = -1, result = RELEASE_SETUP_FAILED;
    uint64_t a = probe_map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1), b = 0;
    if (a) {
        memset((void *)(uintptr_t)a, 0x5a, len);
        b = probe_copy(pr, a, len, PROT_READ | PROT_WRITE, &file);
    }
    if (!a || !b) {
        probe_fail(pr, test, "no copy (%d)", errno);
    } else if (!probe_may(b, PROT_WRITE) || !probe_may(b + half - pr->page, PROT_WRITE)) {
        probe_denied(pr, test, b, "write");
    } else {
        memset((void *)(uintptr_t)b, 0xa5, half);  // the copy writes half of it
        if (noise_len && (noise = probe_map(noise_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1)))
            memset((void *)(uintptr_t)noise, 0x33, noise_len);
        uint64_t used = pinguin_host_footprint();
        munmap((void *)(uintptr_t)b, len);
        munmap((void *)(uintptr_t)a, len);
        if (file >= 0) close(file);
        a = b = 0;
        file = -1;
        uint64_t after = pinguin_host_footprint();
        result = before && used && after ? RELEASE_MEASURED : RELEASE_UNKNOWN;
        *grew = (long long)used - (long long)before;
        *left = (long long)after - (long long)before;
    }
    if (noise) munmap((void *)(uintptr_t)noise, noise_len);
    if (b) munmap((void *)(uintptr_t)b, len);
    if (a) munmap((void *)(uintptr_t)a, len);
    if (file >= 0) close(file);
    return result;
}

static void probe_release(struct probe *pr) {
    uint64_t len = 8u << 20;
    long long allowed = (long long)(len / 4);  // half of what the copy writes
    long long grew[2] = {0, 0}, left[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        int r = release_try(pr, len, k == 0, &grew[k], &left[k]);
        if (r == RELEASE_SETUP_FAILED) return;
        if (r == RELEASE_UNKNOWN) {
            probe_say(pr, "release: the host does not tell the process's memory");
            return;
        }
        if (left[k] > allowed) continue;
        if (k)
            probe_say(pr, "release: ok, %lld KiB counted for 8 MiB written and 4 MiB written in its copy, %lld KiB after "
                      "unmapping both (second try: the first left %lld KiB, more than the %lld KiB allowed for the "
                      "process's other memory)", grew[k] >> 10, left[k] >> 10, left[0] >> 10, allowed >> 10);
        else
            probe_say(pr, "release: ok, %lld KiB counted for 8 MiB written and 4 MiB written in its copy, %lld KiB after "
                      "unmapping both", grew[k] >> 10, left[k] >> 10);
        return;
    }
    probe_fail(pr, "release", "%lld and %lld KiB still counted after unmapping, in two tries (%lld and %lld KiB while in "
               "use; %lld KiB allowed for the process's other memory)", left[0] >> 10, left[1] >> 10, grew[0] >> 10,
               grew[1] >> 10, allowed >> 10);
}

// Copies and switches over regions laid out like a 32-bit game's family (window32 under FEX: about 120 regions, most of
// them a library's data, a few heaps and thread stacks).
static void probe_cost(struct probe *pr) {
    const char *test = "cost";
    enum { NREG = 120, SWITCHES = 10 };
    static uint64_t place[NREG], aside[NREG], other[NREG], len[NREG];
    static int files[NREG];
    uint64_t total = 0, written = 0;
    bool ok = true;
    for (int i = 0; i < NREG; i++) {
        uint64_t size = i < 100 ? 2 * pr->page : i < 112 ? (512u << 10) : (8u << 20);  // data, heaps, stacks
        len[i] = (size + pr->page - 1) & ~(pr->page - 1);
        files[i] = -1;
        place[i] = aside[i] = other[i] = 0;
    }
    for (int i = 0; i < NREG && ok; i++) {
        place[i] = probe_map(len[i], PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        aside[i] = probe_map(len[i], PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
        if (!place[i] || !aside[i]) { ok = probe_fail(pr, test, "no room for region %d (%d)", i, errno); break; }
        uint64_t touch = i < 112 ? len[i] : 2 * pr->page;  // a stack holds a few pages
        memset((void *)(uintptr_t)place[i], i + 1, touch);
        total += len[i];
        written += touch;
    }
    uint64_t began = now_ns();
    for (int i = 0; i < NREG && ok; i++)
        if (!(other[i] = probe_copy(pr, place[i], len[i], PROT_READ | PROT_WRITE, &files[i])))
            ok = probe_fail(pr, test, "no copy of region %d (%d)", i, errno);
    uint64_t copies = now_ns() - began, longest = 0, sum = 0;
    int live = 0;
    for (int k = 0; k < SWITCHES && ok; k++) {
        uint64_t t = now_ns();
        for (int i = 0; i < NREG && ok; i++) {
            uint64_t out = live ? other[i] : aside[i], in = live ? aside[i] : other[i];
            if (!pinguin_host_move_pages(place[i], out, len[i]) || !pinguin_host_move_pages(in, place[i], len[i]) ||
                mprotect((void *)(uintptr_t)place[i], len[i], PROT_READ | PROT_WRITE))
                ok = probe_fail(pr, test, "switch %d, region %d: the host refused (%d)", k, i, errno);
        }
        live = !live;
        t = now_ns() - t;
        sum += t;
        if (t > longest) longest = t;
    }
    if (ok && !probe_may(place[NREG - 1], PROT_READ))
        ok = probe_denied(pr, test, place[NREG - 1], "read");
    else if (ok && *(const unsigned char *)(uintptr_t)place[NREG - 1] != NREG)
        ok = probe_fail(pr, test, "a region lost its bytes after the switches");
    if (ok)
        probe_say(pr, "cost: %d regions, %llu MiB (%llu MiB written): copies in %.1f ms; a switch (%d moves, %d "
                  "protections) %.2f ms on average, %.2f ms at worst", NREG, (unsigned long long)(total >> 20),
                  (unsigned long long)(written >> 20), copies / 1e6, 2 * NREG, NREG, sum / 1e6 / SWITCHES,
                  longest / 1e6);
    for (int i = 0; i < NREG; i++) {
        if (place[i]) munmap((void *)(uintptr_t)place[i], len[i]);
        if (aside[i]) munmap((void *)(uintptr_t)aside[i], len[i]);
        if (other[i]) munmap((void *)(uintptr_t)other[i], len[i]);
        if (files[i] >= 0) close(files[i]);
    }
}

// FEX's code memory exchanged as a switch does it (pool_sync), in two chunks of the pool taken from FEX for the while
// (its first free one and its last, far into memory nothing touched yet): written where code is written, read back
// where it runs. Untested where no pool is set aside (pinguin-linux --family-probe; FEX allocating its own).
static void probe_code(struct probe *pr) {
    const char *test = "FEX code memory";
    uint64_t rx[2], rw[2], len = 0;
    if (!pinguin_jit_probe_take(rx, rw, &len)) {
        probe_say(pr, "FEX code memory: none set aside in this engine, not tested");
        return;
    }
    bool ok = true;
    char *mine = pool_copy(len), *theirs = pool_copy(len), *saved = pool_copy(len);
    if (!mine || !theirs || !saved) ok = probe_fail(pr, test, "no room for copies (%d)", errno);
    for (int k = 0; k < 2 && ok; k++) {
        if (!probe_may(rw[k], PROT_WRITE) || !probe_may(rw[k] + len - pr->page, PROT_WRITE)) {
            ok = probe_denied(pr, test, rw[k], "write where code is written");
            break;
        }
        if (!probe_may(rx[k], PROT_READ) || !probe_may(rx[k] + len - pr->page, PROT_READ)) {
            ok = probe_denied(pr, test, rx[k], "read where code runs");
            break;
        }
        for (uint64_t i = 0; i < len; i++) mine[i] = (char)(i * 7 + k), theirs[i] = (char)(i * 13 + 1 + k);
        // One member's bytes in place, then a switch to the other's and back, each read where the code runs.
        pool_sync((char *)(uintptr_t)rw[k], mine, len, true);
        if (memcmp((const void *)(uintptr_t)rx[k], mine, len))
            ok = probe_fail(pr, test, "chunk %d: what was written does not run", k);
        pool_sync(saved, (const char *)(uintptr_t)rw[k], len, false);
        pool_sync((char *)(uintptr_t)rw[k], theirs, len, true);
        if (ok && (memcmp(saved, mine, len) || memcmp((const void *)(uintptr_t)rx[k], theirs, len)))
            ok = probe_fail(pr, test, "chunk %d: the switch to the other member's bytes", k);
        pool_sync((char *)(uintptr_t)rw[k], saved, len, true);
        if (ok && memcmp((const void *)(uintptr_t)rx[k], mine, len))
            ok = probe_fail(pr, test, "chunk %d: the switch back", k);
        memset((void *)(uintptr_t)rw[k], 0, len);
        pinguin_jit_exchanged(rw[k], len);
    }
    if (mine) munmap(mine, len);
    if (theirs) munmap(theirs, len);
    if (saved) munmap(saved, len);
    pinguin_jit_probe_give_back(rx);
    if (ok)
        probe_say(pr, "FEX code memory: ok, switches exchange it where it is written (%+lld bytes from where it runs) "
                  "and it runs as written, in a chunk at the start of the pool and one at its end",
                  (long long)(rw[0] - rx[0]));
}

static pthread_once_t probe_once = PTHREAD_ONCE_INIT;
static struct pinguin_proc *probe_logger;
static bool probe_passed;

static void probe_run(void) {
    struct probe pr = {.p = probe_logger, .page = pinguin_mm_page(), .ok = true};
    uint64_t began = now_ns();
    // A copy of one page tells which copies the host makes.
    void *one = mmap(NULL, pr.page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t dup = one != MAP_FAILED ? pinguin_host_copy_pages((uint64_t)(uintptr_t)one, pr.page) : 0;
    pr.host_copies = dup != 0;
    if (dup) munmap((void *)(uintptr_t)dup, pr.page);
    if (one != MAP_FAILED) munmap(one, pr.page);
    probe_say(&pr, "host pages of %llu KiB; copies %s", (unsigned long long)(pr.page >> 10),
              pr.host_copies ? "made by the host (copy-on-write)" : "through a file mapped privately (no host copies)");
    probe_copies(&pr);
    probe_moves(&pr);
    probe_release(&pr);
    probe_cost(&pr);
    probe_code(&pr);
    probe_say(&pr, "compressed or swapped pages: not observed by this probe");
    const char *asked = getenv("PINGUIN_NATIVE_FAMILY_PROBE");
    if (pr.ok && asked && !strcmp(asked, "fail")) {  // to check the way back on any host
        pr.ok = false;
        snprintf(pr.failed, sizeof(pr.failed), "PINGUIN_NATIVE_FAMILY_PROBE=fail");
    }
    if (pr.ok) probe_say(&pr, "passed in %.0f ms", (now_ns() - began) / 1e6);
    else probe_say(&pr, "failed (%s): processes forked without exec keep the reply turns", pr.failed);
    probe_passed = pr.ok;
}

bool pinguin_family_probe(struct pinguin_proc *p) {
    if (!probe_logger) probe_logger = p;
    pthread_once(&probe_once, probe_run);
    return probe_passed;
}

// PINGUIN_NATIVE_FAMILY_PROBE: 1 runs the probe at the start and only reports; require also allows a family only if it
// passed (Darwin always does); fail runs it and reports a failure, to check the way back to reply turns.
static bool probe_required(void) {
    const char *probe = getenv("PINGUIN_NATIVE_FAMILY_PROBE");
#ifdef __linux__
    return probe && (!strcmp(probe, "require") || !strcmp(probe, "fail"));
#else
    (void)probe;
    return true;  // Darwin's moves and copies are not proven on every device
#endif
}

void pinguin_family_startup(struct pinguin_proc *p) {
    const char *probe = getenv("PINGUIN_NATIVE_FAMILY_PROBE"), *family = getenv("PINGUIN_NATIVE_FAMILY");
    bool asked = probe && (!strcmp(probe, "1") || !strcmp(probe, "require") || !strcmp(probe, "fail"));
    asked |= family && !strcmp(family, "1") && probe_required();
    if (asked) pinguin_family_probe(p);
}
