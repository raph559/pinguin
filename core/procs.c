#define _GNU_SOURCE
#include "procs.h"
#include "mdnative.h"
#include "protlog.h"
#include "codewatch.h"
#include "fdtable.h"
#include "host.h"
#include "hostcall.h"
#include "jitpool.h"
#include "linux_abi.h"
#include "loader.h"
#include "md_signal.h"
#include "mm.h"
#include "threads.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// ---- process table ----

enum { MAX_PROCS = 4096 };
static struct md_proc *table[MAX_PROCS];
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t table_changed = PTHREAD_COND_INITIALIZER;

void md_procs_register(struct md_proc *p) {
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_PROCS; i++) if (!table[i]) { table[i] = p; break; }
    pthread_mutex_unlock(&table_lock);
}

struct md_proc *md_procs_find(int pid) {
    pthread_mutex_lock(&table_lock);
    struct md_proc *found = NULL;
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] && table[i]->pid == pid) { found = md_proc_ref(table[i]); break; }
    pthread_mutex_unlock(&table_lock);
    return found;
}

void md_procs_for_each(void (*fn)(struct md_proc *p, void *arg), void *arg) {
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] && table[i]->state != MD_PROC_ZOMBIE) fn(table[i], arg);
    pthread_mutex_unlock(&table_lock);
}

// ---- global guest pause (backgrounding) ----

void (*md_on_pause)(int paused);
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv = PTHREAD_COND_INITIALIZER;
static int guest_paused;

int md_native_is_paused(void) { return __atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE); }

void md_pause_wake(void) {
    pthread_mutex_lock(&pause_lock);
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_lock);
}

void md_pause_park(md_ctx *ctx) {
    if (!__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE) || !ctx || !ctx->thread) return;
    struct md_proc *p = ctx->thread->proc;
    if (!p || __atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE) || ctx->terminate) return;
    pthread_mutex_lock(&pause_lock);
    while (__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE) &&
           !(__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & MD_SIG_BIT(MD_SIGKILL)) &&
           !ctx->terminate) {
        pthread_cond_wait(&pause_cv, &pause_lock);
    }
    pthread_mutex_unlock(&pause_lock);
}

static void request_exit_for_pause(struct md_proc *p, void *arg) {
    (void)arg;
    md_request_exits(p);
}

void md_native_set_paused(int paused) {
    int want = paused ? 1 : 0;
    if (want) {
        if (md_on_pause) md_on_pause(1);
        pthread_mutex_lock(&pause_lock);
        __atomic_store_n(&guest_paused, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&pause_lock);
        md_procs_for_each(request_exit_for_pause, NULL);
        md_jit_kick_request();
    } else {
        pthread_mutex_lock(&pause_lock);
        __atomic_store_n(&guest_paused, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&pause_cv);
        pthread_mutex_unlock(&pause_lock);
        if (md_on_pause) md_on_pause(0);
    }
}

// ---- deadlock accounting ----

static atomic_int running_threads, waiting_threads, frozen_procs;


static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int md_proc_deadlock_check(md_ctx *ctx) {
    struct md_thread *t = ctx->thread;
    if (__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE)) {
        t->blocked_since = 0;
        return 0;
    }
    // Untimed waits in the layer can only be ended by another guest thread: when every running thread is in
    // one, nothing can progress.
    if (getenv("MD_NATIVE_DEBUG_WAIT")) md_log(t->proc, "wait check pid %d: waiting %d running %d frozen %d", t->proc->pid,
                                              atomic_load(&waiting_threads), atomic_load(&running_threads), atomic_load(&frozen_procs));
    // A fork child still running in its frozen parent's memory cannot be woken by that parent, which is the usual
    // party it waits for (crash handlers wait for a byte from the process they dump).
    bool in_frozen_parent = t->proc->frozen_parent != NULL;
    if (!in_frozen_parent && atomic_load(&waiting_threads) < atomic_load(&running_threads)) {
        t->blocked_since = 0;
        return 0;
    }
    // An armed timer will raise a signal that ends the wait.
    if (!in_frozen_parent && md_timer_armed(t->proc)) { t->blocked_since = 0; return 0; }
    if (!t->blocked_since) { t->blocked_since = now_ms(); return 0; }
    if (now_ms() - t->blocked_since < (in_frozen_parent ? 2000 : 1000)) return 0;
    struct md_proc *p = t->proc, *frozen = p->parent;
    while (frozen && frozen->state != MD_PROC_FROZEN) frozen = frozen->parent;
    if (frozen) md_log(p, "fork deadlock: pid %d waits while pid %d is frozen", p->pid, frozen->pid);
    else md_log(p, "deadlock: pid %d waits and no guest thread can run", p->pid);
    t->blocked_since = 0;
    return -MD_EDEADLK;
}

