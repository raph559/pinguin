#include "futex.h"
#include <stdlib.h>
#include "family.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "pipe.h"
#include "procs.h"
#include <pthread.h>
#include <stdbool.h>
#include <time.h>

struct waitv_group {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    int woken_index;  // -1 while waiting, else the woken entry index [0..count-1]
};

struct waiter {
    struct pinguin_futex_key key;
    uint32_t bitset;
    bool woken;
    uint64_t woken_at;          // CLOCK_MONOTONIC ns when a waker woke it
    int index;                  // entry index for waitv_group
    struct waitv_group *group;  // non-NULL for pinguin_futex_waitv, NULL for single pinguin_futex_wait
    pthread_cond_t cv;          // used when group == NULL
    struct waiter *next;
};

static struct bucket { pthread_mutex_t lock; struct waiter *head; } buckets[256];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void init(void) {
    for (int i = 0; i < 256; i++) pthread_mutex_init(&buckets[i].lock, NULL);
}

static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// A wait another thread woke: how long the woken thread took to run again, for its thread report (core/syscall.c).
static void count_woken(uint64_t woken_at) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    if (!ctx || !ctx->thread || !woken_at) return;
    uint64_t now = mono_ns(), took = now > woken_at ? now - woken_at : 0;
    struct pinguin_thread *t = ctx->thread;
    t->woken++;
    t->woken_fast += took <= 50000;
    t->woken_ns += took;
    if (took > t->woken_max_ns) t->woken_max_ns = took;
}

static inline bool key_eq(struct pinguin_futex_key a, struct pinguin_futex_key b) {
    return a.off == b.off && a.ino == b.ino && a.dev == b.dev;
}

static struct bucket *bucket_of(struct pinguin_futex_key k) {
    pthread_once(&once, init);
    uint64_t h = (k.off >> 2) ^ (k.ino * 0x9e3779b97f4a7c15ull) ^ k.dev;
    return &buckets[(h ^ (h >> 8) ^ (h >> 16)) & 255];
}

static void unlink_waiter(struct bucket *b, struct waiter *w) {
    for (struct waiter **at = &b->head; *at; at = &(*at)->next) {
        if (*at == w) { *at = w->next; return; }
    }
}

static int64_t compute_slice_end_rt(int64_t deadline_ns, bool realtime, bool *timed_out) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t now_rt = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    int64_t slice_end = now_rt + 50 * 1000 * 1000;
    *timed_out = false;
    if (deadline_ns >= 0) {
        int64_t deadline_rt = deadline_ns;
        if (!realtime) {
            struct timespec mono;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            deadline_rt = now_rt + (deadline_ns - ((int64_t)mono.tv_sec * 1000000000 + mono.tv_nsec));
        }
        if (deadline_rt <= now_rt) { *timed_out = true; return now_rt; }
        if (deadline_rt < slice_end) slice_end = deadline_rt;
    }
    return slice_end;
}

