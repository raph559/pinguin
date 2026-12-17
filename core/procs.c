#define _GNU_SOURCE
#include "procs.h"
#include "family.h"
#include "pinguin.h"
#include "protlog.h"
#include "codewatch.h"
#include "filemem.h"
#include "ipc_trace.h"
#include "host.h"
#include "hostcall.h"
#include "jitpool.h"
#include "linux_abi.h"
#include "loader.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "pipe.h"
#include "sound.h"
#include "threads.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// ---- process table ----

enum { MAX_PROCS = 4096 };
static struct pinguin_proc *table[MAX_PROCS];
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t table_changed = PTHREAD_COND_INITIALIZER;

void pinguin_procs_register(struct pinguin_proc *p) {
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_PROCS; i++) if (!table[i]) { table[i] = p; break; }
    pthread_mutex_unlock(&table_lock);
}

struct pinguin_proc *pinguin_procs_find(int pid) {
    pthread_mutex_lock(&table_lock);
    struct pinguin_proc *found = NULL;
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] && table[i]->pid == pid) { found = pinguin_proc_ref(table[i]); break; }
    pthread_mutex_unlock(&table_lock);
    return found;
}

void pinguin_procs_for_each(void (*fn)(struct pinguin_proc *p, void *arg), void *arg) {
    pthread_mutex_lock(&table_lock);
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] && table[i]->state != PINGUIN_PROC_ZOMBIE) fn(table[i], arg);
    pthread_mutex_unlock(&table_lock);
}

// ---- global guest pause (backgrounding) ----

static int gpu_only, gpu_waiters;
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv = PTHREAD_COND_INITIALIZER;
static int guest_paused;
// The app's last pauses of the guest (CLOCK_MONOTONIC ns; end 0 while one lasts), under pause_lock: a stall report
// leaves that time out (pinguin_paused_ns).
static struct { uint64_t start, end; } pauses[8];
static unsigned pause_count;

static uint64_t monotonic_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

uint64_t pinguin_paused_ns(uint64_t since, uint64_t until) {
    uint64_t total = 0;
    pthread_mutex_lock(&pause_lock);
    for (unsigned i = 0; i < 8 && i < pause_count; i++) {
        uint64_t start = pauses[i].start, end = pauses[i].end ? pauses[i].end : until;
        uint64_t lo = start > since ? start : since, hi = end < until ? end : until;
        if (hi > lo) total += hi - lo;
    }
    pthread_mutex_unlock(&pause_lock);
    return total;
}

int pinguin_native_is_paused(void) { return __atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE); }

void pinguin_pause_wake(void) {
    pthread_mutex_lock(&pause_lock);
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_lock);
}

void pinguin_native_set_gpu_paused(int paused) {
    pthread_mutex_lock(&pause_lock);
    __atomic_store_n(&gpu_only, !!paused, __ATOMIC_RELEASE);
    if (!paused) pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_lock);
}

int pinguin_gpu_paused(void) {
    return pinguin_native_is_paused() || __atomic_load_n(&gpu_only, __ATOMIC_ACQUIRE);
}

int pinguin_gpu_waiters(void) {
    pthread_mutex_lock(&pause_lock);
    int n = gpu_waiters;
    pthread_mutex_unlock(&pause_lock);
    return n;
}

static bool stopping(pinguin_ctx *ctx) {
    if (!ctx || !ctx->thread) return false;
    struct pinguin_proc *p = ctx->thread->proc;
    return ctx->terminate || !p || __atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE) ||
           (__atomic_load_n(&p->pending, __ATOMIC_ACQUIRE) & PINGUIN_SIG_BIT(PINGUIN_SIGKILL));
}

// A stop can wake a blocked submission without letting GPU work run in the background.
int pinguin_gpu_wait(void) {
    if (!pinguin_gpu_paused()) return 1;
    pinguin_ctx *ctx = pinguin_current_ctx();
    pthread_mutex_lock(&pause_lock);
    gpu_waiters++;
    while (pinguin_gpu_paused() && !stopping(ctx)) pthread_cond_wait(&pause_cv, &pause_lock);
    gpu_waiters--;
    int submit = !stopping(ctx);
    pthread_mutex_unlock(&pause_lock);
    return submit;
}

void pinguin_pause_park(pinguin_ctx *ctx) {
    if (!pinguin_native_is_paused() || !ctx || !ctx->thread) return;
    pthread_mutex_lock(&pause_lock);
    while (pinguin_native_is_paused() && !stopping(ctx)) pthread_cond_wait(&pause_cv, &pause_lock);
    pthread_mutex_unlock(&pause_lock);
}

static void request_exit_for_pause(struct pinguin_proc *p, void *arg) {
    (void)arg;
    pinguin_request_exits(p);
}

void pinguin_native_set_paused(int paused) {
    static pthread_mutex_t transition = PTHREAD_MUTEX_INITIALIZER;
    int want = paused ? 1 : 0;
    pthread_mutex_lock(&transition);
    pinguin_sound_pause(want);
    if (want) {
        pthread_mutex_lock(&pause_lock);
        if (!__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE)) {
            unsigned slot = pause_count++ % 8;
            pauses[slot].start = monotonic_ns();
            pauses[slot].end = 0;
        }
        __atomic_store_n(&guest_paused, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&pause_lock);
        pinguin_procs_for_each(request_exit_for_pause, NULL);
        pinguin_jit_kick_request();
    } else {
        pthread_mutex_lock(&pause_lock);
        if (__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE) && pause_count) pauses[(pause_count - 1) % 8].end = monotonic_ns();
        __atomic_store_n(&guest_paused, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&pause_cv);
        pthread_mutex_unlock(&pause_lock);
    }
    pthread_mutex_unlock(&transition);
}

// ---- deadlock accounting ----

static atomic_int running_threads, waiting_threads, frozen_procs;
enum { FORK_WAIT_MS = 2000 };

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool live_poll_peer(pinguin_ctx *ctx, struct pinguin_fork_reader *list);
static bool parent_stream_live(struct pinguin_thread *t);

static int deadlock_check(pinguin_ctx *ctx, pinguin_poll_readers readers, void *arg) {
    struct pinguin_thread *t = ctx->thread;
    if (__atomic_load_n(&guest_paused, __ATOMIC_ACQUIRE)) {
        t->blocked_since = 0;
        return 0;
    }
    // Untimed waits in the layer can only be ended by another guest thread: when every running thread is in
    // one, nothing can progress.
    if (getenv("PINGUIN_NATIVE_DEBUG_WAIT")) pinguin_log(t->proc, "wait check pid %d: waiting %d running %d frozen %d", t->proc->pid,
                                              atomic_load(&waiting_threads), atomic_load(&running_threads), atomic_load(&frozen_procs));
    // A fork child still running in its frozen parent's memory cannot be woken by that parent, which is the usual
    // party it waits for (crash handlers wait for a byte from the process they dump).
    bool in_frozen_parent = t->proc->frozen_parent != NULL;
    if (!in_frozen_parent && atomic_load(&waiting_threads) < atomic_load(&running_threads)) {
        t->blocked_since = 0;
        return 0;
    }
    // An armed timer will raise a signal that ends the wait.
    if (!in_frozen_parent && pinguin_timer_armed(t->proc)) { t->blocked_since = 0; return 0; }
    if (!t->blocked_since) { t->blocked_since = now_ms(); return 0; }
    if (now_ms() - t->blocked_since < (in_frozen_parent ? FORK_WAIT_MS : 1000)) return 0;
    // After startup a renderer can receive work from the browser even while
    // its launcher sleeps. Recheck the current interests at each deadline.
    if (in_frozen_parent && t->proc->gave_turn && readers && live_poll_peer(ctx, readers(t->proc, arg, false))) {
        t->blocked_since = now_ms();
        return 0;
    }
    // The parent yielded in a wait for its own server, which can still answer it.
    if (in_frozen_parent && t->proc->gave_turn && parent_stream_live(t)) {
        t->blocked_since = now_ms();
        return 0;
    }
    struct pinguin_proc *p = t->proc, *frozen = p->parent;
    while (frozen && frozen->state != PINGUIN_PROC_FROZEN) frozen = frozen->parent;
    if (frozen) {
        int threads = -1;
        if (!pthread_mutex_trylock(&p->lock)) {
            threads = p->nthreads;
            pthread_mutex_unlock(&p->lock);
        }
        char yielded[64] = "";
        if (frozen->turn_yield_nr >= 0)
            snprintf(yielded, sizeof(yielded), "; pid %d gave its turn back in syscall %d", frozen->pid,
                     frozen->turn_yield_nr);
        pinguin_log(p, "fork deadlock: pid %d waits while pid %d is frozen (tid %d, syscall %d, "
                    "%d threads, exchanged %d)%s", p->pid, frozen->pid, t->tid, t->in_syscall - 1, threads,
                    p->gave_turn, yielded);
    } else
        pinguin_log(p, "deadlock: pid %d waits and no guest thread can run (tid %d, syscall %d)", p->pid, t->tid,
                    t->in_syscall - 1);
    t->blocked_since = 0;
    return -PINGUIN_EDEADLK;
}

static int wait_check(pinguin_ctx *ctx, pinguin_poll_readers readers, void *arg) {
    if (!ctx) return 0;
    struct pinguin_thread *t = ctx->thread;
    pinguin_family_release(t);  // the caller blocks next
    if (!t->waiting) { t->waiting = true; atomic_fetch_add(&waiting_threads, 1); }
    int r = pinguin_signal_interrupt_check();
    if (r) return r;
    if (t->in_fork_turn && pinguin_fork_turn_may_yield(ctx)) {
        pinguin_fork_return(ctx, false);
        t->blocked_since = 0;
        return 0;
    }
    // A blocked read (a pipe, say) gives the parent its turn back once its server has answered.
    if (pinguin_fork_lend_turn(ctx)) {
        t->blocked_since = 0;
        return 0;
    }
    return deadlock_check(ctx, readers, arg);
}

int pinguin_wait_check(void) {
    return wait_check(pinguin_current_ctx(), NULL, NULL);
}

void pinguin_wait_done(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    if (t->waiting) { t->waiting = false; atomic_fetch_sub(&waiting_threads, 1); }
    t->blocked_since = 0;
}

void pinguin_thread_running(int delta) { atomic_fetch_add(&running_threads, delta); }

// ---- fork ----

static uint64_t now_ns(void);

// PINGUIN_NATIVE_TEST_SLOW_PARK=<ms>: each thread takes that long to stop for a fork, as under heavy load (tests).
static unsigned slow_park_ms(void) {
    static int ms = -1;
    if (ms < 0) {
        const char *e = getenv("PINGUIN_NATIVE_TEST_SLOW_PARK");
        ms = e ? atoi(e) : 0;
    }
    return (unsigned)ms;
}

void pinguin_proc_park(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    if (__atomic_load_n(&p->freezing, __ATOMIC_ACQUIRE)) {
        if (slow_park_ms() && __atomic_load_n(&p->freezer, __ATOMIC_ACQUIRE) != t) usleep(slow_park_ms() * 1000u);
        pthread_mutex_lock(&p->lock);
        // A thread of a process in a fork reply turn runs while the turn lasts, and parks between turns and while a
        // sibling forked in the turn runs on the same pages.
#define TURN_RUNS (t->turn_thread && p->fork_turn && !p->turn_paused)
        if (p->freezing && p->freezer != t && !TURN_RUNS) {
            t->parked = true;
            p->parked++;
            pinguin_thread_running(-1);
            pthread_cond_broadcast(&p->ended_cv);
            while (p->freezing && !TURN_RUNS) pthread_cond_wait(&p->ended_cv, &p->lock);
            if (TURN_RUNS) t->turn_woke_ns = now_ns();
#undef TURN_RUNS
            pinguin_thread_running(1);
            p->parked--;
            t->parked = false;
        }
        pthread_mutex_unlock(&p->lock);
    }
    pinguin_pause_park(ctx);
}

