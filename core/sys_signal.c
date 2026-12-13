#include "linux_abi.h"
#include "family.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "procs.h"
#include "syscall.h"
#include <string.h>
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

SYS(rt_sigaction) {
    UNUSED_ARGS;
    int sig = (int)a0;
    if (sig < 1 || sig > PINGUIN_NSIG || a3 != 8) return -PINGUIN_EINVAL;
    struct pinguin_proc *p = PROC(ctx);
    const struct pinguin_linux_sigaction *act = G(a1);
    struct pinguin_linux_sigaction *old = G(a2);
    if (act && (sig == PINGUIN_SIGKILL || sig == PINGUIN_SIGSTOP)) return -PINGUIN_EINVAL;
    pthread_mutex_lock(&p->lock);
    if (old) *old = p->actions[sig];
    if (act) p->actions[sig] = *act;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

SYS(rt_sigprocmask) {
    UNUSED_ARGS;
    if (a3 != 8) return -PINGUIN_EINVAL;
    struct pinguin_thread *t = ctx->thread;
    const uint64_t *set = G(a1);
    uint64_t *old = G(a2);
    uint64_t previous = t->sigmask;
    if (set) {
        uint64_t s = *set & ~(PINGUIN_SIG_BIT(PINGUIN_SIGKILL) | PINGUIN_SIG_BIT(PINGUIN_SIGSTOP));
        switch (a0) {
        case 0: t->sigmask |= s; break;
        case 1: t->sigmask &= ~s; break;
        case 2: t->sigmask = s; break;
        default: return -PINGUIN_EINVAL;
        }
    }
    if (old) *old = previous;
    return 0;
}

struct linux_stack { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; };

SYS(sigaltstack) {
    UNUSED_ARGS;
    struct pinguin_thread *t = ctx->thread;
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
    return pinguin_signal_return(ctx);
}

SYS(rt_sigsuspend) {
    UNUSED_ARGS;
    struct pinguin_thread *t = ctx->thread;
    uint64_t saved = t->sigmask;
    t->sigmask = *(const uint64_t *)G(a0) & ~(PINGUIN_SIG_BIT(PINGUIN_SIGKILL) | PINGUIN_SIG_BIT(PINGUIN_SIGSTOP));
    while (!pinguin_signal_interrupt_check()) {
        struct timespec pause = {0, 5 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    // Delivery runs the handler with the suspend mask and saves the caller's mask in the frame.
    t->suspend_saved_mask = saved;
    t->suspend_mask_active = true;
    return -PINGUIN_EINTR;
}

SYS(rt_sigtimedwait) {
    UNUSED_ARGS;
    if (a3 != 8) return -PINGUIN_EINVAL;
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    uint64_t set = *(const uint64_t *)G(a0);
    const struct pinguin_linux_timespec *timeout = G(a2);
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        uint64_t mine = t->pending & set, shared = p->pending & set;
        if (mine | shared) {
            pinguin_family_hold(t);
            int sig = __builtin_ctzll(mine ? mine : shared) + 1;
            if (mine) __atomic_and_fetch(&t->pending, ~PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
            else __atomic_and_fetch(&p->pending, ~PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
            if (a1) {
                int32_t *info = G(a1);
                memset(info, 0, 128);
                info[0] = sig;
                pthread_mutex_lock(&p->lock);
                info[2] = p->siginfo_code[sig];
                info[4] = p->siginfo_pid[sig];
                pthread_mutex_unlock(&p->lock);
                info[5] = 1000;
            }
            return sig;
        }
        if (timeout) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t waited = (now.tv_sec - start.tv_sec) * 1000000000 + (now.tv_nsec - start.tv_nsec);
            if (waited >= timeout->tv_sec * 1000000000 + timeout->tv_nsec) return -PINGUIN_EAGAIN;
        }
        if (pinguin_signal_interrupt_check()) return -PINGUIN_EINTR;
        struct timespec pause = {0, 2 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
}

SYS(rt_sigqueueinfo) {
    UNUSED_ARGS;
    int pid = (int)a0, sig = (int)a1;
    if (sig < 0 || sig > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    struct pinguin_proc *self = PROC(ctx);
    const int32_t *uinfo = a2 ? G(pinguin_mm_low_to_host(self, a2)) : NULL;
    int code = uinfo ? uinfo[2] : -1;  // SI_QUEUE
    struct pinguin_proc *target __attribute__((cleanup(pinguin_proc_drop))) =
        pid == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find(pid);
    if (!target || target->state == PINGUIN_PROC_ZOMBIE) return target ? 0 : -PINGUIN_ESRCH;
    return pinguin_signal_send(target, sig, code, self->pid);
}

SYS(rt_tgsigqueueinfo) {
    UNUSED_ARGS;
    int pid = (int)a0, tid = (int)a1, sig = (int)a2;
    if (sig < 0 || sig > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    struct pinguin_proc *self = PROC(ctx);
    const int32_t *uinfo = a3 ? G(pinguin_mm_low_to_host(self, a3)) : NULL;
    int code = uinfo ? uinfo[2] : -1;  // SI_QUEUE
    struct pinguin_proc *target __attribute__((cleanup(pinguin_proc_drop))) =
        pid == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find(pid);
    if (!target || target->state == PINGUIN_PROC_ZOMBIE) return -PINGUIN_ESRCH;
    return pinguin_signal_send_thread(target, tid, sig, code, self->pid);
}

void pinguin_sys_init_signal(void) {
    REG(137, rt_sigtimedwait); REG(138, rt_sigqueueinfo); REG(240, rt_tgsigqueueinfo);
    REG(139, rt_sigreturn); REG(133, rt_sigsuspend);
    REG(134, rt_sigaction); REG(135, rt_sigprocmask); REG(132, sigaltstack); REG(136, rt_sigpending);
}