int md_wait_check(void) {
    md_ctx *ctx = md_current_ctx();
    if (!ctx) return 0;
    struct md_thread *t = ctx->thread;
    if (!t->waiting) { t->waiting = true; atomic_fetch_add(&waiting_threads, 1); }
    int r = md_signal_interrupt_check();
    return r ? r : md_proc_deadlock_check(ctx);
}

void md_wait_done(md_ctx *ctx) {
    struct md_thread *t = ctx->thread;
    if (t->waiting) { t->waiting = false; atomic_fetch_sub(&waiting_threads, 1); }
    t->blocked_since = 0;
}

void md_thread_running(int delta) { atomic_fetch_add(&running_threads, delta); }

// ---- fork ----

void md_proc_park(md_ctx *ctx) {
    struct md_thread *t = ctx->thread;
    struct md_proc *p = t->proc;
    if (__atomic_load_n(&p->freezing, __ATOMIC_ACQUIRE) && p->freezer != t) {
        pthread_mutex_lock(&p->lock);
        if (p->freezing && p->freezer != t) {
            t->parked = true;
            p->parked++;
            md_thread_running(-1);
            pthread_cond_broadcast(&p->ended_cv);
            while (p->freezing) pthread_cond_wait(&p->ended_cv, &p->lock);
            md_thread_running(1);
            p->parked--;
            t->parked = false;
        }
        pthread_mutex_unlock(&p->lock);
    }
    md_pause_park(ctx);
}

// The child of a fork runs in the parent's memory, which is restored afterwards: every other thread of the parent
// must be stopped first, or its writes during the child's run would be lost or mixed with the child's.
static void freeze_others(md_ctx *ctx) {
    struct md_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&p->lock);
    p->freezer = ctx->thread;
    __atomic_store_n(&p->freezing, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->lock);
    md_request_exits(p);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    pthread_mutex_lock(&p->lock);
    while (p->parked < p->nthreads - 1) {
        // Threads blocked in a host call that has no wait slices cannot park; go on without them.
        if (pthread_cond_timedwait(&p->ended_cv, &p->lock, &until)) {
            md_log(p, "fork: %d of %d other threads stopped", p->parked, p->nthreads - 1);
            break;
        }
    }
    pthread_mutex_unlock(&p->lock);
}

static void thaw_others(struct md_proc *p) {
    pthread_mutex_lock(&p->lock);
    __atomic_store_n(&p->freezing, 0, __ATOMIC_RELEASE);
    p->freezer = NULL;
    pthread_cond_broadcast(&p->ended_cv);
    pthread_mutex_unlock(&p->lock);
}

// The fork child runs in the parent's memory, which must look unchanged once the child execs or exits. The forking
// thread's stack and small mappings are copied at fork. Larger ones turn read-only, and the first write to each page
// saves it (md_snapshot_fault), so a fork costs what the child touches, not the parent's size. Host system calls
// that write into a read-only page fail with EFAULT instead of faulting, which is why the stack is copied eagerly.

struct md_snapshot { uint64_t start; size_t len; void *copy; };
// A host page opened for a fork child: what it held (NULL: nothing, it reads as zero).
struct md_opened { uint64_t page; void *copy; };
// A range whose empty pages were left out: a page there holding something afterwards but not saved is zeroed again.
struct md_untouched { uint64_t start, end; };
struct lazy_region { uint64_t start, end; int prot; struct md_proc *owner; };

enum { EAGER_LIMIT = 64 * 1024, MAX_LAZY = 4096 };
// Left over after a fork's copy, for what the parent and child do until the child execs or exits.
#define FORK_MARGIN (128ull << 20)
static pthread_mutex_t lazy_lock = PTHREAD_MUTEX_INITIALIZER;
static struct lazy_region lazy[MAX_LAZY];
static size_t nlazy;

static bool add_saved_locked(struct md_proc *p, uint64_t start, size_t len) {
    if (p->nsnapshot == p->snapshot_cap) {
        size_t cap = p->snapshot_cap ? p->snapshot_cap * 2 : 64;
        struct md_snapshot *grown = realloc(p->snapshot, cap * sizeof(*grown));
        if (!grown) return false;
        p->snapshot = grown;
        p->snapshot_cap = cap;
    }
    void *copy = malloc(len);
    if (!copy) return false;
    memcpy(copy, (void *)(uintptr_t)start, len);
    p->snapshot[p->nsnapshot++] = (struct md_snapshot){start, len, copy};
    return true;
}