// The child of a fork runs in the parent's memory, which is restored afterwards: every other thread of the parent
// must be stopped first, or its writes during the child's run would be lost or mixed with the child's.
static bool freeze_others(pinguin_ctx *ctx) {
    struct pinguin_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&p->lock);
    if (p->freezing || p->exiting) {
        pthread_mutex_unlock(&p->lock);
        return false;
    }
    p->freezer = ctx->thread;
    __atomic_store_n(&p->freezing, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->lock);
    pinguin_request_exits(p);
    pthread_mutex_lock(&p->lock);
    // Threads stop at their next safe point, one in a host call when the call returns. Under load that took more
    // than the 2 s the fork waited ("fork: 1 of 6 other threads stopped", and the program's fork failed). It now
    // waits while threads still stop, or while one not in a host call has yet to reach its safe point. It gives up
    // after 2 s in which none stopped when every one left is in a host call, as an unsliced one may wait for what
    // only the fork's child would do, and after 30 s in any case.
    uint64_t began = now_ns(), moved = began;
    int seen = p->parked, in_calls = 0;
    while (p->parked < p->nthreads - 1 && !p->exiting) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 200 * 1000000L;
        if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&p->ended_cv, &p->lock, &until);
        uint64_t now = now_ns();
        if (p->parked != seen) {
            seen = p->parked;
            moved = now;
            continue;
        }
        if (now - began > 30000000000ull) break;
        if (now - moved < 2000000000ull) continue;
        bool in_guest = false;
        in_calls = 0;
        for (struct pinguin_thread *o = p->threads; o; o = o->next) {
            if (o == ctx->thread || o->parked) continue;
            if (__atomic_load_n(&o->in_hostcall, __ATOMIC_ACQUIRE)) in_calls++;
            else in_guest = true;
        }
        if (!in_guest) break;
    }
    bool stopped = p->parked == p->nthreads - 1 && !p->exiting;
    uint64_t took_ms = (now_ns() - began) / 1000000;
    if (stopped && took_ms >= 2000)
        pinguin_log(p, "fork: the %d other threads took %llu ms to stop", p->nthreads - 1, (unsigned long long)took_ms);
    if (!stopped) {
        pinguin_log(p, "fork: %d of %d other threads stopped in %llu ms, %d left in host calls", p->parked,
                    p->nthreads - 1, (unsigned long long)took_ms, in_calls);
        __atomic_store_n(&p->freezing, 0, __ATOMIC_RELEASE);
        p->freezer = NULL;
        pthread_cond_broadcast(&p->ended_cv);
    }
    pthread_mutex_unlock(&p->lock);
    return stopped;
}

static void thaw_others(struct pinguin_proc *p) {
    pthread_mutex_lock(&p->lock);
    __atomic_store_n(&p->freezing, 0, __ATOMIC_RELEASE);
    p->freezer = NULL;
    pthread_cond_broadcast(&p->ended_cv);
    pthread_mutex_unlock(&p->lock);
}

// The fork child runs in the parent's memory, which must look unchanged once the child execs or exits. The forking
// thread's stack and small mappings are copied at fork. Larger ones turn read-only, and the first write to each page
// saves it (pinguin_snapshot_fault), so a fork costs what the child touches, not the parent's size. Host system calls
// that write into a read-only page fail with EFAULT instead of faulting, which is why the stack is copied eagerly.

struct pinguin_snapshot { uint64_t start; size_t len; void *copy; bool borrowed; };
// A host page opened for a fork child: what it held (NULL: nothing, it reads as zero).
struct pinguin_opened { uint64_t page; void *copy; };
// A range whose empty pages were left out: a page there holding something afterwards but not saved is zeroed again.
struct pinguin_untouched { uint64_t start, end; char *shadow; };
struct lazy_region { uint64_t start, end; int prot; struct pinguin_proc *owner; };

enum { EAGER_LIMIT = 64 * 1024, MAX_LAZY = 4096 };
// Left over after a fork's copy, for what the parent and child do until the child execs or exits.
#define FORK_MARGIN (128ull << 20)
static pthread_mutex_t lazy_lock = PTHREAD_MUTEX_INITIALIZER;
static struct lazy_region lazy[MAX_LAZY];
static size_t nlazy;

static bool append_snapshot(struct pinguin_proc *p, uint64_t start, size_t len, void *borrowed) {
    if (p->saved.nsnapshot == p->saved.snapshot_cap) {
        size_t cap = p->saved.snapshot_cap ? p->saved.snapshot_cap * 2 : 64;
        struct pinguin_snapshot *grown = realloc(p->saved.snapshot, cap * sizeof(*grown));
        if (!grown) return false;
        p->saved.snapshot = grown;
        p->saved.snapshot_cap = cap;
    }
    p->saved.snapshot[p->saved.nsnapshot++] = (struct pinguin_snapshot){start, len, borrowed, borrowed != NULL};
    return true;
}

static bool copy_snapshot(struct pinguin_snapshot *s) {
    s->copy = malloc(s->len);
    if (!s->copy) return false;
    memcpy(s->copy, (const void *)(uintptr_t)s->start, s->len);
    return true;
}

static bool add_saved_locked(struct pinguin_proc *p, uint64_t start, size_t len) {
    if (!append_snapshot(p, start, len, NULL)) return false;
    if (copy_snapshot(&p->saved.snapshot[p->saved.nsnapshot - 1])) return true;
    p->saved.nsnapshot--;
    return false;
}

bool pinguin_fork_keep_page(struct pinguin_proc *parent, uint64_t page, bool plain) {
    size_t len = pinguin_mm_page();
    bool kept = false;
    pthread_mutex_lock(&lazy_lock);
    for (size_t i = 0; i < parent->nopened && !kept; i++) kept = parent->opened[i].page == page;
    if (!kept && parent->nopened == parent->opened_cap) {
        size_t cap = parent->opened_cap ? parent->opened_cap * 2 : 64;
        struct pinguin_opened *grown = realloc(parent->opened, cap * sizeof(*grown));
        if (grown) {
            parent->opened = grown;
            parent->opened_cap = cap;
        }
    }
    if (!kept && parent->nopened < parent->opened_cap) {
        unsigned char present = 1;
        void *copy = NULL;
        kept = plain && !pinguin_mm_presence((const void *)(uintptr_t)page, len, &present) && !present;
        // Read access for the copy: the parent may have had none.
        if (!kept && (copy = malloc(len)) && !pinguin_mprotect((void *)(uintptr_t)page, len, PROT_READ | PROT_WRITE)) {
            memcpy(copy, (const void *)(uintptr_t)page, len);
            kept = true;
        }
        if (kept) parent->opened[parent->nopened++] = (struct pinguin_opened){page, copy};
        else free(copy);
    }
    pthread_mutex_unlock(&lazy_lock);
    return kept;
}

// Puts back what the pages opened for a child held. Their protection follows once lazy_lock is released.
static void restore_opened(struct pinguin_proc *p) {
    size_t len = pinguin_mm_page();
    for (size_t i = 0; i < p->nopened; i++) {
        uint64_t page = p->opened[i].page;
        pinguin_watch_range_changed(page, page + len, true, 0);
        if (!pinguin_jit_pool_page(page)) pinguin_mprotect((void *)(uintptr_t)page, len, PROT_READ | PROT_WRITE);
        if (p->opened[i].copy) {
            if (memcmp((const void *)(uintptr_t)page, p->opened[i].copy, len))
                memcpy((void *)(uintptr_t)page, p->opened[i].copy, len);
        } else {
            const uint64_t *words = (const uint64_t *)(uintptr_t)page;
            size_t n = 0;
            while (n < len / 8 && !words[n]) n++;
            if (n < len / 8) memset((void *)(uintptr_t)page, 0, len);
        }
        pinguin_jit_written(page, len);
    }
}

static int host_prot(int prot) {
    return (prot & PINGUIN_PROT_READ ? PROT_READ : 0) | (prot & PINGUIN_PROT_WRITE ? PROT_WRITE : 0) |
           (prot & PINGUIN_PROT_EXEC ? PROT_EXEC : 0);
}

bool pinguin_snapshot_fault(uint64_t addr) {
    uint64_t page_size = pinguin_mm_page(), page = addr & ~(page_size - 1);
    pthread_mutex_lock(&lazy_lock);
    struct lazy_region *r = NULL;
    for (size_t i = 0; i < nlazy && !r; i++)
        if (lazy[i].start <= addr && addr < lazy[i].end) r = &lazy[i];
    if (!r) { pthread_mutex_unlock(&lazy_lock); return false; }
    struct pinguin_proc *p = r->owner;
    bool saved = false;
    for (size_t i = 0; i < p->saved.nsnapshot && !saved; i++)
        saved = p->saved.snapshot[i].start <= page && page < p->saved.snapshot[i].start + p->saved.snapshot[i].len;
    if (saved) { pthread_mutex_unlock(&lazy_lock); return false; }  // another reason, such as a watched code page
    // A page that cannot be saved must not become writable: the fault then reaches the guest as SIGSEGV.
    if (!add_saved_locked(p, page, page_size)) { pthread_mutex_unlock(&lazy_lock); return false; }
    pinguin_mprotect((void *)(uintptr_t)page, page_size, host_prot(r->prot));
    pthread_mutex_unlock(&lazy_lock);
    // A page with translated code stays read-only for code watching, which takes over the next write.
    pinguin_watch_range_changed(page, page + page_size, false, r->prot);
    return true;
}

// Opt-in until it is validated on the device: under qemu-user, which runs the PC tests, a helper of qemu itself
// crashes on the write-protected pages.
static bool lazy_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("PINGUIN_NATIVE_LAZY_FORK") && !strcmp(getenv("PINGUIN_NATIVE_LAZY_FORK"), "1");
    return enabled;
}

// Fork views (PINGUIN_NATIVE_FORK_VIEWS=1): at fork the parent's writable memory goes once into a file, and the parent and
// the child each map it privately, so each one's writes are copied on first write and stay its own. A switch for a
// reply turn moves one view out of the way and the other into place, page tables and all, without copying a byte; the
// range left behind stays mapped (MREMAP_DONTUNMAP), so no address range is ever free while the views move. FEX's code
// memory and anything that cannot be viewed keep the byte exchange.
#ifdef __linux__
#include <sys/syscall.h>
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif
static int view_file(void) { return (int)syscall(SYS_memfd_create, "pinguin-fork", 1u /* MFD_CLOEXEC */); }
static bool view_move(uint64_t from, uint64_t to, uint64_t len, bool keep_source) {
    return mremap((void *)(uintptr_t)from, len, len, MREMAP_MAYMOVE | MREMAP_FIXED | (keep_source ? MREMAP_DONTUNMAP : 0),
                  (void *)(uintptr_t)to) != MAP_FAILED;
}
#else
static int view_file(void) { return -1; }
static bool view_move(uint64_t from, uint64_t to, uint64_t len, bool keep_source) {
    (void)from; (void)to; (void)len; (void)keep_source;
    return false;
}
#endif

static bool views_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("PINGUIN_NATIVE_FORK_VIEWS");
        enabled = v && !strcmp(v, "1") && !lazy_enabled();
#ifndef __linux__
        enabled = 0;
#endif
    }
    return enabled;
}

struct pinguin_proc *pinguin_fork_turn_child(struct pinguin_proc *p) {
    if (lazy_enabled()) return NULL;  // write-protected parent pages: their faults are p's to answer
    struct pinguin_proc *found = NULL;
    int borrowers = 0;
    pthread_mutex_lock(&table_lock);
    for (struct pinguin_proc *c = p->children; c; c = c->next_child)
        if (c->frozen_parent == p) {
            found = c;
            borrowers++;
        }
    pthread_mutex_unlock(&table_lock);
    return borrowers == 1 && !found->shares_memory ? found : NULL;
}

uint64_t pinguin_fork_saved_from(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    uint64_t from = 0, page = pinguin_mm_page();
#define SAVED_FROM(s, e) do { if ((s) < end && start < (e) && (!from || (s) < from)) from = (s); } while (0)
    pthread_mutex_lock(&lazy_lock);
    for (size_t i = 0; i < p->saved.nsnapshot; i++)
        SAVED_FROM(p->saved.snapshot[i].start, p->saved.snapshot[i].start + p->saved.snapshot[i].len);
    for (size_t i = 0; i < p->saved.nuntouched; i++) SAVED_FROM(p->saved.untouched[i].start, p->saved.untouched[i].end);
    for (size_t i = 0; i < p->saved.views.n; i++) SAVED_FROM(p->saved.views.v[i].start, p->saved.views.v[i].start + p->saved.views.v[i].len);
    for (size_t i = 0; i < p->nopened; i++) SAVED_FROM(p->opened[i].page, p->opened[i].page + page);
    for (size_t i = 0; i < nlazy; i++)
        if (lazy[i].owner == p) SAVED_FROM(lazy[i].start, lazy[i].end);
    pthread_mutex_unlock(&lazy_lock);
#undef SAVED_FROM
    return from;
}

