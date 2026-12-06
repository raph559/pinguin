#pragma once
#include <stdbool.h>
#include <stdint.h>

// Identifies a futex word across the single host address space. Private futexes and anonymous mappings use
// {0, 0, host_addr}; file-backed MAP_SHARED futexes use {dev, ino, file_offset} so two processes mapping the same
// shared file (e.g. Wine fsync /dev/shm/wine-*-fsync) at different addresses wake each other immediately.
struct md_futex_key {
    uint64_t dev, ino, off;
};

static inline struct md_futex_key md_futex_key_addr(uint64_t addr) {
    return (struct md_futex_key){0, 0, addr};
}

enum { MD_FUTEX_WAITV_MAX = 128 };

struct md_futex_waitv_item {
    uint64_t addr;              // host pointer to the 32-bit futex word
    struct md_futex_key key;
    uint32_t expected;
};

// deadline_ns < 0 waits without a timeout; otherwise it is absolute on CLOCK_REALTIME or CLOCK_MONOTONIC.
int md_futex_wait(uint64_t addr, struct md_futex_key key, uint32_t expected, uint32_t bitset, int64_t deadline_ns,
                  bool realtime);
int md_futex_waitv(const struct md_futex_waitv_item *items, uint32_t count, int64_t deadline_ns, bool realtime);
int md_futex_wake(struct md_futex_key key, int count, uint32_t bitset);
int md_futex_requeue(uint64_t addr, struct md_futex_key key, int wake, struct md_futex_key key2, int requeue,
                     bool compare, uint32_t expected);
int md_futex_wake_op(struct md_futex_key key, int count, uint64_t addr2, struct md_futex_key key2, int count2,
                     uint32_t op);
// Priority-inheritance locks: the word holds the owner's thread id (priorities are not inherited).
int md_futex_lock_pi(uint64_t addr, struct md_futex_key key, uint32_t tid, bool try_only, int64_t deadline_ns,
                     bool realtime);
int md_futex_unlock_pi(uint64_t addr, struct md_futex_key key, uint32_t tid);