int pinguin_futex_wait(uint64_t addr, struct pinguin_futex_key key, uint32_t expected, uint32_t bitset, int64_t deadline_ns,
                  bool realtime) {
    struct bucket *b = bucket_of(key);
    pthread_mutex_lock(&b->lock);
    if (__atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) != expected) {
        pthread_mutex_unlock(&b->lock);
        return -PINGUIN_EAGAIN;
    }
    struct waiter w = {key, bitset ? bitset : ~0u, false, 0, 0, NULL, PTHREAD_COND_INITIALIZER, b->head};
    b->head = &w;
    int result = 0;
    pinguin_ctx *self = pinguin_current_ctx();
    if (self) pinguin_family_release(self->thread);
    while (!w.woken) {
        bool expired = false;
        int64_t slice_end = compute_slice_end_rt(deadline_ns, realtime, &expired);
        if (expired) { result = -PINGUIN_ETIMEDOUT; break; }
        struct timespec until = {slice_end / 1000000000, slice_end % 1000000000};
        pthread_cond_timedwait(&w.cv, &b->lock, &until);
        if (!w.woken) {
            // The check can park this thread while its process forks: never hold the bucket meanwhile. Futex
            // waits stay out of deadlock detection, as glibc aborts on any error it does not expect.
            pthread_mutex_unlock(&b->lock);
            pinguin_ctx *ctx = pinguin_current_ctx();
            if (ctx && ctx->thread->in_fork_turn && pinguin_fork_turn_may_yield(ctx)) pinguin_fork_return(ctx, false);
            int r = pinguin_signal_interrupt_check();
            pthread_mutex_lock(&b->lock);
            if (r && !w.woken) { result = r; break; }
            // A wake can be missed (FEX clears a 32-bit thread's tid around its wake): the word is read again each
            // slice, a change being a hint, as a spurious wake is to the caller. A thread that gave its process's
            // memory up reads the word where that memory is now: once the thread it joins has ended, no other may
            // bring the process back in place (a renderer under FEX waited for good in pthread_join).
            uint32_t now = expected;
            bool read = self ? pinguin_family_load_u32(self->thread->proc, addr, &now)
                             : (now = __atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST), true);
            if (!w.woken && read && now != expected) break;
        }
    }
    if (!w.woken) unlink_waiter(b, &w);
    pthread_mutex_unlock(&b->lock);
    pthread_cond_destroy(&w.cv);
    if (w.woken) count_woken(w.woken_at);
    return w.woken ? 0 : result;
}

// Collects unique bucket pointers for items[0..count-1] sorted in ascending address order (strict lock hierarchy).
static uint32_t sort_unique_buckets(const struct pinguin_futex_waitv_item *items, uint32_t count, struct bucket **out) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct bucket *b = bucket_of(items[i].key);
        bool seen = false;
        for (uint32_t j = 0; j < n; j++) {
            if (out[j] == b) { seen = true; break; }
        }
        if (!seen) out[n++] = b;
    }
    for (uint32_t i = 1; i < n; i++) {
        struct bucket *cur = out[i];
        uint32_t j = i;
        while (j > 0 && out[j - 1] > cur) { out[j] = out[j - 1]; j--; }
        out[j] = cur;
    }
    return n;
}

int pinguin_futex_waitv(const struct pinguin_futex_waitv_item *items, uint32_t count, int64_t deadline_ns, bool realtime) {
    if (!count || count > PINGUIN_FUTEX_WAITV_MAX) return -PINGUIN_EINVAL;
    struct bucket *locked[PINGUIN_FUTEX_WAITV_MAX];
    struct waiter waiters[PINGUIN_FUTEX_WAITV_MAX];
    uint32_t nbuckets = sort_unique_buckets(items, count, locked);

    struct waitv_group g = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, -1};

    for (uint32_t i = 0; i < nbuckets; i++) pthread_mutex_lock(&locked[i]->lock);
    for (uint32_t i = 0; i < count; i++) {
        if (__atomic_load_n((uint32_t *)(uintptr_t)items[i].addr, __ATOMIC_SEQ_CST) != items[i].expected) {
            for (uint32_t j = nbuckets; j > 0; j--) pthread_mutex_unlock(&locked[j - 1]->lock);
            pthread_cond_destroy(&g.cv);
            pthread_mutex_destroy(&g.lock);
            return -PINGUIN_EAGAIN;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        struct bucket *b = bucket_of(items[i].key);
        waiters[i] = (struct waiter){
            .key = items[i].key,
            .bitset = ~0u,
            .woken = false,
            .index = (int)i,
            .group = &g,
            .next = b->head,
        };
        b->head = &waiters[i];
    }
    for (uint32_t j = nbuckets; j > 0; j--) pthread_mutex_unlock(&locked[j - 1]->lock);

    int result = 0;
    pthread_mutex_lock(&g.lock);
    while (g.woken_index < 0) {
        bool expired = false;
        int64_t slice_end = compute_slice_end_rt(deadline_ns, realtime, &expired);
        if (expired) { result = -PINGUIN_ETIMEDOUT; break; }
        struct timespec until = {slice_end / 1000000000, slice_end % 1000000000};
        pthread_cond_timedwait(&g.cv, &g.lock, &until);
        if (g.woken_index < 0) {
            pthread_mutex_unlock(&g.lock);
            pinguin_ctx *ctx = pinguin_current_ctx();
            if (ctx && ctx->thread->in_fork_turn && pinguin_fork_turn_may_yield(ctx)) pinguin_fork_return(ctx, false);
            int r = pinguin_signal_interrupt_check();
            pthread_mutex_lock(&g.lock);
            if (r && g.woken_index < 0) { result = r; break; }
            if (g.woken_index < 0) {
                for (uint32_t i = 0; i < count; i++) {
                    if (__atomic_load_n((uint32_t *)(uintptr_t)items[i].addr, __ATOMIC_SEQ_CST) != items[i].expected) {
                        g.woken_index = (int)i;
                        break;
                    }
                }
            }
        }
    }
    int woken = g.woken_index;
    pthread_mutex_unlock(&g.lock);

    // Unlink any waiter entries not already removed by a wake.
    for (uint32_t i = 0; i < nbuckets; i++) pthread_mutex_lock(&locked[i]->lock);
    for (uint32_t i = 0; i < count; i++) {
        if (!waiters[i].woken) unlink_waiter(bucket_of(items[i].key), &waiters[i]);
    }
    for (uint32_t j = nbuckets; j > 0; j--) pthread_mutex_unlock(&locked[j - 1]->lock);

    pthread_cond_destroy(&g.cv);
    pthread_mutex_destroy(&g.lock);
    return woken >= 0 ? woken : result;
}