static bool reader_ready(struct pinguin_file *f);

void pinguin_fork_turn_end(pinguin_ctx *ctx, const char *what) {
    if (!ctx) return;
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    if (t->in_fork_turn) {
        pinguin_log(p, "fork: pid %d waits for child before %s", p->pid, what);
        pinguin_fork_return(ctx, true);
        return;
    }
    if (!t->turn_thread) return;
    // A thread of the turn cannot end it: it leaves the turn and parks until the child execs or exits.
    pinguin_log(p, "fork: pid %d tid %d leaves the reply turn and waits for child before %s", p->pid, t->tid, what);
    pthread_mutex_lock(&p->lock);
    t->turn_thread = false;
    pthread_cond_broadcast(&p->ended_cv);
    pthread_mutex_unlock(&p->lock);
    pinguin_proc_park(ctx);
}

bool pinguin_fork_on_turn(const struct pinguin_thread *t) {
    return t->in_fork_turn || (t->turn_thread && __atomic_load_n(&t->proc->fork_turn, __ATOMIC_ACQUIRE));
}

void pinguin_fork_turn_thread_begins(pinguin_ctx *ctx, struct pinguin_thread *t) {
    struct pinguin_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&p->lock);
    t->turn_thread = true;
    // A launcher alone at fork had no threads to stop: this one parks between turns all the same.
    if (!p->freezing && ctx->thread->in_fork_turn) {
        p->freezer = ctx->thread;
        __atomic_store_n(&p->freezing, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&p->lock);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

// Whether a thread's call is a wait, for something another thread or process does: fd waits (read, poll, select,
// epoll, accept), waits for children, futexes, sleeps, signals, SysV and POSIX message queues and semaphores. A long
// call doing work of its own (a big read of a file, fsync) is not one.
bool pinguin_thread_in_wait(const struct pinguin_thread *t) {
    if (t->fork_wait || t->waiting) return true;
    switch (__atomic_load_n(&t->in_syscall, __ATOMIC_RELAXED) - 1) {
    case 98: case 449:                       // futex, futex_waitv
    case 101: case 115:                      // nanosleep, clock_nanosleep
    case 95: case 260:                       // waitid, wait4
    case 133: case 137:                      // rt_sigsuspend, rt_sigtimedwait
    case 182: case 183:                      // mq_timedsend, mq_timedreceive
    case 188: case 189: case 192: case 193:  // msgrcv, msgsnd, semtimedop, semop
        return true;
    default:
        return false;
    }
}

// The forking thread's blocking wait gives the turn back, unless another of its threads can still run: that one may be
// what the forking thread waits for (a GL driver's thread, a launcher's IO thread). One in a wait for 20 ms since its
// run of waits began or it woke for this turn is taken as blocked; one still parked is waking for the turn. Busy threads keep
// the turn 100 ms at a time: the child then gets it and lends it back as soon as it waits for the parent again, so a
// thread busy for good (a game's render loop) neither stalls the child nor is starved by it.
bool pinguin_fork_turn_may_yield(pinguin_ctx *ctx) {
    struct pinguin_thread *f = ctx->thread;
    struct pinguin_proc *p = f->proc;
    if (!f->in_fork_turn) return true;
    uint64_t now = now_ns();
    bool busy = false;
    pthread_mutex_lock(&p->lock);
    if (!p->turn_reply_ready)
        for (struct pinguin_thread *t = p->threads; t && !busy; t = t->next) {
            if (t == f || !t->turn_thread) continue;
            uint64_t since = t->wait_since_ns > t->turn_woke_ns ? t->wait_since_ns : t->turn_woke_ns;
            busy = t->parked || !pinguin_thread_in_wait(t) || since >= now || now - since < 20000000u;
        }
    pthread_mutex_unlock(&p->lock);
    if (!busy) {
        f->turn_hold_since = 0;
        return true;
    }
    if (!f->turn_hold_since) f->turn_hold_since = now;
    if (now - f->turn_hold_since < 100000000u) return false;
    if (!p->reported_busy_turn) {
        pinguin_log(p, "fork: pid %d lends its child a turn while its other threads still run", p->pid);
        p->reported_busy_turn = true;
    }
    f->turn_hold_since = 0;
    p->turn_note.wake_ns = now;  // back at the child's next wait
    return true;
}

void pinguin_fork_turn_note_reply(pinguin_ctx *ctx) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (!__atomic_load_n(&p->fork_turn, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&p->lock);
    bool look = p->fork_turn && !p->turn_reply_ready;
    uint64_t seq = p->turn_seq;
    pthread_mutex_unlock(&p->lock);
    if (!look) return;
    bool ready = false;
    for (const struct pinguin_fork_reader *r = p->fork_readers; r && !ready; r = r->next) ready = reader_ready(r->file);
    if (!ready) return;
    // Only in the turn it looked in: the forking thread may have answered and given that turn back meanwhile, and a
    // note left over would end the next turn before its reply.
    pthread_mutex_lock(&p->lock);
    if (p->fork_turn && p->turn_seq == seq) p->turn_reply_ready = true;
    pthread_mutex_unlock(&p->lock);
}

void pinguin_fork_yield_until(pinguin_ctx *ctx, uint64_t wake_ns) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (wake_ns && (!p->turn_note.wake_ns || wake_ns < p->turn_note.wake_ns)) p->turn_note.wake_ns = wake_ns;
    pinguin_fork_return(ctx, false);
}

// Whether p still has threads started in its turn.
static bool has_turn_threads(struct pinguin_proc *p) {
    bool any = false;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t && !any; t = t->next) any = t->turn_thread;
    pthread_mutex_unlock(&p->lock);
    return any;
}

// A sibling forked during a turn runs on the parent's pages as the first child does: the threads of the turn stop
// for its run, or they would write into its image, and go on once it execs or exits.
static void pause_turn_threads(struct pinguin_proc *p) {
    if (!has_turn_threads(p)) return;
    pthread_mutex_lock(&p->lock);
    p->turn_paused = true;
    pthread_mutex_unlock(&p->lock);
    pinguin_request_exits(p);
    pthread_mutex_lock(&p->lock);
    int64_t since = now_ms();
    while (p->parked < p->nthreads - 1 && !p->exiting) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        pthread_cond_timedwait(&p->ended_cv, &p->lock, &until);
        if (now_ms() - since > 2000 && !p->reported_threaded_turn) {
            pinguin_log(p, "fork: pid %d waits for %d of its threads to stop before its second child runs", p->pid,
                        p->nthreads - 1 - p->parked);
            p->reported_threaded_turn = true;
        }
    }
    pthread_mutex_unlock(&p->lock);
}

static void resume_turn_threads(struct pinguin_proc *p) {
    pthread_mutex_lock(&p->lock);
    if (p->turn_paused) {
        p->turn_paused = false;
        pthread_cond_broadcast(&p->ended_cv);
    }
    pthread_mutex_unlock(&p->lock);
}

// Whether fork copies this mapping at once, and so needs that much memory for it.
static bool copied_at_once(const struct pinguin_mapping *m, uint64_t sp) {
    bool stack = m->start <= sp && sp < m->end;
    // FEX's code memory is never made read-only: where it is written on iOS, where it also runs on Linux.
    return !lazy_enabled() || stack || m->pool || m->end - m->start <= EAGER_LIMIT;
}

static bool private_writable(const struct pinguin_mapping *m) {
    return (m->prot & PINGUIN_PROT_WRITE) && !(m->flags & PINGUIN_MAP_SHARED);
}

enum { PRESENCE_PAGES = 4096 };

// Calls `each` with every run of [start, end) whose pages hold something; false where the host cannot tell or `each`
// fails. A reservation of gigabytes that was never written (FEX and Java make them) has no such run.
static bool present_runs_both(uint64_t start, uint64_t end, const char *shadow,
                              bool (*each)(void *, uint64_t, uint64_t), void *context) {
    uint64_t page = pinguin_mm_page();
    unsigned char present[PRESENCE_PAGES];
    // The host answers for whole pages of its own, and a guest range can begin and end inside one (4 KiB in 16): ask
    // about the pages around it and hand on only what lies within.
    uint64_t base = start & ~(page - 1), limit = (end + page - 1) & ~(page - 1);
    for (uint64_t at = base; at < limit; at += PRESENCE_PAGES * page) {
        size_t n = (limit - at) / page < PRESENCE_PAGES ? (limit - at) / page : PRESENCE_PAGES;
        if (pinguin_mm_presence((const void *)(uintptr_t)at, n * page, present)) {
            if (!shadow) return false;
            memset(present, 1, n);
        }
        if (shadow) {
            unsigned char other[PRESENCE_PAGES];
            if (pinguin_host_page_presence(shadow + (at - base), n * page, other)) memset(other, 1, n);
            for (size_t i = 0; i < n; i++) present[i] |= other[i];
        }
        for (size_t i = 0, j; i < n; i = j + 1) {
            for (j = i; j < n && present[j]; j++) {}
            if (j == i) continue;
            uint64_t from = at + i * page, to = at + j * page;
            if (!each(context, from > start ? from : start, to < end ? to : end)) return false;
        }
    }
    return true;
}

static bool present_runs(uint64_t start, uint64_t end, bool (*each)(void *, uint64_t, uint64_t), void *context) {
    return present_runs_both(start, end, NULL, each, context);
}

// During a reply the first child's saved bytes stay put until the sibling has
// execed or exited. Its snapshot is only ever read for restoration (allow_turn
// is false). Reuse identical ranges there, never a pointer into live guest memory.
struct snapshot_plan {
    struct pinguin_proc *p;
    const struct pinguin_fork_image *outer;
    size_t next;
    uint64_t need, reused;
};

static bool plan_run(void *data, uint64_t start, uint64_t end) {
    struct snapshot_plan *plan = data;
    const struct pinguin_fork_image *outer = plan->outer;
    while (start < end) {
        size_t len = end - start;
        void *copy = NULL;
        // Eager snapshots follow the address order of the non-overlapping maps.
        while (outer && plan->next < outer->nsnapshot) {
            const struct pinguin_snapshot *s = &outer->snapshot[plan->next];
            if (s->start + s->len <= start) { plan->next++; continue; }
            if (s->start > start) {
                if (s->start < end) len = s->start - start;
                break;
            }
            size_t offset = start - s->start;
            if (len > s->len - offset) len = s->len - offset;
            // Keep a changed word in a large heap from forcing a copy of the entire run.
            if (len > 64 * 1024) len = 64 * 1024;
            char *saved = (char *)s->copy + offset;
            if (!memcmp(saved, (const void *)(uintptr_t)start, len)) copy = saved;
            break;
        }
        if (!append_snapshot(plan->p, start, len, copy)) return false;
        if (copy) plan->reused += len;
        else plan->need += len;
        start += len;
    }
    return true;
}

static bool add_untouched(struct pinguin_proc *p, uint64_t start, uint64_t end) {
    if (p->saved.nuntouched == p->saved.untouched_cap) {
        size_t cap = p->saved.untouched_cap ? p->saved.untouched_cap * 2 : 64;
        struct pinguin_untouched *grown = realloc(p->saved.untouched, cap * sizeof(*grown));
        if (!grown) return false;
        p->saved.untouched = grown;
        p->saved.untouched_cap = cap;
    }
    p->saved.untouched[p->saved.nuntouched++] = (struct pinguin_untouched){start, end, NULL};
    return true;
}

// Whether only the pages holding something need saving: anonymous memory, whose other pages read as zero.
static bool sparse(const struct pinguin_mapping *m) { return (m->flags & PINGUIN_MAP_ANONYMOUS) && (m->prot & PINGUIN_PROT_READ); }

static bool view_fits(const struct pinguin_mapping *m) {
    return private_writable(m) && (m->prot & PINGUIN_PROT_READ) && !m->pool && !m->sysv &&
           !pinguin_filemem_backs(m->start, m->end - m->start);
}

struct view_copy { int fd; uint64_t start, off, copied; };

static bool put_run(void *context, uint64_t start, uint64_t end) {
    struct view_copy *c = context;
    for (uint64_t at = start; at < end;) {
        ssize_t n = pwrite(c->fd, (const void *)(uintptr_t)at, end - at, (off_t)(c->off + (at - c->start)));
        if (n <= 0) return false;
        at += (uint64_t)n;
        c->copied += (uint64_t)n;
    }
    return true;
}

