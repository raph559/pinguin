#pragma once
#include "proc.h"

#define PINGUIN_SIG_BIT(sig) (1ull << ((sig) - 1))

enum {
    PINGUIN_SIGHUP = 1, PINGUIN_SIGINT = 2, PINGUIN_SIGQUIT = 3, PINGUIN_SIGILL = 4, PINGUIN_SIGTRAP = 5, PINGUIN_SIGABRT = 6, PINGUIN_SIGBUS = 7,
    PINGUIN_SIGFPE = 8, PINGUIN_SIGKILL = 9, PINGUIN_SIGUSR1 = 10, PINGUIN_SIGSEGV = 11, PINGUIN_SIGUSR2 = 12, PINGUIN_SIGPIPE = 13,
    PINGUIN_SIGALRM = 14, PINGUIN_SIGTERM = 15, PINGUIN_SIGCHLD = 17, PINGUIN_SIGCONT = 18, PINGUIN_SIGSTOP = 19, PINGUIN_SIGTSTP = 20,
    PINGUIN_SIGTTIN = 21, PINGUIN_SIGTTOU = 22, PINGUIN_SIGURG = 23, PINGUIN_SIGWINCH = 28,
};

enum { PINGUIN_SA_NOCLDSTOP = 1, PINGUIN_SA_NOCLDWAIT = 2, PINGUIN_SA_SIGINFO = 4, PINGUIN_SA_RESTORER = 0x04000000,
       PINGUIN_SA_ONSTACK = 0x08000000, PINGUIN_SA_RESTART = 0x10000000, PINGUIN_SA_NODEFER = 0x40000000,
       PINGUIN_SA_RESETHAND = 0x80000000u };

// Marks a signal pending on the calling thread (synchronous causes such as SIGPIPE).
void pinguin_signal_raise_thread(pinguin_ctx *ctx, int sig);
// Sends a signal to a process; picks a thread that does not block it. Returns 0 or -errno.
int pinguin_signal_send(struct pinguin_proc *p, int sig, int code, int from_pid);
// The same for one thread of p; ESRCH when it has no thread tid.
int pinguin_signal_send_thread(struct pinguin_proc *p, int tid, int sig, int code, int from_pid);
// Delivers pending unblocked signals on return to guest code. Returns false when the thread must stop.
bool pinguin_signal_deliver_pending(pinguin_ctx *ctx);
// rt_sigreturn: restores the context saved by the last delivery.
long pinguin_signal_return(pinguin_ctx *ctx);
// Nonzero while the current guest thread has a deliverable signal: -PINGUIN_EINTR.
int pinguin_signal_interrupt_check(void);
void pinguin_signal_init_thread(pinguin_ctx *ctx);
// Guest context of the calling host thread, or NULL.
pinguin_ctx *pinguin_current_ctx(void);
// The calling host thread's guest thread has ended: pinguin_current_ctx returns NULL from now on.
void pinguin_signal_forget_thread(void);
