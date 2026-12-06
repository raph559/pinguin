#include "futex.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "mm.h"
#include "syscall.h"
#include <string.h>
#include "threads.h"
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1, FUTEX_REQUEUE = 3, FUTEX_CMP_REQUEUE = 4, FUTEX_WAKE_OP = 5,
       FUTEX_LOCK_PI = 6, FUTEX_UNLOCK_PI = 7, FUTEX_TRYLOCK_PI = 8, FUTEX_LOCK_PI2 = 13,
       FUTEX_WAIT_BITSET = 9, FUTEX_WAKE_BITSET = 10, FUTEX_PRIVATE = 128, FUTEX_CLOCK_REALTIME = 256 };

SYS(futex) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    a0 = md_mm_low_to_host(p, a0);
    int op = (int)a1 & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);
    bool realtime = a1 & FUTEX_CLOCK_REALTIME;
    bool a3_is_timeout = op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET || op == FUTEX_LOCK_PI || op == FUTEX_LOCK_PI2;
    const struct md_linux_timespec *t = G(a3_is_timeout ? md_mm_low_to_host(p, a3) : a3);
    if (op == FUTEX_REQUEUE || op == FUTEX_CMP_REQUEUE || op == FUTEX_WAKE_OP) a4 = md_mm_low_to_host(p, a4);
    switch (op) {
    case FUTEX_WAIT: {
        int64_t deadline = -1;
        if (t) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            deadline = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + t->tv_sec * 1000000000 + t->tv_nsec;
        }
        return md_futex_wait(a0, (uint32_t)a2, ~0u, deadline, false);
    }
    case FUTEX_WAIT_BITSET:
        return md_futex_wait(a0, (uint32_t)a2, (uint32_t)a5, t ? t->tv_sec * 1000000000 + t->tv_nsec : -1, realtime);
    case FUTEX_LOCK_PI:  // its deadline is on the realtime clock, LOCK_PI2's on the one the flag names
    case FUTEX_LOCK_PI2: {
        int64_t deadline = t ? t->tv_sec * 1000000000 + t->tv_nsec : -1;
        int r = md_futex_lock_pi(a0, (uint32_t)ctx->thread->tid, false, deadline, op == FUTEX_LOCK_PI || realtime);
        if (r == -MD_EINTR) ctx->thread->restart_always = true;  // Linux restarts these whatever the handler says
        return r;
    }
    case FUTEX_TRYLOCK_PI:
        return md_futex_lock_pi(a0, (uint32_t)ctx->thread->tid, true, -1, false);
    case FUTEX_UNLOCK_PI:
        return md_futex_unlock_pi(a0, (uint32_t)ctx->thread->tid);
    case FUTEX_WAKE:
        return md_futex_wake(a0, (int)a2, ~0u);
    case FUTEX_WAKE_BITSET:
        return md_futex_wake(a0, (int)a2, (uint32_t)a5);
    case FUTEX_REQUEUE:
        return md_futex_requeue(a0, (int)a2, a4, (int)a3, false, 0);
    case FUTEX_CMP_REQUEUE:
        return md_futex_requeue(a0, (int)a2, a4, (int)a3, true, (uint32_t)a5);
    case FUTEX_WAKE_OP:
        return md_futex_wake_op(a0, (int)a2, a4, (int)a3, (uint32_t)a5);
    default:
        return -MD_ENOSYS;
    }
}

SYS(tgkill) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    if ((int)a0 != p->pid) return -MD_ESRCH;
    return md_signal_send_thread(p, (int)a1, (int)a2, -6, p->pid);  // SI_TKILL
}

SYS(tkill) { return sys_tgkill(ctx, (uint64_t)PROC(ctx)->pid, a0, a1, a3, a4, a5); }

long (*md_clone_process)(md_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                         uint64_t child_tid);

SYS(clone) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    a2 = md_mm_low_to_host(p, a2);
    a4 = md_mm_low_to_host(p, a4);
    if (a0 & 0x10000) return md_clone_thread(ctx, a0, a1, a2, a3, a4);  // CLONE_THREAD
    return md_clone_process ? md_clone_process(ctx, a0, a1, a2, a3, a4) : -MD_ENOSYS;
}

// clone3 takes a struct: the exit signal moves out of the flags and the stack comes as a base and a size.
SYS(clone3) {
    UNUSED_ARGS;
    struct clone_args_l {
        uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    } args = {0};
    if (a1 < 64) return -MD_EINVAL;
    memcpy(&args, (const void *)(uintptr_t)a0, sizeof(args));
    // CLONE_PIDFD, CLONE_INTO_CGROUP and set_tid are not supported; glibc falls back to clone.
    if ((args.flags & 0x1000) || (args.flags >> 32) || (args.flags & 0xff) || args.exit_signal > 64) return -MD_ENOSYS;
    uint64_t flags = args.flags | args.exit_signal;
    uint64_t sp = args.stack ? args.stack + args.stack_size : 0;
    return sys_clone(ctx, flags, sp, args.parent_tid, args.tls, args.child_tid, 0);
}

void md_sys_init_thread(void) {
    REG(220, clone); REG(435, clone3);
    REG(98, futex); REG(131, tgkill); REG(130, tkill);
}