// Puts m in the file and gives the parent and the child a view of it each, the child's in place (caller holds p->lock).
static bool add_view(struct pinguin_proc *p, struct pinguin_mapping *m) {
    struct pinguin_fork_views *v = &p->saved.views;
    uint64_t len = m->end - m->start;
    int prot = host_prot(m->prot);
    if (!v->open) {
        v->fd = view_file();
        if (v->fd < 0) return false;
        v->open = true;
    }
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 64;
        struct pinguin_fork_view *grown = realloc(v->v, cap * sizeof(*grown));
        if (!grown) return false;
        v->v = grown;
        v->cap = cap;
    }
    struct view_copy c = {v->fd, m->start, v->size, 0};
    if (ftruncate(v->fd, (off_t)(v->size + len))) return false;
    // Anonymous memory: only the pages holding something (a reservation of gigabytes costs nothing). A range held as
    // a view before is a private mapping of a file, whose absent pages may hold data: all of it.
    bool ok = sparse(m) && !m->viewed && present_runs(m->start, m->end, put_run, &c);
    if (!ok) {
        c.copied = 0;
        ok = put_run(&c, m->start, m->end);
    }
    void *parent_at = ok ? mmap(NULL, len, prot, MAP_PRIVATE, v->fd, (off_t)v->size) : MAP_FAILED;
    void *child_at = parent_at != MAP_FAILED ? mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)
                                             : MAP_FAILED;
    if (child_at == MAP_FAILED) {
        if (parent_at != MAP_FAILED) munmap(parent_at, len);
        return false;
    }
    pinguin_watch_forget_range(m->start, m->end);
    if (mmap((void *)(uintptr_t)m->start, len, prot, MAP_PRIVATE | MAP_FIXED, v->fd, (off_t)v->size) == MAP_FAILED) {
        // MAP_FIXED may have taken the old mapping already: what it held is in the parent's view.
        pinguin_log(p, "fork: pid %d cannot map a view at 0x%llx (%d)", p->pid, (unsigned long long)m->start, errno);
        if (!view_move((uint64_t)(uintptr_t)parent_at, m->start, len, false)) abort();
        munmap(child_at, len);
        return false;
    }
    v->v[v->n++] = (struct pinguin_fork_view){m->start, len, (uint64_t)(uintptr_t)parent_at, (uint64_t)(uintptr_t)child_at};
    v->size += len;
    v->copied += c.copied;
    v->child_live = true;
    m->viewed = true;
    return true;
}

// Moves the child's views out and the parent's in, or the other way. A move that fails halfway would leave a process
// on memory that is not its own: the layer stops there.
static void switch_views(struct pinguin_proc *p) {
    struct pinguin_fork_views *v = &p->saved.views;
    bool to_parent = v->child_live;
    for (size_t i = 0; i < v->n; i++) {
        const struct pinguin_fork_view *w = &v->v[i];
        p->swap_retired += pinguin_watch_forget_range(w->start, w->start + w->len);
        uint64_t out = to_parent ? w->child_at : w->parent_at, in = to_parent ? w->parent_at : w->child_at;
        if (!view_move(w->start, out, w->len, true) || !view_move(in, w->start, w->len, true)) {
            pinguin_log(p, "fork: pid %d: moving the views of 0x%llx-0x%llx failed (%d)", p->pid,
                        (unsigned long long)w->start, (unsigned long long)(w->start + w->len), errno);
            abort();
        }
    }
    v->child_live = !to_parent;
    p->swap_view_moves += 2 * v->n;
}

// The child no longer runs on the parent's memory: the parent's views go back in place for good, the rest goes.
static void end_views(struct pinguin_proc *p) {
    struct pinguin_fork_views *v = &p->saved.views;
    for (size_t i = 0; i < v->n; i++) {
        const struct pinguin_fork_view *w = &v->v[i];
        if (v->child_live) {
            pinguin_watch_forget_range(w->start, w->start + w->len);
            if (!view_move(w->parent_at, w->start, w->len, false)) {
                pinguin_log(p, "fork: pid %d: putting back 0x%llx-0x%llx failed (%d)", p->pid,
                            (unsigned long long)w->start, (unsigned long long)(w->start + w->len), errno);
                abort();
            }
        } else munmap((void *)(uintptr_t)w->parent_at, w->len);
        munmap((void *)(uintptr_t)w->child_at, w->len);
    }
    if (v->open) close(v->fd);
    free(v->v);
    memset(v, 0, sizeof(*v));
}

static bool snapshot_parent(struct pinguin_proc *p, uint64_t sp, const struct pinguin_fork_image *outer) {
    int64_t began = now_ms();
    pthread_mutex_lock(&p->lock);
    pthread_mutex_lock(&lazy_lock);
    p->saved.nsnapshot = p->saved.nuntouched = 0;
    struct snapshot_plan plan = {.p = p, .outer = outer};
    bool ok = true, views = views_enabled() && !outer;
    for (size_t i = 0; ok && i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (!private_writable(m)) continue;
        if (views && view_fits(m) && add_view(p, &p->maps[i])) continue;
        if (!copied_at_once(m, sp) && nlazy < MAX_LAZY) {
            lazy[nlazy++] = (struct lazy_region){m->start, m->end, m->prot, p};
            pinguin_mprotect((void *)(uintptr_t)m->start, m->end - m->start, host_prot(m->prot & ~PINGUIN_PROT_WRITE));
            continue;
        }
        if (sparse(m)) {
            struct snapshot_plan before = plan;
            size_t count = p->saved.nsnapshot;
            if (present_runs(m->start, m->end, plan_run, &plan)) {
                ok = add_untouched(p, m->start, m->end);
                continue;
            }
            // If presence became unavailable halfway through, plan the entire map instead.
            plan = before;
            p->saved.nsnapshot = count;
        }
        ok = plan_run(&plan, m->start, m->end);
    }

    // Only new storage competes with the app for headroom. Check before allocating any copies.
    uint64_t available = pinguin_host_memory_available();
    if (ok && plan.need + FORK_MARGIN > available) {
        pinguin_log(p, "pid %d: fork refused: it would copy %llu MiB with %llu MiB of memory left", p->pid,
                    (unsigned long long)(plan.need >> 20), (unsigned long long)(available >> 20));
        ok = false;
    } else if (ok && plan.reused >= (1u << 20)) {
        pinguin_log(p, "pid %d: sibling fork reuses %llu MiB and copies %llu MiB", p->pid,
                    (unsigned long long)(plan.reused >> 20), (unsigned long long)(plan.need >> 20));
    } else if (ok && plan.need >= (256u << 20) && available != UINT64_MAX) {
        pinguin_log(p, "pid %d: fork copies %llu MiB with %llu MiB of memory left", p->pid,
                    (unsigned long long)(plan.need >> 20), (unsigned long long)(available >> 20));
    }
    for (size_t i = 0; ok && i < p->saved.nsnapshot; i++) {
        struct pinguin_snapshot *s = &p->saved.snapshot[i];
        if (!s->borrowed) ok = copy_snapshot(s);
    }
    pthread_mutex_unlock(&lazy_lock);
    pthread_mutex_unlock(&p->lock);
    p->saved.snapshot_ms = now_ms() - began;
    if (p->saved.views.n)
        pinguin_log(p, "fork: pid %d holds %zu ranges as views, %llu MiB written into their file, in %lld ms", p->pid,
                    p->saved.views.n, (unsigned long long)(p->saved.views.copied >> 20), (long long)p->saved.snapshot_ms);
    return ok;
}

// Copies a saved range back, page by page, writing only the pages that changed. Writing all of them made every page
// of the parent's writable memory dirty after each fork, file-backed data included, which counts against the app's
// memory on iOS, and retired every translation made from them. A page that changed and holds translated code is
// write-protected: it is opened first (retiring its translations), so the copy does not fault (on iOS the fault
// handler then waited for lazy_lock, held by the caller, and every later fault in the app queued behind it, which
// froze Steam).
static uint64_t copy_back(struct pinguin_proc *owner, const struct pinguin_snapshot *s, bool exchange) {
    uint64_t page = pinguin_mm_page(), written = 0;
    for (uint64_t at = s->start, n; at < s->start + s->len; at += n) {
        uint64_t host = at & ~(page - 1);
        n = host + page - at;
        if (n > s->start + s->len - at) n = s->start + s->len - at;
        char *saved = (char *)s->copy + (at - s->start);
        if (exchange) owner->swap_compared += n;
        if (!memcmp((const void *)(uintptr_t)at, saved, n)) continue;
        if (exchange) owner->swap_moved += n;
        // The child performs both exchanges. Invalidation from its context would skip borrowed pages, even
        // though the bytes behind their translations are about to change.
        pinguin_watch_range_changed_in(owner, host, host + page, true, 0);
        if (!pinguin_jit_pool_page(host)) pinguin_mprotect((void *)(uintptr_t)host, page, PROT_READ | PROT_WRITE);
        if (exchange) {
            char tmp[4096];
            for (size_t i = 0; i < n; i += sizeof(tmp)) {
                char *live = (char *)(uintptr_t)at + i;
                size_t len = n - i < sizeof(tmp) ? n - i : sizeof(tmp);
                memcpy(tmp, live, len);
                memcpy(live, saved + i, len);
                memcpy(saved + i, tmp, len);
            }
        } else memcpy((void *)(uintptr_t)at, saved, n);
        pinguin_jit_written(at, n);  // FEX's code the child changed (block links): not run from the instruction cache
        written += n;
    }
    return written;
}

// Zeroes the pages of a sparse range that hold something now and were empty when it was saved. The snapshot's runs are
// in order of address within each range, as they were saved.
struct zeroing {
    struct pinguin_proc *owner;
    const struct pinguin_snapshot *saved;
    size_t n, next;
    uint64_t zeroed, base;
    char *shadow;
    bool exchange;
};

static bool zero_run(void *context, uint64_t start, uint64_t end) {
    struct zeroing *z = context;
    uint64_t page = pinguin_mm_page();
    for (uint64_t at = start, n; at < end; at += n) {
        uint64_t host = at & ~(page - 1);
        n = host + page - at < end - at ? host + page - at : end - at;
        while (z->next < z->n && z->saved[z->next].start + z->saved[z->next].len <= at) z->next++;
        if (z->next < z->n && z->saved[z->next].start <= at) continue;  // saved: copy_back restores it
        if (z->shadow) {
            struct pinguin_snapshot hole = {at, n, z->shadow + (at - z->base)};
            z->zeroed += copy_back(z->owner, &hole, z->exchange);
            continue;
        }
        const uint64_t *words = (const uint64_t *)(uintptr_t)at;
        size_t i = 0;
        while (i < n / 8 && !words[i]) i++;
        if (i == n / 8) continue;
        pinguin_watch_range_changed(host, host + page, true, 0);
        if (!pinguin_jit_pool_page(host)) pinguin_mprotect((void *)(uintptr_t)host, page, PROT_READ | PROT_WRITE);
        memset((void *)(uintptr_t)at, 0, n);
        pinguin_jit_written(at, n);
        z->zeroed += n;
    }
    return true;
}

static void zero_what_was_empty(struct pinguin_proc *p, bool exchange) {
    size_t next = 0;
    for (size_t r = 0; r < p->saved.nuntouched; r++) {
        const struct pinguin_untouched *range = &p->saved.untouched[r];
        while (next < p->saved.nsnapshot && p->saved.snapshot[next].start < range->start) next++;
        size_t first = next;
        while (next < p->saved.nsnapshot && p->saved.snapshot[next].start < range->end) next++;
        struct zeroing z = {.owner = p, .saved = p->saved.snapshot ? p->saved.snapshot + first : NULL, .n = next - first,
                           .base = range->start & ~(pinguin_mm_page() - 1), .shadow = range->shadow, .exchange = exchange};
        present_runs_both(range->start, range->end, range->shadow, zero_run, &z);
        next = first;  // the ranges are searched from where this one's runs began
    }
}