bool md_fork_keep_page(struct md_proc *parent, uint64_t page, bool plain) {
    size_t len = md_mm_page();
    bool kept = false;
    pthread_mutex_lock(&lazy_lock);
    for (size_t i = 0; i < parent->nopened && !kept; i++) kept = parent->opened[i].page == page;
    if (!kept && parent->nopened == parent->opened_cap) {
        size_t cap = parent->opened_cap ? parent->opened_cap * 2 : 64;
        struct md_opened *grown = realloc(parent->opened, cap * sizeof(*grown));
        if (grown) {
            parent->opened = grown;
            parent->opened_cap = cap;
        }
    }
    if (!kept && parent->nopened < parent->opened_cap) {
        unsigned char present = 1;
        void *copy = NULL;
        kept = plain && !md_host_page_presence((const void *)(uintptr_t)page, len, &present) && !present;
        // Read access for the copy: the parent may have had none.
        if (!kept && (copy = malloc(len)) && !md_mprotect((void *)(uintptr_t)page, len, PROT_READ | PROT_WRITE)) {
            memcpy(copy, (const void *)(uintptr_t)page, len);
            kept = true;
        }
        if (kept) parent->opened[parent->nopened++] = (struct md_opened){page, copy};
        else free(copy);
    }
    pthread_mutex_unlock(&lazy_lock);
    return kept;
}

// Puts back what the pages opened for a child held. Their protection follows once lazy_lock is released.
static void restore_opened(struct md_proc *p) {
    size_t len = md_mm_page();
    for (size_t i = 0; i < p->nopened; i++) {
        uint64_t page = p->opened[i].page;
        md_watch_range_changed(page, page + len, true, 0);
        if (!md_jit_pool_page(page)) md_mprotect((void *)(uintptr_t)page, len, PROT_READ | PROT_WRITE);
        if (p->opened[i].copy) {
            if (memcmp((const void *)(uintptr_t)page, p->opened[i].copy, len))
                memcpy((void *)(uintptr_t)page, p->opened[i].copy, len);
        } else {
            const uint64_t *words = (const uint64_t *)(uintptr_t)page;
            size_t n = 0;
            while (n < len / 8 && !words[n]) n++;
            if (n < len / 8) memset((void *)(uintptr_t)page, 0, len);
        }
        md_jit_written(page, len);
    }
}

static int host_prot(int prot) {
    return (prot & MD_PROT_READ ? PROT_READ : 0) | (prot & MD_PROT_WRITE ? PROT_WRITE : 0) |
           (prot & MD_PROT_EXEC ? PROT_EXEC : 0);
}

bool md_snapshot_fault(uint64_t addr) {
    uint64_t page_size = md_mm_page(), page = addr & ~(page_size - 1);
    pthread_mutex_lock(&lazy_lock);
    struct lazy_region *r = NULL;
    for (size_t i = 0; i < nlazy && !r; i++)
        if (lazy[i].start <= addr && addr < lazy[i].end) r = &lazy[i];
    if (!r) { pthread_mutex_unlock(&lazy_lock); return false; }
    struct md_proc *p = r->owner;
    bool saved = false;
    for (size_t i = 0; i < p->nsnapshot && !saved; i++)
        saved = p->snapshot[i].start <= page && page < p->snapshot[i].start + p->snapshot[i].len;
    if (saved) { pthread_mutex_unlock(&lazy_lock); return false; }  // another reason, such as a watched code page
    // A page that cannot be saved must not become writable: the fault then reaches the guest as SIGSEGV.
    if (!add_saved_locked(p, page, page_size)) { pthread_mutex_unlock(&lazy_lock); return false; }
    md_mprotect((void *)(uintptr_t)page, page_size, host_prot(r->prot));
    pthread_mutex_unlock(&lazy_lock);
    // A page with translated code stays read-only for code watching, which takes over the next write.
    md_watch_range_changed(page, page + page_size, false, r->prot);
    return true;
}

// Opt-in until it is validated on the device: under qemu-user, which runs the PC tests, a helper of qemu itself
// crashes on the write-protected pages.
static bool lazy_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("MD_NATIVE_LAZY_FORK") && !strcmp(getenv("MD_NATIVE_LAZY_FORK"), "1");
    return enabled;
}

// Whether fork copies this mapping at once, and so needs that much memory for it.
static bool copied_at_once(const struct md_mapping *m, uint64_t sp) {
    bool stack = m->start <= sp && sp < m->end;
    // FEX's code memory is never made read-only: where it is written on iOS, where it also runs on Linux.
    return !lazy_enabled() || stack || m->pool || m->end - m->start <= EAGER_LIMIT;
}

static bool private_writable(const struct md_mapping *m) {
    return (m->prot & MD_PROT_WRITE) && !(m->flags & MD_MAP_SHARED);
}

enum { PRESENCE_PAGES = 4096 };