static int wake_locked(struct bucket *b, struct pinguin_futex_key key, int count, uint32_t bitset) {
    int woken = 0;
    for (struct waiter **at = &b->head; *at && woken < count;) {
        struct waiter *w = *at;
        if (key_eq(w->key, key) && (w->bitset & bitset)) {
            *at = w->next;
            w->woken = true;
            w->woken_at = mono_ns();
            if (w->group) {
                pthread_mutex_lock(&w->group->lock);
                bool first = w->group->woken_index < 0;
                if (first) {
                    w->group->woken_index = w->index;
                    pthread_cond_signal(&w->group->cv);
                }
                pthread_mutex_unlock(&w->group->lock);
                if (first) woken++;
            } else {
                pthread_cond_signal(&w->cv);
                woken++;
            }
        } else {
            at = &w->next;
        }
    }
    return woken;
}

int pinguin_futex_wake(struct pinguin_futex_key key, int count, uint32_t bitset) {
    if (count <= 0) return 0;
    struct bucket *b = bucket_of(key);
    pthread_mutex_lock(&b->lock);
    int n = wake_locked(b, key, count, bitset ? bitset : ~0u);
    pthread_mutex_unlock(&b->lock);
    return n;
}

static void lock_two(struct bucket *a, struct bucket *b) {
    if (a == b) { pthread_mutex_lock(&a->lock); return; }
    if (a < b) { pthread_mutex_lock(&a->lock); pthread_mutex_lock(&b->lock); }
    else { pthread_mutex_lock(&b->lock); pthread_mutex_lock(&a->lock); }
}

static void unlock_two(struct bucket *a, struct bucket *b) {
    pthread_mutex_unlock(&a->lock);
    if (a != b) pthread_mutex_unlock(&b->lock);
}

int pinguin_futex_requeue(uint64_t addr, struct pinguin_futex_key key, int wake, struct pinguin_futex_key key2, int requeue,
                     bool compare, uint32_t expected) {
    struct bucket *a = bucket_of(key), *b = bucket_of(key2);
    lock_two(a, b);
    if (compare && __atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) != expected) {
        unlock_two(a, b);
        return -PINGUIN_EAGAIN;
    }
    int n = wake_locked(a, key, wake, ~0u);
    int moved = 0;
    for (struct waiter **at = &a->head; *at && moved < requeue;) {
        struct waiter *w = *at;
        if (key_eq(w->key, key) && !w->group) {
            *at = w->next;
            w->key = key2;
            w->next = b->head;
            b->head = w;
            moved++;
            if (a == b) at = &a->head;
        } else {
            at = &w->next;
        }
    }
    unlock_two(a, b);
    return n + moved;
}