static void restore_parent(struct pinguin_proc *p, bool restore_data) {
    uint64_t saved = 0, written = 0;
    int64_t began = now_ms();
    if (p->saved.views.n || p->saved.views.open) end_views(p);
    pthread_mutex_lock(&lazy_lock);
    // Writable again first, so the saved pages can be copied back.
    for (size_t i = 0; i < nlazy; i++)
        if (lazy[i].owner == p) pinguin_mprotect((void *)(uintptr_t)lazy[i].start, lazy[i].end - lazy[i].start, host_prot(lazy[i].prot));
    if (restore_data) {
        // First the pages a child had opened: what follows restores the parent's writable parts more precisely.
        restore_opened(p);
        zero_what_was_empty(p, false);
    }
    for (size_t i = 0; i < p->saved.nsnapshot; i++) {
        if (restore_data) {
            saved += p->saved.snapshot[i].len;
            written += copy_back(p, &p->saved.snapshot[i], false);
        }
        if (!p->saved.snapshot[i].borrowed) free(p->saved.snapshot[i].copy);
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
        pinguin_mm_reprotect(p, p->opened[i].page);
        free(p->opened[i].copy);
    }
    free(p->opened);
    p->opened = NULL;
    p->nopened = p->opened_cap = 0;
    if (saved >= (64u << 20))
        pinguin_log(p, "pid %d: fork saved %llu MiB of the parent in %lld ms and wrote %llu MiB back in %lld ms", p->pid,
               (unsigned long long)(saved >> 20), (long long)p->saved.snapshot_ms, (unsigned long long)(written >> 20),
               (long long)(now_ms() - began));
    // Pages with translated code go back to read-only for code watching.
    for (size_t i = 0; i < nmine; i++) pinguin_watch_range_changed(mine[i].start, mine[i].end, false, mine[i].prot);
    free(mine);
    for (size_t i = 0; i < p->saved.nuntouched; i++) {
        struct pinguin_untouched *u = &p->saved.untouched[i];
        uint64_t mask = pinguin_mm_page() - 1;
        if (u->shadow) munmap(u->shadow, ((u->end + mask) & ~mask) - (u->start & ~mask));
    }
    free(p->saved.snapshot);
    free(p->saved.untouched);
    p->saved.snapshot = NULL;
    p->saved.untouched = NULL;
    p->saved.nsnapshot = p->saved.snapshot_cap = p->saved.nuntouched = p->saved.untouched_cap = 0;
}

// A sparse mapping can acquire new pages on either turn. Reserve zero-filled space before switching, so giving the
// child its memory back cannot fail partway through. Only pages written since fork need physical storage here.
static bool prepare_turn(struct pinguin_proc *p) {
    uint64_t page = pinguin_mm_page(), mask = page - 1;
    size_t next = 0;
    for (size_t i = 0; i < p->saved.nuntouched; i++) {
        struct pinguin_untouched *u = &p->saved.untouched[i];
        if (u->shadow) continue;
        while (next < p->saved.nsnapshot && p->saved.snapshot[next].start < u->start) next++;
        if (next < p->saved.nsnapshot && p->saved.snapshot[next].start == u->start &&
            p->saved.snapshot[next].len == u->end - u->start) continue;
        size_t len = ((u->end + mask) & ~mask) - (u->start & ~mask);
        size_t extra = page > (uint64_t)getpagesize() ? page : 0;
        char *area = mmap(NULL, len + extra, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (area == MAP_FAILED) return false;
        size_t prefix = (-(uintptr_t)area) & mask;
        u->shadow = area + prefix;
        if (prefix) munmap(area, prefix);
        if (extra > prefix) munmap(u->shadow + len, extra - prefix);
    }
    return true;
}

static void exchange_images(struct pinguin_proc *p) {
    uint64_t began = now_ns();
    if (p->saved.views.n) switch_views(p);
    zero_what_was_empty(p, true);
    for (size_t i = 0; i < p->saved.nsnapshot; i++) copy_back(p, &p->saved.snapshot[i], true);
    p->swap_count++;
    p->swap_ns += now_ns() - began;
}

bool pinguin_fork_has_writer(struct pinguin_proc *p, const struct pinguin_file *reader) {
    if (!p) return false;
    // A connection its server has not accepted yet: no file holds the other end, and the holder of the listening
    // socket will. Read before the files, so a connection accepted meanwhile is found in one place or the other.
    // Taken for nobody's, a launcher's X11 connection made just before it gave its turn back was never watched, and
    // the X server's reply stayed unread (a launch test's 64-bit relay cases on GitHub's runners, 1 in 20).
    const struct pinguin_unix_name *pending =
        reader->kind == PINGUIN_FILE_PIPE_READ ? NULL : pinguin_net_pending_at(reader);
    bool found = false;
    pthread_mutex_lock(&p->fds->lock);
    for (int i = 0; i < PINGUIN_MAX_FDS && !found; i++) {
        struct pinguin_file *f = p->fds->files[i];
        if (!f) continue;
        if (reader->kind == PINGUIN_FILE_PIPE_READ)
            found = f->kind == PINGUIN_FILE_PIPE_WRITE && f->pipe == reader->pipe;
        else
            found = reader->unix_peer && ((f->unix_peer == reader->unix_peer && f->unix_side != reader->unix_side) ||
                                          (pending && f->unix_name == pending));
    }
    pthread_mutex_unlock(&p->fds->lock);
    return found;
}

// A launcher may have to tell a third process to send on an inherited control channel.
// The parent holds the same end here, so its suspension alone doesn't prove a deadlock.
// After the initial exchange a child can switch from the startup pipe to a stream
// the launcher must activate through a different process. Leave ordinary streams
// alone before that exchange.
bool pinguin_fork_can_relay(struct pinguin_proc *child, const struct pinguin_file *reader) {
    struct pinguin_proc *p = child->frozen_parent;
    if (!p || !reader->unix_peer || (!reader->unix_packet && !child->gave_turn)) return false;
    pthread_mutex_lock(&p->fds->lock);
    bool inherited = false;
    for (int i = 0; i < PINGUIN_MAX_FDS && !inherited; i++) inherited = p->fds->files[i] == reader;
    pthread_mutex_unlock(&p->fds->lock);
    return inherited;
}

static void note_turn_thread_waits(struct pinguin_proc *p);

static bool exchange_for_reply(struct pinguin_proc *c, const struct pinguin_fork_reader *readers) {
    struct pinguin_proc *p = c->frozen_parent;
    if (!p) return false;
    pthread_mutex_lock(&p->lock);
    bool ok = p->allow_turn && !p->nopened && p->parked == p->nthreads - 1 && !p->exiting;
    if (!ok && (!c->gave_turn || (c->parked && !c->reported_threaded_turn)))
        pinguin_log(p, "fork: pid %d cannot resume pid %d (allowed %d, opened %zu, parked %d of %d)",
                    c->pid, p->pid, p->allow_turn, p->nopened, p->parked, p->nthreads - 1);
    pthread_mutex_unlock(&p->lock);
    if (!ok) return false;
    if (!prepare_turn(p)) {
        pinguin_log(p, "fork: cannot reserve sparse pages for pid %d", c->pid);
        return false;
    }
    if (!c->gave_turn) {
        c->gave_turn = true;
        pinguin_log(p, "fork: pid %d lets parent %d run for a reply", c->pid, p->pid);
    }
    exchange_images(p);
    pinguin_thread_running(-1);
    pthread_mutex_lock(&p->lock);
    memset(&p->turn_note, 0, sizeof(p->turn_note));  // noted again as this turn ends
    p->fork_readers = readers;
    p->fork_turn = true;
    pthread_cond_broadcast(&p->ended_cv);
    // The turn is over once the threads the parent started in it are parked as well: they would write into the
    // child's image after the swap.
    int64_t ended = 0;
    while (p->fork_turn || p->parked < p->nthreads - 1) {
        if (!p->fork_turn && !ended) ended = now_ms();
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        pthread_cond_timedwait(&p->ended_cv, &p->lock, &until);
        if (ended && now_ms() - ended > 2000 && !p->reported_threaded_turn) {
            pinguin_log(p, "fork: pid %d waits for %d of its threads to stop after a reply turn", p->pid,
                        p->nthreads - 1 - p->parked);
            p->reported_threaded_turn = true;
        }
    }
    pthread_mutex_unlock(&p->lock);
    note_turn_thread_waits(p);
    pthread_mutex_lock(&p->lock);
    p->fork_readers = NULL;
    pthread_mutex_unlock(&p->lock);
    pinguin_thread_running(1);
    exchange_images(p);
    return true;
}

static bool handoff(pinguin_ctx *ctx, struct pinguin_fork_reader *readers) {
    struct pinguin_proc *c = ctx->thread->proc;
    if (!c->frozen_parent || c->shares_memory || lazy_enabled()) return false;
    if (!c->frozen_parent->allow_turn) return false;  // a sibling forked in a turn, or a parent waiting for exec or exit
    pthread_mutex_lock(&c->lock);
    bool multiple = c->nthreads > 1;
    bool allowed = !c->exiting && !c->freezing;
    pthread_mutex_unlock(&c->lock);
    // A renderer may start threads before or after its startup exchange. Keep every other thread parked until both
    // exchanges finish, on the first turn as on later ones.
    if (!allowed || (multiple && !freeze_others(ctx))) return false;
    bool switched = exchange_for_reply(c, readers);
    if (multiple) {
        if (switched && !c->reported_threaded_turn)
            pinguin_log(c, "fork: pid %d resumed after a reply turn, parked threads %d", c->pid, c->parked);
        c->reported_threaded_turn = true;
        thaw_others(c);
    }
    return switched;
}

bool pinguin_fork_read(pinguin_ctx *ctx, struct pinguin_file *reader) {
    struct pinguin_fork_reader single = {.file = reader, .waiter = ctx->thread};
    return handoff(ctx, &single);
}

// The child's blocking read owns the waiter for the whole turn. Give it
// its memory back promptly if it needs to deliver a signal.
bool pinguin_fork_wait_interrupted(struct pinguin_thread *t) {
    if (__atomic_load_n(&t->proc->exiting, __ATOMIC_ACQUIRE)) return true;
    uint64_t pending = __atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) |
                       __atomic_load_n(&t->proc->pending, __ATOMIC_ACQUIRE);
    return (pending & ~t->sigmask) != 0;
}

void pinguin_fork_watch(struct pinguin_proc *p, int fd, bool parent_only, struct pinguin_fork_reader **list) {
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return;
    if ((f->kind == PINGUIN_FILE_PIPE_READ || f->unix_peer) &&
        (!parent_only || pinguin_fork_has_writer(p->frozen_parent, f) || pinguin_fork_can_relay(p, f))) {
        struct pinguin_fork_reader *r = malloc(sizeof(*r));
        if (r) {
            *r = (struct pinguin_fork_reader){.file = f, .next = *list, .fd = fd};
            *list = r;
            return;
        }
    }
    pinguin_file_unref(f);
}

static void free_readers(struct pinguin_fork_reader *list) {
    while (list) {
        struct pinguin_fork_reader *next = list->next;
        pinguin_file_unref(list->file);
        free(list);
        list = next;
    }
}

static bool reader_ready(struct pinguin_file *f) {
    if (f->kind == PINGUIN_FILE_PIPE_READ) return pinguin_pipe_poll(f->pipe, false);
    struct pollfd fd = {f->host_fd, POLLIN, 0};
    return poll(&fd, 1, 0) > 0;
}

struct poll_peer {
    struct pinguin_proc *child;
    struct pinguin_fork_reader *list;
    int pid;
};

static void find_poll_peer(struct pinguin_proc *q, void *arg) {
    struct poll_peer *probe = arg;
    if (probe->pid || q == probe->child || q == probe->child->frozen_parent ||
        q->state != PINGUIN_PROC_RUNNING || !q->fds) return;
    for (struct pinguin_fork_reader *r = probe->list; r; r = r->next)
        if (pinguin_fork_has_writer(q, r->file)) { probe->pid = q->pid; break; }
}

static int independent_writer(struct pinguin_proc *child, struct pinguin_fork_reader *list) {
    struct poll_peer probe = {child, list, 0};
    pinguin_procs_for_each(find_poll_peer, &probe);
    return probe.pid;
}

static bool live_poll_peer(pinguin_ctx *ctx, struct pinguin_fork_reader *list) {
    if (!list) return false;
    struct pinguin_thread *t = ctx->thread;
    int pid = independent_writer(t->proc, list);
    if (pid && !t->reported_poll_peer) {
        pinguin_log(t->proc, "fork: pid %d tid %d can receive from pid %d while parent %d is frozen",
                    t->proc->pid, t->tid, pid, t->proc->frozen_parent->pid);
        t->reported_poll_peer = true;
    }
    // A peer can write or close its end just before the scan.
    bool ready = pid != 0;
    for (struct pinguin_fork_reader *r = list; r && !ready; r = r->next) ready = reader_ready(r->file);
    free_readers(list);
    return ready;
}

