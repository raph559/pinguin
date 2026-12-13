#pragma once
#include <stdbool.h>
#include <stdint.h>

// Identifies a futex word across the single host address space. Private futexes and anonymous mappings use
// {0, 0, host_addr}; file-backed MAP_SHARED futexes use {dev, ino, file_offset} so two processes mapping the same
// shared file (e.g. Wine fsync /dev/shm/wine-*-fsync) at different addresses wake each other immediately.
struct pinguin_futex_key {
    uint64_t dev, ino, off;
};

static inline struct pinguin_futex_key pinguin_futex_key_addr(uint64_t addr) {
    return (struct pinguin_futex_key){0, 0, addr};
}

// A futex word in memory private to one process: processes forked without exec hold different words at the same
// address (core/family.c), so the key names the memory as well, as Linux's names the mm.
static inline struct pinguin_futex_key pinguin_futex_key_private(int mm_id, uint64_t addr) {
    return (struct pinguin_futex_key){~0ull, (uint64_t)(unsigned)mm_id, addr};
}

enum { PINGUIN_FUTEX_WAITV_MAX = 128 };

struct pinguin_futex_waitv_item {
    uint64_t addr;              // host pointer to the 32-bit futex word
    struct pinguin_futex_key key;
    uint32_t expected;
};

// deadline_ns < 0 waits without a timeout; otherwise it is absolute on CLOCK_REALTIME or CLOCK_MONOTONIC.
int pinguin_futex_wait(uint64_t addr, struct pinguin_futex_key key, uint32_t expected, uint32_t bitset, int64_t deadline_ns,
                  bool realtime);
int pinguin_futex_waitv(const struct pinguin_futex_waitv_item *items, uint32_t count, int64_t deadline_ns, bool realtime);
int pinguin_futex_wake(struct pinguin_futex_key key, int count, uint32_t bitset);
int pinguin_futex_requeue(uint64_t addr, struct pinguin_futex_key key, int wake, struct pinguin_futex_key key2, int requeue,
                     bool compare, uint32_t expected);
int pinguin_futex_wake_op(struct pinguin_futex_key key, int count, uint64_t addr2, struct pinguin_futex_key key2, int count2,
                     uint32_t op);
// Priority-inheritance locks: the word holds the owner's thread id (priorities are not inherited).
int pinguin_futex_lock_pi(uint64_t addr, struct pinguin_futex_key key, uint32_t tid, bool try_only, int64_t deadline_ns,
                     bool realtime);
int pinguin_futex_unlock_pi(uint64_t addr, struct pinguin_futex_key key, uint32_t tid);
