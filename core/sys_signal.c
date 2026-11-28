#include "linux_abi.h"
#include "md_signal.h"
#include "syscall.h"
#include <string.h>
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

SYS(rt_sigaction) {
    UNUSED_ARGS;
    int sig = (int)a0;
    if (sig < 1 || sig > MD_NSIG || a3 != 8) return -MD_EINVAL;
    struct md_proc *p = PROC(ctx);
    const struct md_linux_sigaction *act = G(a1);
    struct md_linux_sigaction *old = G(a2);
    if (act && (sig == MD_SIGKILL || sig == MD_SIGSTOP)) return -MD_EINVAL;
    pthread_mutex_lock(&p->lock);
    if (old) *old = p->actions[sig];
    if (act) p->actions[sig] = *act;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

SYS(rt_sigprocmask) {
    UNUSED_ARGS;
    if (a3 != 8) return -MD_EINVAL;
    struct md_thread *t = ctx->thread;
    const uint64_t *set = G(a1);
    uint64_t *old = G(a2);
    uint64_t previous = t->sigmask;
    if (set) {
        uint64_t s = *set & ~(MD_SIG_BIT(MD_SIGKILL) | MD_SIG_BIT(MD_SIGSTOP));
        switch (a0) {
        case 0: t->sigmask |= s; break;
        case 1: t->sigmask &= ~s; break;
        case 2: t->sigmask = s; break;
        default: return -MD_EINVAL;
        }
    }
    if (old) *old = previous;
    return 0;
}

struct linux_stack { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; };

SYS(sigaltstack) {
    UNUSED_ARGS;
    struct md_thread *t = ctx->thread;
    const struct linux_stack *ss = G(a0);
    struct linux_stack *old = G(a1);
    if (old) {
        old->sp = t->altstack_sp;
        old->size = t->altstack_size;
        old->flags = t->altstack_size ? 0 : 2;  // SS_DISABLE
    }
    if (ss) {
        if (ss->flags & 2) { t->altstack_sp = 0; t->altstack_size = 0; }
        else { t->altstack_sp = ss->sp; t->altstack_size = ss->size; }
    }
    return 0;
}

SYS(rt_sigpending) {
    UNUSED_ARGS;
    *(uint64_t *)G(a0) = ctx->thread->pending | ctx->thread->proc->pending;
    return 0;
}

SYS(rt_sigreturn) {
    UNUSED_ARGS;
    return md_signal_return(ctx);
}

SYS(rt_sigsuspend) {
    UNUSED_ARGS;
    struct md_thread *t = ctx->thread;
    uint64_t saved = t->sigmask;
    t->sigmask = *(const uint64_t *)G(a0) & ~(MD_SIG_BIT(MD_SIGKILL) | MD_SIG_BIT(MD_SIGSTOP));
    while (!md_signal_interrupt_check()) {
        struct timespec pause = {0, 5 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    // Delivery runs the handler with the suspend mask and saves the caller's mask in the frame.
    t->suspend_saved_mask = saved;
    t->suspend_mask_active = true;
    return -MD_EINTR;
}

void md_sys_init_signal(void) {
    REG(139, rt_sigreturn); REG(133, rt_sigsuspend);
    REG(134, rt_sigaction); REG(135, rt_sigprocmask); REG(132, sigaltstack); REG(136, rt_sigpending);
}