// A worker blocked in read gives the parent one turn per request. The
// parent may first need a round trip to a server (e.g. XSync). Yielding
// at the first empty poll would strand the reply on the parent's socket.
static bool waiting_for_server(struct pinguin_thread *t, const struct pinguin_fork_reader *r,
                               pinguin_poll_readers readers, void *arg) {
    // Recheck the independent writer at the usual deadlock deadline. Poll
    // itself still checks readiness, timeouts and signals on every slice.
    int64_t now = now_ms();
    if (t->blocked_since && now - t->blocked_since < FORK_WAIT_MS) return true;
    if (!pinguin_fork_has_writer(t->proc, r->file)) return false;
    struct pinguin_fork_reader *list = readers(t->proc, arg, false);
    int pid = list && !list->next && list->file->unix_peer && list->file->unix_peer != r->file->unix_peer ?
              independent_writer(r->waiter->proc, list) : 0;
    free_readers(list);
    if (pid) t->blocked_since = now;
    if (pid && !t->reported_turn_server) {
        pinguin_log(t->proc, "fork: pid %d tid %d waits in its reply turn for pid %d while pid %d waits for it",
                    t->proc->pid, t->tid, pid, r->waiter->proc->pid);
        t->reported_turn_server = true;
    }
    return pid != 0;
}

void pinguin_fork_wait_begin(struct pinguin_fork_wait *w, pinguin_ctx *ctx, struct pinguin_file *reader) {
    *w = (struct pinguin_fork_wait){.thread = ctx ? ctx->thread : NULL, .reader = reader};
    if (!w->thread) return;
    w->outer = w->thread->fork_wait;
    w->thread->fork_wait = w;
}

void pinguin_fork_wait_end(struct pinguin_fork_wait *w) {
    if (w->thread) w->thread->fork_wait = w->outer;
}

// Whether the borrowing child holds a writer of one of these: only the child, run again, can answer them.
static bool fed_by_child(struct pinguin_proc *p, const struct pinguin_fork_reader *list) {
    struct pinguin_proc *child = pinguin_fork_turn_child(p);
    for (; child && list; list = list->next)
        if (pinguin_fork_has_writer(child, list->file)) return true;
    return false;
}

// Same pipe, or the same socket connection, as one of the child's own readers.
static bool shares_channel(const struct pinguin_fork_reader *list, const struct pinguin_file *f) {
    for (; list; list = list->next) {
        const struct pinguin_file *c = list->file;
        if (c == f) return true;
        if (f->kind == PINGUIN_FILE_PIPE_READ ? c->kind == PINGUIN_FILE_PIPE_READ && c->pipe == f->pipe
                                              : f->unix_peer && c->unix_peer == f->unix_peer)
            return true;
    }
    return false;
}

// The parent gives the turn back while it waits on fds of its own (a launcher opening an X11 connection, say).
// Note those another process can still answer, in the child's wait, so the child lends the parent a turn once
// one is readable; the child itself keeps running and serves its own fds and signals meanwhile. True when one of
// them became readable during the scan: the parent's wait should look again (twice a turn at most) instead. Past
// that, a stream readable during the scan is noted too, and the child lends the turn back at once: skipped, it was
// never looked at again, and a child waiting for a process that itself waited for the parent kept the parent
// frozen with the reply in hand (a launch test's relay cases on GitHub's runners: the parent in ppoll with an X
// server's 2596 bytes ready, its worker waiting for a relay that waited for the parent). A stream of an EPOLLET
// interest is not: its wait may not see what is already there, and the turn would go back and forth.
static bool note_parent_waits(struct pinguin_proc *p, struct pinguin_fork_reader *mine) {
    const struct pinguin_fork_reader *r = p->fork_readers;
    struct pinguin_proc *child = pinguin_fork_turn_child(p);
    if (!child) return false;
    static int scan_us = -1;  // PINGUIN_TEST_TURN_SCAN_US: a slower scan, which a reply always comes during (tests)
    if (scan_us < 0) {
        const char *v = getenv("PINGUIN_TEST_TURN_SCAN_US");
        scan_us = v ? atoi(v) : 0;
    }
    if (scan_us > 0) usleep((useconds_t)scan_us);
    p->turn_note.count = 0;
    bool ready = false;
    for (struct pinguin_fork_reader *m = mine; m; m = m->next) {
        if (m->fd < 0 || shares_channel(r, m->file)) continue;
        bool readable = reader_ready(m->file);
        if (readable && p->turn_note.rescans < 2) {
            ready = true;
            continue;
        }
        if (readable && m->edge) continue;
        struct pinguin_fork_reader one = {.file = m->file};
        int capacity = (int)(sizeof(p->turn_note.streams) / sizeof(p->turn_note.streams[0]));
        if (p->turn_note.count < capacity && (readable || independent_writer(child, &one))) {
            p->turn_note.streams[p->turn_note.count].fd = m->fd;
            p->turn_note.streams[p->turn_note.count++].serial = m->file->serial;
        }
    }
    if (ready) {
        p->turn_note.rescans++;
        p->turn_note.count = 0;
    }
    return ready;
}

// After a turn, the parent's other threads may be parked in waits of their own: for a server (a launcher's IO thread
// waiting for the program it talks to), or until a time. Their streams are noted with the forking thread's and the
// earliest end of their timed waits with its sleep, so the child lends the turn back once one is readable or that time
// comes; one stopped outside a wait gets it back at once. Read before the images swap: a poll's interests are in the
// parent's memory.
static void note_turn_thread_waits(struct pinguin_proc *p) {
    const struct pinguin_fork_reader *r = p->fork_readers;
    struct pinguin_proc *child = pinguin_fork_turn_child(p);
    if (!child) return;
    struct pinguin_fork_wait *waits[16];
    int n = 0;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        if (!t->turn_thread || !t->parked) continue;
        // Stopped halfway, outside a wait (a reply the child got from someone else ended the turn): the parent has
        // work left, and the child hands the turn back at its next wait.
        if (!t->in_syscall || !pinguin_thread_in_wait(t)) {
            p->turn_note.wake_ns = now_ns();
            continue;
        }
        if (t->turn_wake_ns && (!p->turn_note.wake_ns || t->turn_wake_ns < p->turn_note.wake_ns))
            p->turn_note.wake_ns = t->turn_wake_ns;
        if (t->fork_wait && n < 16) waits[n++] = t->fork_wait;
    }
    pthread_mutex_unlock(&p->lock);
    for (int i = 0; i < n; i++) {
        struct pinguin_fork_reader *mine = NULL;
        if (waits[i]->readers) mine = waits[i]->readers(p, waits[i]->readers_arg, false);
        else if (waits[i]->reader) {
            int fd = -1;
            pthread_mutex_lock(&p->fds->lock);
            for (int k = 0; k < PINGUIN_MAX_FDS && fd < 0; k++)
                if (p->fds->files[k] == waits[i]->reader) fd = k;
            pthread_mutex_unlock(&p->fds->lock);
            if (fd >= 0) pinguin_fork_watch(p, fd, false, &mine);
        }
        int capacity = (int)(sizeof(p->turn_note.streams) / sizeof(p->turn_note.streams[0]));
        for (struct pinguin_fork_reader *m = mine; m && p->turn_note.count < capacity; m = m->next) {
            if (m->fd < 0 || shares_channel(r, m->file)) continue;
            struct pinguin_fork_reader one = {.file = m->file};
            if (!reader_ready(m->file) && !independent_writer(child, &one)) continue;
            bool known = false;
            for (int k = 0; k < p->turn_note.count && !known; k++)
                known = p->turn_note.streams[k].serial == m->file->serial;
            if (known) continue;
            p->turn_note.streams[p->turn_note.count].fd = m->fd;
            p->turn_note.streams[p->turn_note.count++].serial = m->file->serial;
        }
        free_readers(mine);
    }
}

bool pinguin_fork_yield_read(pinguin_ctx *ctx, struct pinguin_file *f) {
    struct pinguin_proc *p = ctx->thread->proc;
    struct pinguin_fork_reader mine = {.file = f, .fd = -1};
    if (!fed_by_child(p, &mine) && !pinguin_fork_turn_may_yield(ctx)) return true;  // a turn thread may answer
    pthread_mutex_lock(&p->fds->lock);
    for (int i = 0; i < PINGUIN_MAX_FDS && mine.fd < 0; i++)
        if (p->fds->files[i] == f) mine.fd = i;
    pthread_mutex_unlock(&p->fds->lock);
    if (note_parent_waits(p, &mine)) return false;
    pinguin_fork_return(ctx, false);
    return true;
}

// The stream the parent noted, if it is still the same open file in the parent's table.
static struct pinguin_file *parent_stream(struct pinguin_proc *parent, int i) {
    struct pinguin_file *f = pinguin_fd_get(parent, parent->turn_note.streams[i].fd);
    if (f && f->serial != parent->turn_note.streams[i].serial) {
        pinguin_file_unref(f);
        f = NULL;
    }
    return f;
}

static bool parent_answered(struct pinguin_proc *parent) {
    bool ready = false;
    for (int i = 0; i < parent->turn_note.count && !ready; i++) {
        struct pinguin_file *f = parent_stream(parent, i);
        ready = f && reader_ready(f);
        if (f) pinguin_file_unref(f);
    }
    return ready;
}

static bool parent_woke(const struct pinguin_proc *parent) {
    return parent->turn_note.wake_ns && now_ns() >= parent->turn_note.wake_ns;
}

// Whether the frozen parent is due a turn: one of the streams it waits on became readable, or its sleep is over.
static bool parent_due(struct pinguin_proc *parent) {
    return parent && parent->allow_turn &&
           ((parent->turn_note.count && parent_answered(parent)) || parent_woke(parent));
}

// Checked again at each deadline: another process must still hold the other end of a stream the parent waits on,
// or have answered already. A parent that gave its turn back for good cannot answer.
static bool parent_stream_live(struct pinguin_thread *t) {
    struct pinguin_proc *child = t->proc, *parent = child->frozen_parent;
    if (!parent || !parent->allow_turn) return false;
    if (parent->turn_note.wake_ns) return true;  // the parent sleeps: it carries on at the end of its sleep
    bool live = false;
    int pid = 0;
    for (int i = 0; i < parent->turn_note.count && !live; i++) {
        struct pinguin_file *f = parent_stream(parent, i);
        if (!f) continue;
        struct pinguin_fork_reader one = {.file = f};
        live = reader_ready(f) || (pid = independent_writer(child, &one));
        pinguin_file_unref(f);
    }
    if (live && pid && !t->reported_parent_stream) {
        pinguin_log(child, "fork: pid %d tid %d waits while parent %d expects a reply from pid %d",
                    child->pid, t->tid, parent->pid, pid);
        t->reported_parent_stream = true;
    }
    return live;
}

bool pinguin_fork_lend_turn(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_fork_wait *w = t->fork_wait;
    struct pinguin_proc *parent = t->proc->frozen_parent;
    if (!w || !w->reader || !parent_due(parent)) return false;
    parent->turn_note.count = 0;
    parent->turn_note.wake_ns = 0;
    return !pinguin_fork_wait_interrupted(t) && pinguin_fork_read(ctx, w->reader);
}

