#include "futex.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "syscall.h"
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1, FUTEX_REQUEUE = 3, FUTEX_CMP_REQUEUE = 4, FUTEX_WAKE_OP = 5,
       FUTEX_WAIT_BITSET = 9, FUTEX_WAKE_BITSET = 10, FUTEX_PRIVATE = 128, FUTEX_CLOCK_REALTIME = 256 };

SYS(futex) {
    UNUSED_ARGS;
    int op = (int)a1 & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);
    bool realtime = a1 & FUTEX_CLOCK_REALTIME;
    const struct md_linux_timespec *t = G(a3);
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
    int sig = (int)a2;
    if (sig < 0 || sig > MD_NSIG) return -MD_EINVAL;
    if (sig && (int)a1 == ctx->thread->tid) md_signal_raise_thread(ctx, sig);
    else if (sig) md_signal_send(p, sig, -6, p->pid);
    return 0;
}

SYS(tkill) { return sys_tgkill(ctx, (uint64_t)PROC(ctx)->pid, a0, a1, a3, a4, a5); }

void md_sys_init_thread(void) {
    REG(98, futex); REG(131, tgkill); REG(130, tkill);
}