// Calls `each` with every run of [start, end) whose pages hold something; false where the host cannot tell or `each`
// fails. A reservation of gigabytes that was never written (FEX and Java make them) has no such run.
static bool present_runs(uint64_t start, uint64_t end, bool (*each)(void *, uint64_t, uint64_t), void *context) {
    uint64_t page = md_mm_page();
    unsigned char present[PRESENCE_PAGES];
    // The host answers for whole pages of its own, and a guest range can begin and end inside one (4 KiB in 16): ask
    // about the pages around it and hand on only what lies within.
    uint64_t base = start & ~(page - 1), limit = (end + page - 1) & ~(page - 1);
    for (uint64_t at = base; at < limit; at += PRESENCE_PAGES * page) {
        size_t n = (limit - at) / page < PRESENCE_PAGES ? (limit - at) / page : PRESENCE_PAGES;
        if (md_host_page_presence((const void *)(uintptr_t)at, n * page, present)) return false;
        for (size_t i = 0, j; i < n; i = j + 1) {
            for (j = i; j < n && present[j]; j++) {}
            if (j == i) continue;
            uint64_t from = at + i * page, to = at + j * page;
            if (!each(context, from > start ? from : start, to < end ? to : end)) return false;
        }
    }
    return true;
}

static bool add_size(void *total, uint64_t start, uint64_t end) {
    *(uint64_t *)total += end - start;
    return true;
}

static bool save_run(void *p, uint64_t start, uint64_t end) { return add_saved_locked(p, start, end - start); }

static bool add_untouched(struct md_proc *p, uint64_t start, uint64_t end) {
    if (p->nuntouched == p->untouched_cap) {
        size_t cap = p->untouched_cap ? p->untouched_cap * 2 : 64;
        struct md_untouched *grown = realloc(p->untouched, cap * sizeof(*grown));
        if (!grown) return false;
        p->untouched = grown;
        p->untouched_cap = cap;
    }
    p->untouched[p->nuntouched++] = (struct md_untouched){start, end};
    return true;
}

// Whether only the pages holding something need saving: anonymous memory, whose other pages read as zero.
static bool sparse(const struct md_mapping *m) { return (m->flags & MD_MAP_ANONYMOUS) && (m->prot & MD_PROT_READ); }

static bool snapshot_parent(struct md_proc *p, uint64_t sp) {
    int64_t began = now_ms();
    pthread_mutex_lock(&p->lock);
    pthread_mutex_lock(&lazy_lock);
    p->nsnapshot = p->nuntouched = 0;
    // What is copied costs its size in memory. Over the app's limit iOS kills it, all of it: refuse the fork instead.
    uint64_t need = 0, available = md_host_memory_available();
    for (size_t i = 0; i < p->nmaps; i++) {
        const struct md_mapping *m = &p->maps[i];
        if (!private_writable(m) || !copied_at_once(m, sp)) continue;
        uint64_t present = 0;
        if (sparse(m) && present_runs(m->start, m->end, add_size, &present)) need += present;
        else need += m->end - m->start;
    }
    bool ok = available == UINT64_MAX || need + FORK_MARGIN <= available;
    if (!ok)
        md_log(p, "pid %d: fork refused: it would copy %llu MiB with %llu MiB of memory left", p->pid,
               (unsigned long long)(need >> 20), (unsigned long long)(available >> 20));
    else if (need >= (256u << 20) && available != UINT64_MAX)
        md_log(p, "pid %d: fork copies %llu MiB with %llu MiB of memory left", p->pid, (unsigned long long)(need >> 20),
               (unsigned long long)(available >> 20));
    for (size_t i = 0; ok && i < p->nmaps; i++) {
        const struct md_mapping *m = &p->maps[i];
        if (!private_writable(m)) continue;
        size_t len = m->end - m->start;
        if (copied_at_once(m, sp) || nlazy == MAX_LAZY) {
            uint64_t present = 0;
            if (sparse(m) && present_runs(m->start, m->end, add_size, &present))
                ok = add_untouched(p, m->start, m->end) && present_runs(m->start, m->end, save_run, p);
            else
                ok = add_saved_locked(p, m->start, len);
            continue;
        }
        lazy[nlazy++] = (struct lazy_region){m->start, m->end, m->prot, p};
        md_mprotect((void *)(uintptr_t)m->start, len, host_prot(m->prot & ~MD_PROT_WRITE));
    }
    pthread_mutex_unlock(&lazy_lock);
    pthread_mutex_unlock(&p->lock);
    p->snapshot_ms = now_ms() - began;
    return ok;
}