int pinguin_poll_check(pinguin_ctx *ctx, bool timed, bool guest_only, bool *tried, pinguin_poll_readers readers, void *arg) {
    if (ctx) pinguin_family_release(ctx->thread);  // the caller blocks next
    struct pinguin_proc *p = ctx->thread->proc;
    if (ctx->thread->in_fork_turn) {
        const struct pinguin_fork_reader *r = p->fork_readers;
        if (!*tried && r && r->waiter && !pinguin_fork_wait_interrupted(r->waiter) && !reader_ready(r->file)) {
            if (waiting_for_server(ctx->thread, r, readers, arg)) return pinguin_signal_interrupt_check();
            // A server can send its last bytes or close during the writer
            // scan. Let the original poll check once more, including EPOLLET.
            *tried = true;
            return 1;
        }
        struct pinguin_fork_reader *mine = readers(p, arg, false);
        // Waiting for the child itself, the turn goes back at once: no thread of the turn can feed that.
        if (!fed_by_child(p, mine) && !pinguin_fork_turn_may_yield(ctx)) {
            free_readers(mine);
            return pinguin_signal_interrupt_check();
        }
        bool answered = note_parent_waits(p, mine);
        free_readers(mine);
        if (answered) return 1;
        *tried = false;
        ctx->thread->blocked_since = 0;
        pinguin_fork_return(ctx, false);
        return 1;
    }
    struct pinguin_proc *parent = p->frozen_parent;
    bool lend = parent_due(parent);
    if ((!*tried || lend) && parent) {
        *tried = true;
        // The first turn is the parent's fork() returning: offered at the child's first wait without a timeout,
        // whatever it waits for. Otherwise a turn goes to the parent for an fd it can write, or is lent while the child
        // still has readers.
        bool owed = !p->gave_turn && !timed;
        struct pinguin_fork_reader *list = readers(p, arg, !lend && !owed);
        bool switched = list && !pinguin_fork_wait_interrupted(ctx->thread) && handoff(ctx, list);
        free_readers(list);
        if (switched) return 1;
        if (lend) {
            parent->turn_note.count = 0;
            parent->turn_note.wake_ns = 0;
        }
    }
    if (timed || !(guest_only || p->frozen_parent) || !pinguin_wait_interrupted) return pinguin_signal_interrupt_check();
    return wait_check(ctx, readers, arg);
}

void pinguin_fork_reply(pinguin_ctx *ctx) {
    for (const struct pinguin_fork_reader *r = ctx->thread->proc->fork_readers; r; r = r->next) {
        if (reader_ready(r->file)) {
            pinguin_fork_return(ctx, false);
            return;  // the child has freed the list
        }
    }
}

// The forking thread gives its turn back here. Its other threads run while the turn lasts and park before the child
// switches the images back; all go on as usual once the child execs or exits.
static void wait_for_child(pinguin_ctx *ctx, bool shared_vm, bool final, bool sibling) {
    struct pinguin_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&p->lock);
    bool kick = false;
    if (!sibling && ctx->thread->in_fork_turn) {
        atomic_fetch_add(&frozen_procs, 1);
        pinguin_thread_running(-1);
        p->state = PINGUIN_PROC_FROZEN;
        p->allow_turn = !final;
        p->fork_turn = false;
        p->turn_reply_ready = false;
        p->turn_seq++;
        ctx->thread->turn_hold_since = 0;
        for (struct pinguin_thread *t = p->threads; t && !kick; t = t->next) kick = t->turn_thread && !t->parked;
        pthread_cond_broadcast(&p->ended_cv);
    }
    if (kick) {  // out of the guest's code, to park before the child swaps the images back
        pthread_mutex_unlock(&p->lock);
        pinguin_request_exits(p);
        pthread_mutex_lock(&p->lock);
    }
    while (!p->released && (sibling || !p->fork_turn)) pthread_cond_wait(&p->ended_cv, &p->lock);
    if (!sibling) ctx->thread->in_fork_turn = p->fork_turn;
    pthread_mutex_unlock(&p->lock);
    if (sibling || !ctx->thread->in_fork_turn) {
        if (!sibling && p->swap_count)
            pinguin_log(p, "fork: pid %d exchanged images %llu times: %llu MiB compared, %llu MiB moved, %llu view moves, "
                        "%llu ms; %llu translations retired", p->pid, (unsigned long long)p->swap_count,
                        (unsigned long long)(p->swap_compared >> 20), (unsigned long long)(p->swap_moved >> 20),
                        (unsigned long long)p->swap_view_moves, (unsigned long long)(p->swap_ns / 1000000),
                        (unsigned long long)p->swap_retired);
        if (!sibling) p->swap_count = p->swap_compared = p->swap_moved = p->swap_ns = p->swap_view_moves = p->swap_retired = 0;
        if (!shared_vm) restore_parent(p, true);
        if (!sibling) {
            pinguin_mm_release_dropped(p);
            pthread_mutex_lock(&p->lock);
            for (struct pinguin_thread *t = p->threads; t; t = t->next) t->turn_thread = false;  // ordinary threads now
            p->turn_reply_ready = false;
            pthread_mutex_unlock(&p->lock);
        }
        if (!sibling && p->freezing) thaw_others(p);
    }
    p->state = PINGUIN_PROC_RUNNING;
    atomic_fetch_sub(&frozen_procs, 1);
    pinguin_thread_running(1);
}

void pinguin_fork_return(pinguin_ctx *ctx, bool final) {
    if (!ctx->thread->in_fork_turn) return;
    struct pinguin_proc *p = ctx->thread->proc;
    // In a call, or right after one that made the reply readable (pinguin_fork_reply)
    p->turn_yield_nr = ctx->thread->in_syscall ? ctx->thread->in_syscall - 1 : (int)ctx->x[8];
    wait_for_child(ctx, false, final, false);
}

static void release_parent(struct pinguin_proc *child) {
    struct pinguin_proc *parent = child->frozen_parent;
    if (!parent) return;
    child->frozen_parent = NULL;
    pthread_mutex_lock(&parent->lock);
    parent->released = true;
    pthread_cond_broadcast(&parent->ended_cv);
    pthread_mutex_unlock(&parent->lock);
}

static bool publish_child(struct pinguin_proc *parent, struct pinguin_proc *child) {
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

static void withdraw_child(struct pinguin_proc *parent, struct pinguin_proc *child) {
    pthread_mutex_lock(&table_lock);
    for (struct pinguin_proc **at = &parent->children; *at; at = &(*at)->next_child) {
        if (*at == child) { *at = child->next_child; break; }
    }
    for (int i = 0; i < MAX_PROCS; i++) if (table[i] == child) { table[i] = NULL; break; }
    child->parent = NULL;
    child->frozen_parent = NULL;
    pthread_cond_broadcast(&table_changed);
    pthread_mutex_unlock(&table_lock);
}

long pinguin_proc_fork(pinguin_ctx *ctx, uint64_t flags, uint64_t child_tid, uint64_t stack, uint64_t tls) {
    struct pinguin_proc *p = ctx->thread->proc;
    // vfork (CLONE_VM): the child shares memory and its writes are meant for the parent, so nothing is restored.
    bool shared_vm = flags & 0x100;
    // A family: the child runs on views of its own and the parent goes on (core/family.c).
    const bool family = pinguin_family_enabled() && !shared_vm;
    const bool sibling = !family && ctx->thread->in_fork_turn;
    bool frozen = !sibling && !shared_vm && p->nthreads > 1;
    // A launcher can fork a second process before replying to the first. The first
    // stays asleep on fork_turn throughout, including spurious wakes when its sibling
    // exits. Give the second child its own snapshot and keep the launcher's other
    // threads parked. Only exec or exit releases this inner fork.
    struct pinguin_fork_image outer = {0};
    if (sibling) {
        outer = p->saved;
        p->saved = (struct pinguin_fork_image){0};
        pause_turn_threads(p);
    } else {
        p->turn_yield_nr = -1;
    }
    struct pinguin_proc *c = NULL;
    long result = -PINGUIN_ENOMEM;
    if (frozen && !freeze_others(ctx)) return -PINGUIN_EAGAIN;
    // The parent's other threads run in its reply turns as well, on its image, and park between them: a reply can
    // need them (a GL driver's own threads, a launcher's IO thread).
    if (frozen && !family) {
        pthread_mutex_lock(&p->lock);
        for (struct pinguin_thread *t = p->threads; t; t = t->next) t->turn_thread = t != ctx->thread;
        pthread_mutex_unlock(&p->lock);
    }
    if (!shared_vm && !family && !snapshot_parent(p, ctx->sp, sibling ? &outer : NULL)) {
        pinguin_log(p, "fork: the parent's memory was not saved");
        goto failed;
    }
    c = pinguin_proc_new(p->log_fd);
    if (!c) goto failed;
    c->ppid = p->pid;
    c->forked_no_exec = true;
    c->pgid = p->pgid;
    c->sid = p->sid;
    c->nice = __atomic_load_n(&p->nice, __ATOMIC_RELAXED);
    c->persona = p->persona;
    c->parent = p;
    c->root_fd = fcntl(p->root_fd, F_DUPFD_CLOEXEC, 0);
    if (c->root_fd < 0) { result = -pinguin_host_errno_to_linux(errno); goto failed; }
    memcpy(c->cwd, p->cwd, sizeof(c->cwd));
    memcpy(c->root_path, p->root_path, sizeof(c->root_path));
    memcpy(c->exe, p->exe, sizeof(c->exe));
    c->umask = p->umask;
    struct pinguin_fdtable *fds = pinguin_fdtable_copy(p->fds);
    if (!fds) goto failed;
    pinguin_fdtable_release(c->fds);
    c->fds = fds;
    pthread_mutex_lock(&p->lock);
    memcpy(c->maps, p->maps, p->nmaps * sizeof(*p->maps));
    c->nmaps = p->nmaps;
    for (size_t i = 0; i < c->nmaps; i++) {
        c->maps[i].inherited = true;
        if (c->maps[i].sysv) pinguin_shm_ref(c->maps[i].sysv);
    }
    memcpy(c->actions, p->actions, sizeof(c->actions));
    c->brk_start = p->brk_start;
    c->brk_cur = p->brk_cur;
    c->brk_end = p->brk_end;
    c->low_base = p->low_base;
    c->low_inherited = p->low_base != 0;
    c->x86_32 = p->x86_32;
    c->mm_id = shared_vm ? p->mm_id : c->pid;
    if (family)  // the child's views are its own memory; the rest is the family's, which it never unmaps
        for (size_t i = 0; i < c->nmaps; i++) c->maps[i].inherited = !pinguin_family_viewed(&c->maps[i]);
    pthread_mutex_unlock(&p->lock);
    if (sibling) pinguin_mm_lend_dropped(p, c);
    struct pinguin_thread *t = pinguin_thread_new(c, c->pid);
    if (!t) goto failed;
    c->main_thread = t;
    t->has_own_nice = ctx->thread->has_own_nice;  // the child starts at the forking thread's nice, as on Linux
    t->own_nice = ctx->thread->own_nice;
    memcpy(&t->ctx, ctx, sizeof(pinguin_ctx));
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
    if (family && !pinguin_family_fork(p, c)) goto failed;
    c->frozen_parent = family ? NULL : p;
    c->shares_memory = shared_vm;
    int pid = c->pid;
    if (!publish_child(p, c)) { result = -PINGUIN_EAGAIN; goto failed; }
    if (family) {
        // The child's tid goes into its own view, aside while the parent's is in place.
        if (flags & 0x01000000) *(int32_t *)(uintptr_t)pinguin_family_address_in(c, child_tid) = pid;
        if (frozen) thaw_others(p);
        if (pinguin_thread_start(t)) {
            withdraw_child(p, c);
            pinguin_family_leave(c);
            frozen = false;
            result = -PINGUIN_EAGAIN;
            goto failed;
        }
        return pid;
    }
    int32_t *tid_word = flags & 0x01000000 ? (int32_t *)(uintptr_t)child_tid : NULL;  // CLONE_CHILD_SETTID
    int32_t saved_tid = tid_word ? *tid_word : 0;
    if (tid_word) *tid_word = pid;
    p->released = false;
    p->allow_turn = !sibling && !shared_vm && !p->frozen_parent;
    p->state = PINGUIN_PROC_FROZEN;
    atomic_fetch_add(&frozen_procs, 1);
    pinguin_thread_running(-1);  // the parent's thread stops counting while frozen
    if (pinguin_thread_start(t)) {
        pinguin_thread_running(1);
        atomic_fetch_sub(&frozen_procs, 1);
        p->state = PINGUIN_PROC_RUNNING;
        if (tid_word) *tid_word = saved_tid;
        withdraw_child(p, c);
        result = -PINGUIN_EAGAIN;
        goto failed;
    }
    if (sibling) pinguin_log(p, "fork: pid %d started pid %d before replying", p->pid, pid);
    wait_for_child(ctx, shared_vm, false, sibling);
    result = pid;
    goto done;

failed:
    for (size_t i = 0; c && i < c->nmaps; i++)
        if (c->maps[i].sysv) pinguin_shm_unref(c->maps[i].sysv, c->pid);
    if (c) pinguin_family_leave(c);
    pinguin_proc_unref(c);
    if (!shared_vm) restore_parent(p, false);
    if (frozen) {
        pthread_mutex_lock(&p->lock);
        for (struct pinguin_thread *t = p->threads; t; t = t->next) t->turn_thread = false;
        pthread_mutex_unlock(&p->lock);
        thaw_others(p);
    }
done:
    if (sibling) {
        p->saved = outer;
        p->released = false;
        p->allow_turn = true;
        resume_turn_threads(p);
    }
    return result;
}

// ---- exec ----

static void free_vector(char **v) {
    for (size_t i = 0; v && v[i]; i++) free(v[i]);
    free(v);
}

static char **copy_vector(struct pinguin_proc *p, char *const v[]) {
    size_t n = 0;
    while (v && v[n]) n++;
    char **out = calloc(n + 1, sizeof(char *));
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        const char *s = (const char *)(uintptr_t)pinguin_mm_low_to_host(p, (uint64_t)(uintptr_t)v[i]);
        out[i] = strdup(s);
        if (!out[i]) { free_vector(out); return NULL; }
    }
    return out;
}

