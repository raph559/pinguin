#include "ipc_trace.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "procs.h"
#include "syscall.h"
#include <stdlib.h>
#include <string.h>

#define G(p) ((void *)(uintptr_t)(p))

extern long (*pinguin_clone_process)(pinguin_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                                uint64_t child_tid);

static long clone_process(pinguin_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                          uint64_t child_tid) {
    long pid = pinguin_proc_fork(ctx, flags, child_tid, stack, tls);
    if (pid > 0 && (flags & 0x00100000)) *(int32_t *)G(parent_tid) = (int32_t)pid;  // CLONE_PARENT_SETTID
    return pid;
}

SYS(execve) {
    UNUSED_ARGS;
    return pinguin_proc_execve(ctx, G(a0), G(a1), G(a2));
}

SYS(execveat) {
    UNUSED_ARGS;
    if ((int)a0 != PINGUIN_AT_FDCWD && ((const char *)G(a1))[0] != '/') return -PINGUIN_ENOSYS;
    return pinguin_proc_execve(ctx, G(a1), G(a2), G(a3));
}

SYS(wait4) {
    UNUSED_ARGS;
    int status = 0;
    long r = pinguin_proc_wait(ctx, (int)a0, &status, (int)a2);
    if (r > 0 && a1) *(int *)G(a1) = status;
    if (r >= 0 && a3) memset(G(a3), 0, 144);
    return r;
}

struct linux_siginfo { int32_t signo, errno_, code, pad; int32_t pid, uid, status, pad2; char rest[96]; };

SYS(waitid) {
    UNUSED_ARGS;
    int idtype = (int)a0, pid;
    switch (idtype) {
    case 0: pid = -1; break;                 // P_ALL
    case 1: pid = (int)a1; break;            // P_PID
    case 2: pid = a1 ? -(int)a1 : 0; break;  // P_PGID
    default: return -PINGUIN_EINVAL;
    }
    int status = 0;
    long r = pinguin_proc_wait(ctx, pid, &status, (int)a3 & (1 | 0x01000000));
    struct linux_siginfo *si = G(a2);
    if (si) memset(si, 0, sizeof(*si));
    if (r > 0 && si) {
        si->signo = PINGUIN_SIGCHLD;
        si->pid = (int32_t)r;
        si->uid = 1000;
        if (status & 0x7f) { si->code = 2; si->status = status & 0x7f; }  // CLD_KILLED
        else { si->code = 1; si->status = (status >> 8) & 0xff; }       // CLD_EXITED
    }
    return r > 0 ? 0 : r;
}

SYS(getpgid) {
    UNUSED_ARGS;
    if (!a0) return PROC(ctx)->pgid;
    struct pinguin_proc *p __attribute__((cleanup(pinguin_proc_drop))) = pinguin_procs_find((int)a0);
    return p ? p->pgid : -PINGUIN_ESRCH;
}

SYS(setpgid) {
    UNUSED_ARGS;
    struct pinguin_proc *p __attribute__((cleanup(pinguin_proc_drop))) = a0 ? pinguin_procs_find((int)a0) : pinguin_proc_ref(PROC(ctx));
    if (!p) return -PINGUIN_ESRCH;
    p->pgid = a1 ? (int)a1 : p->pid;
    return 0;
}

SYS(getsid) {
    UNUSED_ARGS;
    if (!a0) return PROC(ctx)->sid;
    struct pinguin_proc *p __attribute__((cleanup(pinguin_proc_drop))) = pinguin_procs_find((int)a0);
    return p ? p->sid : -PINGUIN_ESRCH;
}

SYS(setsid) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    if (p->pgid == p->pid) return -PINGUIN_EPERM;
    p->sid = p->pgid = p->pid;
    return p->sid;
}

struct kill_args { int pgid, sig, self, sent; };

static void kill_group(struct pinguin_proc *p, void *arg) {
    struct kill_args *k = arg;
    if (k->pgid == 0 ? p->pid > 1 && p->pid != k->self : p->pgid == k->pgid) {
        pinguin_signal_send(p, k->sig, 0, k->self);
        k->sent++;
    }
}

SYS(kill) {
    UNUSED_ARGS;
    int pid = (int)a0, sig = (int)a1;
    if (sig < 0 || sig > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    struct pinguin_proc *self = PROC(ctx);
    if (sig && getenv("PINGUIN_NATIVE_LOG_EXITS")) pinguin_log(self, "pid %d sends signal %d to %d", self->pid, sig, pid);
    if (pid > 0) {
        struct pinguin_proc *p __attribute__((cleanup(pinguin_proc_drop))) = pid == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find(pid);
        bool gone = !p || p->state == PINGUIN_PROC_ZOMBIE;
        long result = gone ? (p ? 0 : -PINGUIN_ESRCH) : pinguin_signal_send(p, sig, 0, self->pid);
        if (pinguin_ipc_trace && sig == 9 && __atomic_fetch_add(&self->ipc_kills, 1, __ATOMIC_RELAXED) < 8)
            pinguin_log(self, "ipc kill: pid %d target %d %s result %ld", self->pid, pid,
                        !p ? "absent" : gone ? "zombie" : "submitted", result);
        return result;
    }
    struct kill_args k = {pid == 0 ? self->pgid : pid == -1 ? 0 : -pid, sig, self->pid, 0};
    if (pid == 0 && !k.pgid) k.pgid = self->pgid;
    pinguin_procs_for_each(kill_group, &k);
    if (pid == -1 || pid == 0) pinguin_signal_send(self, sig, 0, self->pid);
    return k.sent || pid == -1 || pid == 0 ? 0 : -PINGUIN_ESRCH;
}

void pinguin_sys_init_proc(void) {
    pinguin_clone_process = clone_process;
    REG(221, execve); REG(281, execveat); REG(260, wait4); REG(95, waitid); REG(155, getpgid); REG(154, setpgid);
    REG(156, getsid); REG(157, setsid); REG(129, kill);
}