// Copies a saved range back, page by page, writing only the pages that changed. Writing all of them made every page
// of the parent's writable memory dirty after each fork, file-backed data included, which counts against the app's
// memory on iOS, and retired every translation made from them. A page that changed and holds translated code is
// write-protected: it is opened first (retiring its translations), so the copy does not fault (on iOS the fault
// handler then waited for lazy_lock, held by the caller, and every later fault in the app queued behind it, which
// froze Steam).
static uint64_t copy_back(const struct md_snapshot *s) {
    uint64_t page = md_mm_page(), written = 0;
    for (uint64_t at = s->start, n; at < s->start + s->len; at += n) {
        uint64_t host = at & ~(page - 1);
        n = host + page - at;
        if (n > s->start + s->len - at) n = s->start + s->len - at;
        const char *saved = (const char *)s->copy + (at - s->start);
        if (!memcmp((const void *)(uintptr_t)at, saved, n)) continue;
        md_watch_range_changed(host, host + page, true, 0);
        if (!md_jit_pool_page(host)) md_mprotect((void *)(uintptr_t)host, page, PROT_READ | PROT_WRITE);
        memcpy((void *)(uintptr_t)at, saved, n);
        md_jit_written(at, n);  // FEX's code the child changed (block links): not run from the instruction cache
        written += n;
    }
    return written;
}

// Zeroes the pages of a sparse range that hold something now and were empty when it was saved. The snapshot's runs are
// in order of address within each range, as they were saved.
struct zeroing { const struct md_snapshot *saved; size_t n, next; uint64_t zeroed; };

static bool zero_run(void *context, uint64_t start, uint64_t end) {
    struct zeroing *z = context;
    uint64_t page = md_mm_page();
    for (uint64_t at = start, n; at < end; at += n) {
        uint64_t host = at & ~(page - 1);
        n = host + page - at < end - at ? host + page - at : end - at;
        while (z->next < z->n && z->saved[z->next].start + z->saved[z->next].len <= at) z->next++;
        if (z->next < z->n && z->saved[z->next].start <= at) continue;  // saved: copy_back restores it
        const uint64_t *words = (const uint64_t *)(uintptr_t)at;
        size_t i = 0;
        while (i < n / 8 && !words[i]) i++;
        if (i == n / 8) continue;
        md_watch_range_changed(host, host + page, true, 0);
        if (!md_jit_pool_page(host)) md_mprotect((void *)(uintptr_t)host, page, PROT_READ | PROT_WRITE);
        memset((void *)(uintptr_t)at, 0, n);
        md_jit_written(at, n);
        z->zeroed += n;
    }
    return true;
}

static void zero_what_was_empty(struct md_proc *p) {
    size_t next = 0;
    for (size_t r = 0; r < p->nuntouched; r++) {
        const struct md_untouched *range = &p->untouched[r];
        while (next < p->nsnapshot && p->snapshot[next].start < range->start) next++;
        size_t first = next;
        while (next < p->nsnapshot && p->snapshot[next].start < range->end) next++;
        struct zeroing z = {p->snapshot + first, next - first, 0, 0};
        present_runs(range->start, range->end, zero_run, &z);
        next = first;  // the ranges are searched from where this one's runs began
    }
}

static void restore_parent(struct md_proc *p, bool restore_data) {
    uint64_t saved = 0, written = 0;
    int64_t began = now_ms();
    pthread_mutex_lock(&lazy_lock);
    // Writable again first, so the saved pages can be copied back.
    for (size_t i = 0; i < nlazy; i++)
        if (lazy[i].owner == p) md_mprotect((void *)(uintptr_t)lazy[i].start, lazy[i].end - lazy[i].start, host_prot(lazy[i].prot));
    if (restore_data) {
        // First the pages a child had opened: what follows restores the parent's writable parts more precisely.
        restore_opened(p);
        zero_what_was_empty(p);
    }
    for (size_t i = 0; i < p->nsnapshot; i++) {
        if (restore_data) {
            saved += p->snapshot[i].len;
            written += copy_back(&p->snapshot[i]);
        }
        free(p->snapshot[i].copy);
    }
    size_t out = 0, nmine = 0;
    struct lazy_region *mine = malloc(nlazy * sizeof(*mine) + 1);
    for (size_t i = 0; i < nlazy; i++) {
        if (lazy[i].owner != p) lazy[out++] = lazy[i];
        else if (mine) mine[nmine++] = lazy[i];
    }
    nlazy = out;
    pthread_mutex_unlock(&lazy_lock);
    for (size_t i = 0; i < p->nopened; i++) {
        md_mm_reprotect(p, p->opened[i].page);
        free(p->opened[i].copy);
    }
    free(p->opened);
    p->opened = NULL;
    p->nopened = p->opened_cap = 0;
    if (saved >= (64u << 20))
        md_log(p, "pid %d: fork saved %llu MiB of the parent in %lld ms and wrote %llu MiB back in %lld ms", p->pid,
               (unsigned long long)(saved >> 20), (long long)p->snapshot_ms, (unsigned long long)(written >> 20),
               (long long)(now_ms() - began));
    // Pages with translated code go back to read-only for code watching.
    for (size_t i = 0; i < nmine; i++) md_watch_range_changed(mine[i].start, mine[i].end, false, mine[i].prot);
    free(mine);
    free(p->snapshot);
    free(p->untouched);
    p->snapshot = NULL;
    p->untouched = NULL;
    p->nsnapshot = p->snapshot_cap = p->nuntouched = p->untouched_cap = 0;
}

