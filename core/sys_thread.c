#include "futex.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "procs.h"
#include "syscall.h"
#include <stdio.h>
#include <string.h>
#include "threads.h"
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1, FUTEX_REQUEUE = 3, FUTEX_CMP_REQUEUE = 4, FUTEX_WAKE_OP = 5,
       FUTEX_LOCK_PI = 6, FUTEX_UNLOCK_PI = 7, FUTEX_TRYLOCK_PI = 8, FUTEX_LOCK_PI2 = 13,
       FUTEX_WAIT_BITSET = 9, FUTEX_WAKE_BITSET = 10, FUTEX_PRIVATE = 128, FUTEX_CLOCK_REALTIME = 256,
       FUTEX_32 = 2, FUTEX_SIZE_MASK = 3 };

SYS(futex) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    a0 = pinguin_mm_low_to_host(p, a0);
    bool shared = !(a1 & FUTEX_PRIVATE);
    int op = (int)a1 & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);
    bool realtime = a1 & FUTEX_CLOCK_REALTIME;
    bool a3_is_timeout = op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET || op == FUTEX_LOCK_PI || op == FUTEX_LOCK_PI2;
    const struct pinguin_linux_timespec *t = G(a3_is_timeout ? pinguin_mm_low_to_host(p, a3) : a3);
    if (op == FUTEX_REQUEUE || op == FUTEX_CMP_REQUEUE || op == FUTEX_WAKE_OP) a4 = pinguin_mm_low_to_host(p, a4);
    struct pinguin_futex_key key = pinguin_mm_futex_key(p, a0, shared);
    switch (op) {
    case FUTEX_WAIT: {
        int64_t deadline = -1;
        if (t) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            deadline = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + t->tv_sec * 1000000000 + t->tv_nsec;
        }
        return pinguin_futex_wait(a0, key, (uint32_t)a2, ~0u, deadline, false);
    }
    case FUTEX_WAIT_BITSET:
        return pinguin_futex_wait(a0, key, (uint32_t)a2, (uint32_t)a5, t ? t->tv_sec * 1000000000 + t->tv_nsec : -1, realtime);
    case FUTEX_LOCK_PI:  // its deadline is on the realtime clock, LOCK_PI2's on the one the flag names
    case FUTEX_LOCK_PI2: {
        int64_t deadline = t ? t->tv_sec * 1000000000 + t->tv_nsec : -1;
        int r = pinguin_futex_lock_pi(a0, key, (uint32_t)ctx->thread->tid, false, deadline, op == FUTEX_LOCK_PI || realtime);
        if (r == -PINGUIN_EINTR) ctx->thread->restart_always = true;  // Linux restarts these whatever the handler says
        return r;
    }
    case FUTEX_TRYLOCK_PI:
        return pinguin_futex_lock_pi(a0, key, (uint32_t)ctx->thread->tid, true, -1, false);
    case FUTEX_UNLOCK_PI:
        return pinguin_futex_unlock_pi(a0, key, (uint32_t)ctx->thread->tid);
    case FUTEX_WAKE:
        return pinguin_futex_wake(key, (int)a2, ~0u);
    case FUTEX_WAKE_BITSET:
        return pinguin_futex_wake(key, (int)a2, (uint32_t)a5);
    case FUTEX_REQUEUE:
        return pinguin_futex_requeue(a0, key, (int)a2, pinguin_mm_futex_key(p, a4, shared), (int)a3, false, 0);
    case FUTEX_CMP_REQUEUE:
        return pinguin_futex_requeue(a0, key, (int)a2, pinguin_mm_futex_key(p, a4, shared), (int)a3, true, (uint32_t)a5);
    case FUTEX_WAKE_OP:
        return pinguin_futex_wake_op(key, (int)a2, a4, pinguin_mm_futex_key(p, a4, shared), (int)a3, (uint32_t)a5);
    default:
        return -PINGUIN_ENOSYS;
    }
}

struct linux_futex_waitv {
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct linux_futex_waitv) == 24, "futex_waitv");

