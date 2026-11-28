#include "linux_abi.h"
#include "md_signal.h"
#include "procs.h"
#include "syscall.h"
#include <stdlib.h>
#include <string.h>

#define G(p) ((void *)(uintptr_t)(p))

extern long (*md_clone_process)(md_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                                uint64_t child_tid);

static long clone_process(md_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                          uint64_t child_tid) {
    // A vfork child with its own stack still runs in the parent's memory, which the freeze already provides.
    if (flags & 0x100) md_log(ctx->thread->proc, "clone with CLONE_VM but without CLONE_THREAD: handled as fork");
    long pid = md_proc_fork(ctx, flags, child_tid);
    if (pid > 0 && (flags & 0x00100000)) *(int32_t *)G(parent_tid) = (int32_t)pid;  // CLONE_PARENT_SETTID
    (void)stack;
    (void)tls;
    return pid;
}

SYS(execve) {
    UNUSED_ARGS;
    return md_proc_execve(ctx, G(a0), G(a1), G(a2));
}

SYS(execveat) {
    UNUSED_ARGS;
    if ((int)a0 != MD_AT_FDCWD && ((const char *)G(a1))[0] != '/') return -MD_ENOSYS;
    return md_proc_execve(ctx, G(a1), G(a2), G(a3));
}

SYS(wait4) {
    UNUSED_ARGS;
    int status = 0;
    long r = md_proc_wait(ctx, (int)a0, &status, (int)a2, NULL);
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
    default: return -MD_EINVAL;
    }
    int status = 0;
    struct md_proc *info = NULL;
    long r = md_proc_wait(ctx, pid, &status, (int)a3 & (1 | 0x01000000), &info);
    struct linux_siginfo *si = G(a2);
    if (si) memset(si, 0, sizeof(*si));
    if (r > 0 && si) {
        si->signo = MD_SIGCHLD;
        si->pid = (int32_t)r;
        si->uid = 1000;
        if (status & 0x7f) { si->code = 2; si->status = status & 0x7f; }  // CLD_KILLED
        else { si->code = 1; si->status = (status >> 8) & 0xff; }       // CLD_EXITED
    }
    if (info && !((int)a3 & 0x01000000)) md_proc_free(info);
    return r > 0 ? 0 : r;
}

SYS(getpgid) {
    UNUSED_ARGS;
    if (!a0) return PROC(ctx)->pgid;
    struct md_proc *p = md_procs_find((int)a0);
    return p ? p->pgid : -MD_ESRCH;
}

SYS(setpgid) {
    UNUSED_ARGS;
    struct md_proc *p = a0 ? md_procs_find((int)a0) : PROC(ctx);
    if (!p) return -MD_ESRCH;
    p->pgid = a1 ? (int)a1 : p->pid;
    return 0;
}

SYS(getsid) {
    UNUSED_ARGS;
    if (!a0) return PROC(ctx)->sid;
    struct md_proc *p = md_procs_find((int)a0);
    return p ? p->sid : -MD_ESRCH;
}

SYS(setsid) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    if (p->pgid == p->pid) return -MD_EPERM;
    p->sid = p->pgid = p->pid;
    return p->sid;
}

struct kill_args { int pgid, sig, self, sent; };

static void kill_group(struct md_proc *p, void *arg) {
    struct kill_args *k = arg;
    if (k->pgid == 0 ? p->pid > 1 && p->pid != k->self : p->pgid == k->pgid) {
        md_signal_send(p, k->sig, 0, k->self);
        k->sent++;
    }
}

SYS(kill) {
    UNUSED_ARGS;
    int pid = (int)a0, sig = (int)a1;
    if (sig < 0 || sig > MD_NSIG) return -MD_EINVAL;
    struct md_proc *self = PROC(ctx);
    if (pid > 0) {
        struct md_proc *p = pid == self->pid ? self : md_procs_find(pid);
        if (!p || p->state == MD_PROC_ZOMBIE) return p ? 0 : -MD_ESRCH;
        return md_signal_send(p, sig, 0, self->pid);
    }
    struct kill_args k = {pid == 0 ? self->pgid : pid == -1 ? 0 : -pid, sig, self->pid, 0};
    if (pid == 0 && !k.pgid) k.pgid = self->pgid;
    md_procs_for_each(kill_group, &k);
    if (pid == -1 || pid == 0) md_signal_send(self, sig, 0, self->pid);
    return k.sent || pid == -1 || pid == 0 ? 0 : -MD_ESRCH;
}

void md_sys_init_proc(void) {
    md_clone_process = clone_process;
    REG(221, execve); REG(281, execveat); REG(260, wait4); REG(95, waitid); REG(155, getpgid); REG(154, setpgid);
    REG(156, getsid); REG(157, setsid); REG(129, kill);
}
