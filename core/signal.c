#include "md_signal.h"
#include "linux_abi.h"
#include <stdatomic.h>

void md_signal_raise_thread(md_ctx *ctx, int sig) {
    __atomic_or_fetch(&ctx->thread->pending, MD_SIG_BIT(sig), __ATOMIC_SEQ_CST);
}

int md_signal_send(struct md_proc *p, int sig, int code, int from_pid) {
    (void)code;
    (void)from_pid;
    if (sig < 0 || sig > MD_NSIG) return -MD_EINVAL;
    if (sig == 0) return 0;
    __atomic_or_fetch(&p->pending, MD_SIG_BIT(sig), __ATOMIC_SEQ_CST);
    return 0;
}

static _Thread_local md_ctx *current_ctx;

void md_signal_init_thread(md_ctx *ctx) {
    current_ctx = ctx;
}

md_ctx *md_current_ctx(void) {
    return current_ctx;
}

int md_signal_interrupt_check(void) {
    md_ctx *ctx = current_ctx;
    if (!ctx) return 0;
    if (__atomic_load_n(&ctx->thread->proc->exiting, __ATOMIC_ACQUIRE)) return -MD_EINTR;
    uint64_t pending = (ctx->thread->pending | ctx->thread->proc->pending) & ~ctx->thread->sigmask;
    return pending ? -MD_EINTR : 0;
}

// Until handlers run, a pending fatal signal ends the process with its default action.
bool md_signal_deliver_pending(md_ctx *ctx) {
    const uint64_t synchronous = MD_SIG_BIT(MD_SIGILL) | MD_SIG_BIT(MD_SIGTRAP) | MD_SIG_BIT(MD_SIGSEGV) |
                                 MD_SIG_BIT(MD_SIGBUS) | MD_SIG_BIT(MD_SIGFPE);
    // A blocked synchronous fault still ends the process, as on Linux.
    uint64_t pending = (ctx->thread->pending | ctx->thread->proc->pending) & (~ctx->thread->sigmask | synchronous);
    for (int sig = 1; sig <= MD_NSIG; sig++) {
        if (!(pending & MD_SIG_BIT(sig))) continue;
        if ((synchronous & MD_SIG_BIT(sig)) || sig == MD_SIGPIPE || sig == MD_SIGABRT) {
            ctx->thread->proc->exit_status = sig;
            ctx->terminate = 1;
            return false;
        }
    }
    return true;
}
