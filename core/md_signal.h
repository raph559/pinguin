#pragma once
#include "proc.h"

#define MD_SIG_BIT(sig) (1ull << ((sig) - 1))

enum {
    MD_SIGHUP = 1, MD_SIGINT = 2, MD_SIGQUIT = 3, MD_SIGILL = 4, MD_SIGTRAP = 5, MD_SIGABRT = 6, MD_SIGBUS = 7,
    MD_SIGFPE = 8, MD_SIGKILL = 9, MD_SIGUSR1 = 10, MD_SIGSEGV = 11, MD_SIGUSR2 = 12, MD_SIGPIPE = 13,
    MD_SIGALRM = 14, MD_SIGTERM = 15, MD_SIGCHLD = 17, MD_SIGCONT = 18, MD_SIGSTOP = 19, MD_SIGTSTP = 20,
    MD_SIGTTIN = 21, MD_SIGTTOU = 22, MD_SIGURG = 23, MD_SIGWINCH = 28,
};

enum { MD_SA_NOCLDSTOP = 1, MD_SA_NOCLDWAIT = 2, MD_SA_SIGINFO = 4, MD_SA_RESTORER = 0x04000000,
       MD_SA_ONSTACK = 0x08000000, MD_SA_RESTART = 0x10000000, MD_SA_NODEFER = 0x40000000,
       MD_SA_RESETHAND = 0x80000000u };

// Marks a signal pending on the calling thread (synchronous causes such as SIGPIPE).
void md_signal_raise_thread(md_ctx *ctx, int sig);
// Sends a signal to a process; picks a thread that does not block it. Returns 0 or -errno.
int md_signal_send(struct md_proc *p, int sig, int code, int from_pid);
// The same for one thread of p; ESRCH when it has no thread tid.
int md_signal_send_thread(struct md_proc *p, int tid, int sig, int code, int from_pid);
// Delivers pending unblocked signals on return to guest code. Returns false when the thread must stop.
bool md_signal_deliver_pending(md_ctx *ctx);
// rt_sigreturn: restores the context saved by the last delivery.
long md_signal_return(md_ctx *ctx);
// Nonzero while the current guest thread has a deliverable signal: -MD_EINTR.
int md_signal_interrupt_check(void);
void md_signal_init_thread(md_ctx *ctx);
// Guest context of the calling host thread, or NULL.
md_ctx *md_current_ctx(void);
// The calling host thread's guest thread has ended: md_current_ctx returns NULL from now on.
void md_signal_forget_thread(void);