// Linux 5.16+ futex_waitv(waiters, nr_futexes, flags, timeout, clockid): used by Proton/Wine fsync.
SYS(futex_waitv) {
    UNUSED_ARGS;
    if (a2 != 0 || a1 == 0 || a1 > PINGUIN_FUTEX_WAITV_MAX || !a0) return -PINGUIN_EINVAL;
    if (a4 != 0 && a4 != 1) return -PINGUIN_EINVAL;  // CLOCK_REALTIME (0) or CLOCK_MONOTONIC (1)
    struct pinguin_proc *p = PROC(ctx);
    const struct linux_futex_waitv *in = G(pinguin_mm_low_to_host(p, a0));
    const struct pinguin_linux_timespec *t = a3 ? G(pinguin_mm_low_to_host(p, a3)) : NULL;
    int64_t deadline = -1;
    if (t) {
        if (t->tv_sec < 0 || t->tv_nsec < 0 || t->tv_nsec >= 1000000000) return -PINGUIN_EINVAL;
        deadline = t->tv_sec * 1000000000ll + t->tv_nsec;
    }
    struct pinguin_futex_waitv_item items[PINGUIN_FUTEX_WAITV_MAX];
    for (uint32_t i = 0; i < (uint32_t)a1; i++) {
        uint32_t fl = in[i].flags;
        if (in[i].reserved != 0) return -PINGUIN_EINVAL;
        if ((fl & ~(FUTEX_SIZE_MASK | FUTEX_PRIVATE)) != 0) return -PINGUIN_EINVAL;
        if ((fl & FUTEX_SIZE_MASK) != FUTEX_32) return -PINGUIN_EINVAL;
        if (!in[i].uaddr || (in[i].uaddr & 3)) return -PINGUIN_EINVAL;
        uint64_t addr = pinguin_mm_low_to_host(p, in[i].uaddr);
        items[i].addr = addr;
        items[i].key = pinguin_mm_futex_key(p, addr, !(fl & FUTEX_PRIVATE));
        items[i].expected = (uint32_t)in[i].val;
    }
    return pinguin_futex_waitv(items, (uint32_t)a1, deadline, a4 == 0);
}

SYS(tgkill) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    if ((int)a0 != p->pid) return -PINGUIN_ESRCH;
    return pinguin_signal_send_thread(p, (int)a1, (int)a2, -6, p->pid);  // SI_TKILL
}

SYS(tkill) { return sys_tgkill(ctx, (uint64_t)PROC(ctx)->pid, a0, a1, a3, a4, a5); }

long (*pinguin_clone_process)(pinguin_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                         uint64_t child_tid);

SYS(clone) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    a2 = pinguin_mm_low_to_host(p, a2);
    a4 = pinguin_mm_low_to_host(p, a4);
    // During a reply turn a new thread runs with the turn and parks between turns (procs.c). Sharing the memory with
    // another process, or a fork from a thread of the turn, still waits for the child to exec or exit; the forking
    // thread itself may start a second child on a separate snapshot.
    bool on_turn = pinguin_fork_on_turn(ctx->thread);
    bool turn_thread = on_turn && (a0 & 0x10000) && pinguin_fork_turn_child(p);
    if (on_turn && !turn_thread && ((a0 & (0x10000 | 0x100)) || !ctx->thread->in_fork_turn)) {
        char what[64];
        snprintf(what, sizeof(what), "clone (flags 0x%llx)", (unsigned long long)a0);
        pinguin_fork_turn_end(ctx, what);
    }
    if (a0 & 0x10000) return pinguin_clone_thread(ctx, a0, a1, a2, a3, a4, turn_thread);  // CLONE_THREAD
    return pinguin_clone_process ? pinguin_clone_process(ctx, a0, a1, a2, a3, a4) : -PINGUIN_ENOSYS;
}

// clone3 takes a struct: the exit signal moves out of the flags and the stack comes as a base and a size.
SYS(clone3) {
    UNUSED_ARGS;
    struct clone_args_l {
        uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    } args = {0};
    if (a1 < 64) return -PINGUIN_EINVAL;
    memcpy(&args, (const void *)(uintptr_t)a0, sizeof(args));
    // CLONE_PIDFD, CLONE_INTO_CGROUP and set_tid are not supported; glibc falls back to clone.
    if ((args.flags & 0x1000) || (args.flags >> 32) || (args.flags & 0xff) || args.exit_signal > 64) return -PINGUIN_ENOSYS;
    uint64_t flags = args.flags | args.exit_signal;
    uint64_t sp = args.stack ? args.stack + args.stack_size : 0;
    return sys_clone(ctx, flags, sp, args.parent_tid, args.tls, args.child_tid, 0);
}

void pinguin_sys_init_thread(void) {
    REG(220, clone); REG(435, clone3);
    REG(98, futex); REG(449, futex_waitv); REG(131, tgkill); REG(130, tkill);
}