long pinguin_proc_execve(pinguin_ctx *ctx, const char *path, char *const argv[], char *const envp[]) {
    struct pinguin_proc *p = ctx->thread->proc;
    path = (const char *)(uintptr_t)pinguin_mm_low_to_host(p, (uint64_t)(uintptr_t)path);
    argv = (char *const *)(uintptr_t)pinguin_mm_low_to_host(p, (uint64_t)(uintptr_t)argv);
    envp = (char *const *)(uintptr_t)pinguin_mm_low_to_host(p, (uint64_t)(uintptr_t)envp);
    char *guest_path = strdup(path);
    char **args = copy_vector(p, argv), **env = copy_vector(p, envp);
    struct pinguin_mapping *new_maps = calloc(PINGUIN_MAX_MAPS, sizeof(*new_maps));
    if (!guest_path || !args || !env || !new_maps) {
        free(guest_path);
        free_vector(args);
        free_vector(env);
        free(new_maps);
        return -PINGUIN_ENOMEM;
    }
    // Keep the old image and its map intact until the new image can take over.
    char old_exe[PINGUIN_PATH_MAX];
    pthread_mutex_lock(&p->lock);
    struct pinguin_mapping *old = p->maps;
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
    long r = pinguin_elf_load(p, guest_path, (const char *const *)args, (const char *const *)env, &entry, &sp);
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
        if (new_room) munmap((void *)(uintptr_t)new_brk, pinguin_brk_room());
        pinguin_mm_release_mappings(p, new_maps, loaded);
    } else {
        // A helper can exec the same program as its launcher. Only log
        // recognized roles, never the command line or arbitrary arguments.
        if (pinguin_ipc_trace) {
            static const char *roles[] = {"--type=gpu-process", "--type=zygote", "--type=renderer", "--type=utility"};
            for (int i = 1; args[0] && i < 64 && args[i]; i++) {
                if (strncmp(args[i], "--type=", 7)) continue;
                for (unsigned j = 0; j < sizeof(roles) / sizeof(*roles); j++)
                    if (!strcmp(args[i], roles[j]))
                        pinguin_log(p, "ipc exec: pid %d parent %d role %s", p->pid, p->ppid, roles[j] + 7);
                break;
            }
        }
        // The old image goes, except the parent's memory a fork child was only borrowing.
        pthread_mutex_lock(&p->lock);
        bool sole_thread = p->nthreads == 1;
        p->low_base = old_low;
        pthread_mutex_unlock(&p->lock);
        if (sole_thread) {
            pinguin_timers_release(p, true);
            pinguin_hostcall_release_owner(p);
        }
        if (old_room) munmap((void *)(uintptr_t)old_brk, pinguin_brk_room());
        pinguin_jit_settle_proc(p);  // FEX's counters are in the old image
        pinguin_mm_release_mappings(p, old, nold);
        p->low_base = 0;
        p->low_inherited = false;
        pinguin_mm_release_low(old_low, old_low_inherited);
        pinguin_jit_release_proc(p);
        p->forked_no_exec = false;
        ctx->thread->clear_child_tid = 0;  // Linux drops it at exec: the address belonged to the old image
        pinguin_fdtable_close_on_exec(p->fds);
        for (int sig = 1; sig <= PINGUIN_NSIG; sig++) {
            if (p->actions[sig].handler > 1) p->actions[sig] = (struct pinguin_linux_sigaction){0};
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
        pinguin_family_leave(p);
        pinguin_family_drop_dormant(p);  // the old image's
        p->mm_id = p->pid;  // a vfork child had its parent's memory: its own from now on
    }
    free(guest_path);
    free_vector(args);
    free_vector(env);
    return r;
}

// ---- exit and wait ----

// An abnormal end shows otherwise only as threads ending (a renderer whose crash handler gave up): name the process,
// its parent and the real status. A few dozen per run; normal exits stay silent.
static void report_abnormal_end(struct pinguin_proc *p, bool borrowed) {
    static atomic_int reported;
    int status = p->exit_status, n = atomic_fetch_add(&reported, 1);
    if (n > 48) return;
    if (n == 48) {
        pinguin_log(p, "further abnormal process ends are not reported");
        return;
    }
    char how[48];
    if (status & 0x7f) snprintf(how, sizeof(how), "signal %d%s", status & 0x7f, status & 0x80 ? " (core)" : "");
    else snprintf(how, sizeof(how), "exit code %d", (status >> 8) & 0xff);
    pinguin_log(p, "pid %d (%s%s) ended with %s; parent %d%s", p->pid, p->exe, p->x86_32 ? ", 32-bit x86" : "", how,
                p->ppid, borrowed ? ", forked without exec" : "");
}

void pinguin_proc_on_ended(struct pinguin_proc *p) {
    if (p->exit_status) report_abnormal_end(p, p->frozen_parent != NULL);
    pinguin_timers_release(p, false);
    pinguin_hostcall_release_owner(p);
    release_parent(p);
    pinguin_fdtable_close_all(p->fds);
    pinguin_jit_settle_proc(p);  // before its memory goes, with FEX's counters
    pinguin_mm_release_own(p);
    pinguin_family_leave(p);  // after: what p shared was unmapped as the family's, not as p's
    pinguin_family_drop_dormant(p);
    pinguin_jit_release_proc(p);
    pthread_mutex_lock(&table_lock);
    struct pinguin_proc *parent = p->parent;
    // Children of an ended process are reaped by nobody: free those already ended, orphan the others.
    struct pinguin_proc *dead = NULL;
    for (struct pinguin_proc *c = p->children, *next; c; c = next) {
        next = c->next_child;
        c->parent = NULL;
        if (c->state == PINGUIN_PROC_ZOMBIE) { c->next_child = dead; dead = c; }
    }
    p->children = NULL;
    // Sent unless explicitly ignored: a parent that blocks SIGCHLD may wait for it (sigtimedwait, sigsuspend).
    if (parent && parent->actions[PINGUIN_SIGCHLD].handler != 1) pinguin_signal_send(parent, PINGUIN_SIGCHLD, 1, p->pid);
    bool free_self = !parent && !p->runner_owned;
    if (!parent) for (int i = 0; i < MAX_PROCS; i++) if (table[i] == p) table[i] = NULL;
    for (struct pinguin_proc *c = dead; c; c = c->next_child)
        for (int i = 0; i < MAX_PROCS; i++) if (table[i] == c) table[i] = NULL;
    // Publishing the zombie is the last use of p: a waiting parent may free it right after.
    p->state = PINGUIN_PROC_ZOMBIE;
    if (p->runner_owned) {
        pthread_mutex_lock(&p->lock);
        p->ended = true;
        pthread_cond_broadcast(&p->ended_cv);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_cond_broadcast(&table_changed);
    pthread_mutex_unlock(&table_lock);
    for (struct pinguin_proc *c = dead, *next; c; c = next) { next = c->next_child; pinguin_proc_unref(c); }
    if (free_self) pinguin_proc_unref(p);
}

static bool matches(struct pinguin_proc *self, struct pinguin_proc *c, int pid) {
    if (pid > 0) return c->pid == pid;
    if (pid == 0) return c->pgid == self->pgid;
    if (pid == -1) return true;
    return c->pgid == -pid;
}

long pinguin_proc_wait(pinguin_ctx *ctx, int pid, int *status, int options) {
    struct pinguin_proc *self = ctx->thread->proc;
    struct pinguin_proc *reaped = NULL;
    const int nohang = 1, nowait = 0x01000000;
    pthread_mutex_lock(&table_lock);
    long result;
    for (;;) {
        bool any = false, waits_for_borrower = false;
        struct pinguin_proc **at = &self->children, *found = NULL;
        for (; *at; at = &(*at)->next_child) {
            if (!matches(self, *at, pid)) continue;
            any = true;
            if ((*at)->state == PINGUIN_PROC_ZOMBIE) { found = *at; break; }
            if (ctx->thread->in_fork_turn && (*at)->frozen_parent == self) waits_for_borrower = true;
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
        if (!any) { result = -PINGUIN_ECHILD; break; }
        if (options & nohang) { result = 0; break; }
        pthread_mutex_unlock(&table_lock);
        // A launcher can reap a sibling before answering the suspended child.
        // End the reply turn only when the wait needs that child to run. A thread started in the turn may be what
        // the child waits for (the launcher's IO thread writing to a helper that wakes the child): the turn lasts
        // while one can run, and the child lends it back while one is left.
        if (waits_for_borrower && pinguin_fork_turn_may_yield(ctx)) {
            pinguin_fork_return(ctx, !has_turn_threads(self));
            pthread_mutex_lock(&table_lock);
            continue;
        }
        if (waits_for_borrower) {
            int r = pinguin_signal_interrupt_check();
            pthread_mutex_lock(&table_lock);
            if (r) { result = r; break; }
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 5 * 1000 * 1000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&table_changed, &table_lock, &until);
            continue;
        }
        int r = pinguin_wait_check();
        pthread_mutex_lock(&table_lock);
        if (r) { result = r; break; }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 50 * 1000 * 1000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&table_changed, &table_lock, &until);
    }
    pthread_mutex_unlock(&table_lock);
    pinguin_proc_unref(reaped);
    pinguin_family_hold(ctx->thread);  // the caller writes the status into guest memory next
    return result;
}

bool pinguin_proc_borrows_parent(struct pinguin_proc *p) {
    for (struct pinguin_proc *a = p; a; a = a->parent)
        if (a->frozen_parent) return true;
    return false;
}

struct pipe_writer_probe {
    struct pinguin_proc *self;
    struct pinguin_pipe *pipe;
    bool live_writer;
};

static void check_live_pipe_writer(struct pinguin_proc *q, void *arg) {
    struct pipe_writer_probe *pr = arg;
    if (pr->live_writer || q == pr->self || q->state == PINGUIN_PROC_FROZEN || !q->fds) return;
    struct pinguin_fdtable *t = q->fds;
    pthread_mutex_lock(&t->lock);
    for (int i = 0; i < PINGUIN_MAX_FDS; i++) {
        struct pinguin_file *f = t->files[i];
        if (f && f->kind == PINGUIN_FILE_PIPE_WRITE && f->pipe == pr->pipe) {
            pr->live_writer = true;
            break;
        }
    }
    pthread_mutex_unlock(&t->lock);
}

bool pinguin_proc_pipe_writers_frozen(struct pinguin_proc *p, struct pinguin_pipe *pipe) {
    if (!pinguin_proc_borrows_parent(p) || pinguin_timer_armed(p)) return false;
    // A parent with streams or a time noted gets its turn back from the wait (wait_check), which also tells a real
    // deadlock at its deadline.
    struct pinguin_proc *parent = p->frozen_parent;
    if (parent && parent->allow_turn && (parent->turn_note.count || parent->turn_note.wake_ns)) return false;
    pthread_mutex_lock(&p->lock);
    int nthreads = p->nthreads;
    pthread_mutex_unlock(&p->lock);
    if (nthreads != 1) return false;
    struct pipe_writer_probe pr = {p, pipe, false};
    pinguin_procs_for_each(check_live_pipe_writer, &pr);
    if (pr.live_writer) return false;
    // Re-check after the scan in case a live writer wrote or closed its end before we visited it.
    if (pinguin_pipe_poll(pipe, false)) return false;
    struct pinguin_proc *frozen = p->parent;
    while (frozen && frozen->state != PINGUIN_PROC_FROZEN) frozen = frozen->parent;
    if (frozen) pinguin_log(p, "fork deadlock: pid %d waits while pid %d is frozen", p->pid, frozen->pid);
    else pinguin_log(p, "fork deadlock: pid %d waits on frozen pipe writers", p->pid);
    return true;
}