static void release_parent(struct md_proc *child) {
    struct md_proc *parent = child->frozen_parent;
    if (!parent) return;
    child->frozen_parent = NULL;
    pthread_mutex_lock(&parent->lock);
    parent->released = true;
    pthread_cond_broadcast(&parent->ended_cv);
    pthread_mutex_unlock(&parent->lock);
}

static bool publish_child(struct md_proc *parent, struct md_proc *child) {
    pthread_mutex_lock(&table_lock);
    int slot = 0;
    while (slot < MAX_PROCS && table[slot]) slot++;
    if (slot < MAX_PROCS) {
        table[slot] = child;
        child->next_child = parent->children;
        parent->children = child;
    }
    pthread_mutex_unlock(&table_lock);
    return slot < MAX_PROCS;
}

static void withdraw_child(struct md_proc *parent, struct md_proc *child) {
    pthread_mutex_lock(&table_lock);
    for (struct md_proc **at = &parent->children; *at; at = &(*at)->next_child) {
        if (*at == child) { *at = child->next_child; break; }
    }
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] == child) { table[i] = NULL; break; }
    child->parent = NULL;
    child->frozen_parent = NULL;
    pthread_cond_broadcast(&table_changed);
    pthread_mutex_unlock(&table_lock);
}

long md_proc_fork(md_ctx *ctx, uint64_t flags, uint64_t child_tid, uint64_t stack, uint64_t tls) {
    struct md_proc *p = ctx->thread->proc;
    // vfork (CLONE_VM): the child shares memory and its writes are meant for the parent, so nothing is restored.
    bool shared_vm = flags & 0x100;
    bool frozen = !shared_vm && p->nthreads > 1;
    struct md_proc *c = NULL;
    long failure = -MD_ENOMEM;
    if (frozen) freeze_others(ctx);
    if (!shared_vm && !snapshot_parent(p, ctx->sp)) {
        md_log(p, "fork: the parent's memory was not saved");
        goto failed;
    }
    c = md_proc_new(p->log_fd);
    if (!c) goto failed;
    c->ppid = p->pid;
    c->pgid = p->pgid;
    c->sid = p->sid;
    c->nice = __atomic_load_n(&p->nice, __ATOMIC_RELAXED);
    c->persona = p->persona;
    c->parent = p;
    c->root_fd = fcntl(p->root_fd, F_DUPFD_CLOEXEC, 0);
    if (c->root_fd < 0) { failure = -md_host_errno_to_linux(errno); goto failed; }
    memcpy(c->cwd, p->cwd, sizeof(c->cwd));
    memcpy(c->root_path, p->root_path, sizeof(c->root_path));
    memcpy(c->exe, p->exe, sizeof(c->exe));
    c->umask = p->umask;
    struct md_fdtable *fds = md_fdtable_copy(p->fds);
    if (!fds) goto failed;
    md_fdtable_release(c->fds);
    c->fds = fds;
    pthread_mutex_lock(&p->lock);
    memcpy(c->maps, p->maps, p->nmaps * sizeof(*p->maps));
    c->nmaps = p->nmaps;
    for (size_t i = 0; i < c->nmaps; i++) c->maps[i].inherited = true;
    memcpy(c->actions, p->actions, sizeof(c->actions));
    c->brk_start = p->brk_start;
    c->brk_cur = p->brk_cur;
    c->brk_end = p->brk_end;
    c->low_base = p->low_base;
    c->low_inherited = p->low_base != 0;
    pthread_mutex_unlock(&p->lock);
    struct md_thread *t = md_thread_new(c, c->pid);
    if (!t) goto failed;
    c->main_thread = t;
    memcpy(&t->ctx, ctx, sizeof(md_ctx));
    t->ctx.thread = t;
    t->ctx.terminate = 0;
    t->ctx.x[0] = 0;
    if (stack) t->ctx.sp = stack;
    if (flags & 0x80000) t->ctx.tpidr = tls;  // CLONE_SETTLS
    t->sigmask = ctx->thread->sigmask;
    t->robust_head = ctx->thread->robust_head;
    t->robust_len = ctx->thread->robust_len;
    // Fork and vfork keep the signal stack (only a new thread starts without): FEX finds its thread next to it.
    t->altstack_sp = ctx->thread->altstack_sp;
    t->altstack_size = ctx->thread->altstack_size;
    if (flags & 0x00200000) t->clear_child_tid = child_tid;               // CLONE_CHILD_CLEARTID
    c->frozen_parent = p;
    c->shares_memory = shared_vm;
    int pid = c->pid;
    if (!publish_child(p, c)) { failure = -MD_EAGAIN; goto failed; }
    int32_t *tid_word = flags & 0x01000000 ? (int32_t *)(uintptr_t)child_tid : NULL;  // CLONE_CHILD_SETTID
    int32_t saved_tid = tid_word ? *tid_word : 0;
    if (tid_word) *tid_word = pid;
    p->released = false;
    p->state = MD_PROC_FROZEN;
    atomic_fetch_add(&frozen_procs, 1);
    md_thread_running(-1);  // the parent's thread stops counting while frozen
    if (md_thread_start(t)) {
        md_thread_running(1);
        atomic_fetch_sub(&frozen_procs, 1);
        p->state = MD_PROC_RUNNING;
        if (tid_word) *tid_word = saved_tid;
        withdraw_child(p, c);
        failure = -MD_EAGAIN;
        goto failed;
    }
    pthread_mutex_lock(&p->lock);
    while (!p->released) pthread_cond_wait(&p->ended_cv, &p->lock);
    pthread_mutex_unlock(&p->lock);
    if (!shared_vm) restore_parent(p, true);
    if (frozen) thaw_others(p);
    p->state = MD_PROC_RUNNING;
    atomic_fetch_sub(&frozen_procs, 1);
    md_thread_running(1);
    return pid;

failed:
    md_proc_unref(c);
    if (!shared_vm) restore_parent(p, false);
    if (frozen) thaw_others(p);
    return failure;
}

