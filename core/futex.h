#pragma once
#include <stdbool.h>
#include <stdint.h>

// deadline_ns < 0 waits without a timeout; otherwise it is absolute on CLOCK_REALTIME or CLOCK_MONOTONIC.
int md_futex_wait(uint64_t addr, uint32_t expected, uint32_t bitset, int64_t deadline_ns, bool realtime);
int md_futex_wake(uint64_t addr, int count, uint32_t bitset);
int md_futex_requeue(uint64_t addr, int wake, uint64_t addr2, int requeue, bool compare, uint32_t expected);
int md_futex_wake_op(uint64_t addr, int count, uint64_t addr2, int count2, uint32_t op);
// Priority-inheritance locks: the word holds the owner's thread id (priorities are not inherited).
int md_futex_lock_pi(uint64_t addr, uint32_t tid, bool try_only, int64_t deadline_ns, bool realtime);
int md_futex_unlock_pi(uint64_t addr, uint32_t tid);
