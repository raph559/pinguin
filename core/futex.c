#include "futex.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "pipe.h"
#include <pthread.h>
#include <stdbool.h>
#include <time.h>

// In the single address space a futex is identified by its guest address.
struct waiter {
    uint64_t addr;
    uint32_t bitset;
    bool woken;
    pthread_cond_t cv;
    struct waiter *next;
};

static struct bucket { pthread_mutex_t lock; struct waiter *head; } buckets[256];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void init(void) {
    for (int i = 0; i < 256; i++) pthread_mutex_init(&buckets[i].lock, NULL);
}

static struct bucket *bucket_of(uint64_t addr) {
    pthread_once(&once, init);
    return &buckets[(addr >> 2) & 255];
}

static void unlink_waiter(struct bucket *b, struct waiter *w) {
    for (struct waiter **at = &b->head; *at; at = &(*at)->next) {
        if (*at == w) { *at = w->next; return; }
    }
}

int md_futex_wait(uint64_t addr, uint32_t expected, uint32_t bitset, int64_t deadline_ns, bool realtime) {
    struct bucket *b = bucket_of(addr);
    pthread_mutex_lock(&b->lock);
    if (__atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) != expected) {
        pthread_mutex_unlock(&b->lock);
        return -MD_EAGAIN;
    }
    struct waiter w = {addr, bitset ? bitset : ~0u, false, PTHREAD_COND_INITIALIZER, b->head};
    b->head = &w;
    int result = 0;
    while (!w.woken) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        int64_t now_rt = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        int64_t slice_end = now_rt + 50 * 1000 * 1000;
        if (deadline_ns >= 0) {
            int64_t deadline_rt = deadline_ns;
            if (!realtime) {
                struct timespec mono;
                clock_gettime(CLOCK_MONOTONIC, &mono);
                deadline_rt = now_rt + (deadline_ns - ((int64_t)mono.tv_sec * 1000000000 + mono.tv_nsec));
            }
            if (deadline_rt <= now_rt) { result = -MD_ETIMEDOUT; break; }
            if (deadline_rt < slice_end) slice_end = deadline_rt;
        }
        struct timespec until = {slice_end / 1000000000, slice_end % 1000000000};
        pthread_cond_timedwait(&w.cv, &b->lock, &until);
        if (!w.woken) {
            // The check can park this thread while its process forks: never hold the bucket meanwhile. Futex
            // waits stay out of deadlock detection, as glibc aborts on any error it does not expect.
            pthread_mutex_unlock(&b->lock);
            int r = md_signal_interrupt_check();
            pthread_mutex_lock(&b->lock);
            if (r && !w.woken) { result = r; break; }
            // Waiters are keyed by address, but two processes can map one shared page at different addresses: a
            // changed value ends the wait as a spurious wakeup would, which every futex user already handles.
            if (!w.woken && __atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) != expected) break;
        }
    }
    if (!w.woken) unlink_waiter(b, &w);
    pthread_mutex_unlock(&b->lock);
    pthread_cond_destroy(&w.cv);
    return w.woken ? 0 : result;
}

static int wake_locked(struct bucket *b, uint64_t addr, int count, uint32_t bitset) {
    int woken = 0;
    for (struct waiter **at = &b->head; *at && woken < count;) {
        struct waiter *w = *at;
        if (w->addr == addr && (w->bitset & bitset)) {
            *at = w->next;
            w->woken = true;
            pthread_cond_signal(&w->cv);
            woken++;
        } else {
            at = &w->next;
        }
    }
    return woken;
}

int md_futex_wake(uint64_t addr, int count, uint32_t bitset) {
    struct bucket *b = bucket_of(addr);
    pthread_mutex_lock(&b->lock);
    int n = wake_locked(b, addr, count, bitset ? bitset : ~0u);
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

int md_futex_requeue(uint64_t addr, int wake, uint64_t addr2, int requeue, bool compare, uint32_t expected) {
    struct bucket *a = bucket_of(addr), *b = bucket_of(addr2);
    lock_two(a, b);
    if (compare && __atomic_load_n((uint32_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) != expected) {
        unlock_two(a, b);
        return -MD_EAGAIN;
    }
    int n = wake_locked(a, addr, wake, ~0u);
    int moved = 0;
    for (struct waiter **at = &a->head; *at && moved < requeue;) {
        struct waiter *w = *at;
        if (w->addr == addr) {
            *at = w->next;
            w->addr = addr2;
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

int md_futex_wake_op(uint64_t addr, int count, uint64_t addr2, int count2, uint32_t op) {
    struct bucket *a = bucket_of(addr), *b = bucket_of(addr2);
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
    default: unlock_two(a, b); return -MD_ENOSYS;
    }
    __atomic_store_n(word, value, __ATOMIC_SEQ_CST);
    int n = wake_locked(a, addr, count, ~0u);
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
    if (hit) n += wake_locked(b, addr2, count2, ~0u);
    unlock_two(a, b);
    return n;
}

// Priority-inheritance futexes: the word holds the owner's thread id, and a waiters bit that sends its unlock here.
// Priorities are not inherited.
enum { PI_OWNER_DIED = 0x40000000, PI_TID = 0x3fffffff };
static const uint32_t pi_waiters = 0x80000000u;

static bool has_waiters(uint64_t addr) {
    struct bucket *b = bucket_of(addr);
    pthread_mutex_lock(&b->lock);
    bool found = false;
    for (struct waiter *w = b->head; w && !found; w = w->next) found = w->addr == addr;
    pthread_mutex_unlock(&b->lock);
    return found;
}

int md_futex_lock_pi(uint64_t addr, uint32_t tid, bool try_only, int64_t deadline_ns, bool realtime) {
    uint32_t *word = (uint32_t *)(uintptr_t)addr;
    for (;;) {
        uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        if (!(value & PI_TID)) {
            uint32_t mine = tid | (value & PI_OWNER_DIED) | (has_waiters(addr) ? pi_waiters : 0);
            if (__atomic_compare_exchange_n(word, &value, mine, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
            continue;
        }
        if ((value & PI_TID) == tid) return -MD_EDEADLK;
        if (try_only) return -MD_EAGAIN;
        if (!(value & pi_waiters) && !__atomic_compare_exchange_n(word, &value, value | pi_waiters, false,
                                                                 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        int r = md_futex_wait(addr, value | pi_waiters, ~0u, deadline_ns, realtime);
        if (r && r != -MD_EAGAIN) return r;
    }
}

int md_futex_unlock_pi(uint64_t addr, uint32_t tid) {
    uint32_t *word = (uint32_t *)(uintptr_t)addr;
    if ((__atomic_load_n(word, __ATOMIC_SEQ_CST) & PI_TID) != tid) return -MD_EPERM;  // glibc probes support so
    __atomic_store_n(word, 0, __ATOMIC_SEQ_CST);
    md_futex_wake(addr, 1, ~0u);  // the woken waiter takes it, keeping the waiters bit while others wait
    return 0;
}