// ---- exec ----

static void free_vector(char **v) {
    for (size_t i = 0; v && v[i]; i++) free(v[i]);
    free(v);
}

static char **copy_vector(struct md_proc *p, char *const v[]) {
    size_t n = 0;
    while (v && v[n]) n++;
    char **out = calloc(n + 1, sizeof(char *));
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        const char *s = (const char *)(uintptr_t)md_mm_low_to_host(p, (uint64_t)(uintptr_t)v[i]);
        out[i] = strdup(s);
        if (!out[i]) { free_vector(out); return NULL; }
    }
    return out;
}

long md_proc_execve(md_ctx *ctx, const char *path, char *const argv[], char *const envp[]) {
    struct md_proc *p = ctx->thread->proc;
    path = (const char *)(uintptr_t)md_mm_low_to_host(p, (uint64_t)(uintptr_t)path);
    argv = (char *const *)(uintptr_t)md_mm_low_to_host(p, (uint64_t)(uintptr_t)argv);
    envp = (char *const *)(uintptr_t)md_mm_low_to_host(p, (uint64_t)(uintptr_t)envp);
    char *guest_path = strdup(path);
    char **args = copy_vector(p, argv), **env = copy_vector(p, envp);
    struct md_mapping *new_maps = calloc(MD_MAX_MAPS, sizeof(*new_maps));
    if (!guest_path || !args || !env || !new_maps) {
        free(guest_path);
        free_vector(args);
        free_vector(env);
        free(new_maps);
        return -MD_ENOMEM;
    }
    // Keep the old image and its map intact until the new image can take over.
    char old_exe[MD_PATH_MAX];
    pthread_mutex_lock(&p->lock);
    struct md_mapping *old = p->maps;
    size_t nold = p->nmaps;
    uint64_t old_brk = p->brk_start, old_cur = p->brk_cur, old_end = p->brk_end;
    bool old_room = p->brk_room;
    uint64_t old_low = p->low_base;
    bool old_low_inherited = p->low_inherited;
    memcpy(old_exe, p->exe, sizeof(old_exe));
    p->maps = new_maps;
    p->nmaps = 0;
    p->brk_room = false;
    p->low_base = 0;
    p->low_inherited = false;
    pthread_mutex_unlock(&p->lock);
    uint64_t entry = 0, sp = 0;
    long r = md_elf_load(p, guest_path, (const char *const *)args, (const char *const *)env, &entry, &sp);
    if (r) {
        pthread_mutex_lock(&p->lock);
        size_t loaded = p->nmaps;
        uint64_t new_brk = p->brk_start;
        bool new_room = p->brk_room;
        p->maps = old;
        p->nmaps = nold;
        p->brk_start = old_brk;
        p->brk_cur = old_cur;
        p->brk_end = old_end;
        p->brk_room = old_room;
        p->low_base = old_low;
        p->low_inherited = old_low_inherited;
        memcpy(p->exe, old_exe, sizeof(p->exe));
        pthread_mutex_unlock(&p->lock);
        if (new_room) munmap((void *)(uintptr_t)new_brk, MD_BRK_ROOM);
        md_mm_release_mappings(p, new_maps, loaded);
    } else {
        // The old image goes, except the parent's memory a fork child was only borrowing.
        pthread_mutex_lock(&p->lock);
        bool sole_thread = p->nthreads == 1;
        p->low_base = old_low;
        pthread_mutex_unlock(&p->lock);
        if (sole_thread) {
            md_timers_release(p, true);
            md_hostcall_release_owner(p);
        }
        if (old_room) munmap((void *)(uintptr_t)old_brk, MD_BRK_ROOM);
        md_mm_release_mappings(p, old, nold);
        p->low_base = 0;
        p->low_inherited = false;
        md_mm_release_low(old_low, old_low_inherited);
        md_jit_release_proc(p);
        ctx->thread->clear_child_tid = 0;  // Linux drops it at exec: the address belonged to the old image
        md_fdtable_close_on_exec(p->fds);
        for (int sig = 1; sig <= MD_NSIG; sig++) {
            if (p->actions[sig].handler > 1) p->actions[sig] = (struct md_linux_sigaction){0};
        }
        memset(ctx->x, 0, sizeof(ctx->x));
        memset(ctx->v, 0, sizeof(ctx->v));
        ctx->nzcv = 0;
        ctx->tpidr = 0;
        ctx->fpcr = 0;
        ctx->fpsr = 0;
        ctx->pc = entry;
        ctx->sp = sp;
        ctx->thread->altstack_sp = ctx->thread->altstack_size = 0;
        release_parent(p);
    }
    free(guest_path);
    free_vector(args);
    free_vector(env);
    return r;
}