int pinguin_futex_wake_op(struct pinguin_futex_key key, int count, uint64_t addr2, struct pinguin_futex_key key2, int count2,
                     uint32_t op) {
    struct bucket *a = bucket_of(key), *b = bucket_of(key2);
    lock_two(a, b);
    unsigned kind = (op >> 28) & 7, cmp = (op >> 24) & 15;
    uint32_t oparg = (op >> 12) & 0xfff, cmparg = op & 0xfff;
    if (op & (1u << 31)) oparg = 1u << oparg;
    uint32_t *word = (uint32_t *)(uintptr_t)addr2;
    uint32_t old = __atomic_load_n(word, __ATOMIC_SEQ_CST), value;
    switch (kind) {
    case 0: value = oparg; break;
    case 1: value = old + oparg; break;
    case 2: value = old | oparg; break;
    case 3: value = old & ~oparg; break;
    case 4: value = old ^ oparg; break;
    default: unlock_two(a, b); return -PINGUIN_ENOSYS;
    }
    __atomic_store_n(word, value, __ATOMIC_SEQ_CST);
    int n = wake_locked(a, key, count, ~0u);
    bool hit;
    switch (cmp) {
    case 0: hit = old == cmparg; break;
    case 1: hit = old != cmparg; break;
    case 2: hit = (int32_t)old < (int32_t)cmparg; break;
    case 3: hit = (int32_t)old <= (int32_t)cmparg; break;
    case 4: hit = (int32_t)old > (int32_t)cmparg; break;
    case 5: hit = (int32_t)old >= (int32_t)cmparg; break;
    default: hit = false;
    }
    if (hit) n += wake_locked(b, key2, count2, ~0u);
    unlock_two(a, b);
    return n;
}

// Priority-inheritance futexes: the word holds the owner's thread id, and a waiters bit that sends its unlock here.
// Priorities are not inherited.
enum { PI_OWNER_DIED = 0x40000000, PI_TID = 0x3fffffff };
static const uint32_t pi_waiters = 0x80000000u;

static bool has_waiters(struct pinguin_futex_key key) {
    struct bucket *b = bucket_of(key);
    pthread_mutex_lock(&b->lock);
    bool found = false;
    for (struct waiter *w = b->head; w && !found; w = w->next) found = key_eq(w->key, key);
    pthread_mutex_unlock(&b->lock);
    return found;
}

int pinguin_futex_lock_pi(uint64_t addr, struct pinguin_futex_key key, uint32_t tid, bool try_only, int64_t deadline_ns,
                     bool realtime) {
    uint32_t *word = (uint32_t *)(uintptr_t)addr;
    for (;;) {
        uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        if (!(value & PI_TID)) {
            uint32_t mine = tid | (value & PI_OWNER_DIED) | (has_waiters(key) ? pi_waiters : 0);
            if (__atomic_compare_exchange_n(word, &value, mine, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
            continue;
        }
        if ((value & PI_TID) == tid) return -PINGUIN_EDEADLK;
        if (try_only) return -PINGUIN_EAGAIN;
        if (!(value & pi_waiters) && !__atomic_compare_exchange_n(word, &value, value | pi_waiters, false,
                                                                 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        int r = pinguin_futex_wait(addr, key, value | pi_waiters, ~0u, deadline_ns, realtime);
        if (r && r != -PINGUIN_EAGAIN) return r;
    }
}

int pinguin_futex_unlock_pi(uint64_t addr, struct pinguin_futex_key key, uint32_t tid) {
    uint32_t *word = (uint32_t *)(uintptr_t)addr;
    if ((__atomic_load_n(word, __ATOMIC_SEQ_CST) & PI_TID) != tid) return -PINGUIN_EPERM;  // glibc probes support so
    __atomic_store_n(word, 0, __ATOMIC_SEQ_CST);
    pinguin_futex_wake(key, 1, ~0u);  // the woken waiter takes it, keeping the waiters bit while others wait
    return 0;
}