// ---- exit and wait ----

void md_proc_on_ended(struct md_proc *p) {
    md_timers_release(p, false);
    md_hostcall_release_owner(p);
    release_parent(p);
    md_fdtable_close_all(p->fds);
    md_mm_release_own(p);
    md_jit_release_proc(p);
    pthread_mutex_lock(&table_lock);
    struct md_proc *parent = p->parent;
    // Children of an ended process are reaped by nobody: free those already ended, orphan the others.
    struct md_proc *dead = NULL;
    for (struct md_proc *c = p->children, *next; c; c = next) {
        next = c->next_child;
        c->parent = NULL;
        if (c->state == MD_PROC_ZOMBIE) { c->next_child = dead; dead = c; }
    }
    p->children = NULL;
    // Sent unless explicitly ignored: a parent that blocks SIGCHLD may wait for it (sigtimedwait, sigsuspend).
    if (parent && parent->actions[MD_SIGCHLD].handler != 1) md_signal_send(parent, MD_SIGCHLD, 1, p->pid);
    bool free_self = !parent && !p->runner_owned;
    if (!parent) for (int i = 0; i < MAX_PROCS; i++) if (table[i] == p) table[i] = NULL;
    for (struct md_proc *c = dead; c; c = c->next_child)
        for (int i = 0; i < MAX_PROCS; i++) if (table[i] == c) table[i] = NULL;
    // Publishing the zombie is the last use of p: a waiting parent may free it right after.
    p->state = MD_PROC_ZOMBIE;
    if (p->runner_owned) {
        pthread_mutex_lock(&p->lock);
        p->ended = true;
        pthread_cond_broadcast(&p->ended_cv);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_cond_broadcast(&table_changed);
    pthread_mutex_unlock(&table_lock);
    for (struct md_proc *c = dead, *next; c; c = next) { next = c->next_child; md_proc_unref(c); }
    if (free_self) md_proc_unref(p);
}

static bool matches(struct md_proc *self, struct md_proc *c, int pid) {
    if (pid > 0) return c->pid == pid;
    if (pid == 0) return c->pgid == self->pgid;
    if (pid == -1) return true;
    return c->pgid == -pid;
}

long md_proc_wait(md_ctx *ctx, int pid, int *status, int options) {
    struct md_proc *self = ctx->thread->proc;
    struct md_proc *reaped = NULL;
    const int nohang = 1, nowait = 0x01000000;
    pthread_mutex_lock(&table_lock);
    long result;
    for (;;) {
        bool any = false;
        struct md_proc **at = &self->children, *found = NULL;
        for (; *at; at = &(*at)->next_child) {
            if (!matches(self, *at, pid)) continue;
            any = true;
            if ((*at)->state == MD_PROC_ZOMBIE) { found = *at; break; }
        }
        if (found) {
            if (status) *status = found->exit_status;
            result = found->pid;
            if (!(options & nowait)) {
                *at = found->next_child;
                for (int i = 0; i < MAX_PROCS; i++) if (table[i] == found) table[i] = NULL;
                reaped = found;
            }
            break;
        }
        if (!any) { result = -MD_ECHILD; break; }
        if (options & nohang) { result = 0; break; }
        pthread_mutex_unlock(&table_lock);
        int r = md_wait_check();
        pthread_mutex_lock(&table_lock);
        if (r) { result = r; break; }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 50 * 1000 * 1000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&table_changed, &table_lock, &until);
    }
    pthread_mutex_unlock(&table_lock);
    md_proc_unref(reaped);
    return result;
}

bool md_proc_borrows_parent(struct md_proc *p) {
    for (struct md_proc *a = p; a; a = a->parent)
        if (a->frozen_parent) return true;
    return false;
}
