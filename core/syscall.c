#include "syscall.h"
#include "hostcall.h"
#include "procs.h"
#include "linux_abi.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MAX_SYSCALL = 512 };
static md_sys_handler handlers[MAX_SYSCALL];
static const char *names[MAX_SYSCALL];
static atomic_bool reported[MAX_SYSCALL];

void md_sys_register(unsigned nr, const char *name, md_sys_handler h) {
    if (nr < MAX_SYSCALL) {
        handlers[nr] = h;
        names[nr] = name;
    }
}

void md_log(struct md_proc *p, const char *fmt, ...) {
    char line[1024];
    int n = snprintf(line, sizeof(line), "MD NATIVE ");
    va_list args;
    va_start(args, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, args);
    va_end(args);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    ssize_t ignored = write(p && p->log_fd >= 0 ? p->log_fd : 2, line, (size_t)n);
    (void)ignored;
}

static const char *const known_names[] = {
    [17] = "getcwd", [23] = "dup", [24] = "dup3", [25] = "fcntl", [29] = "ioctl", [43] = "statfs",
    [44] = "fstatfs", [56] = "openat", [57] = "close", [59] = "pipe2", [61] = "getdents64", [63] = "read",
    [64] = "write", [72] = "pselect6", [73] = "ppoll", [98] = "futex", [198] = "socket", [220] = "clone",
    [221] = "execve", [222] = "mmap", [260] = "wait4", [435] = "clone3",
};

int md_trace_syscalls = -1;
// MD_NATIVE_TRACE_ONLY=194,196 limits tracing to those syscall numbers.
static bool trace_only[MAX_SYSCALL], trace_filtered;

static void init_trace(void) {
    md_trace_syscalls = getenv("MD_NATIVE_TRACE") ? atoi(getenv("MD_NATIVE_TRACE")) : 0;
    const char *only = getenv("MD_NATIVE_TRACE_ONLY");
    for (char *end; only && *only; only = *end ? end + 1 : end) {
        long nr = strtol(only, &end, 10);
        if (end == only) break;
        if (nr >= 0 && nr < MAX_SYSCALL) trace_only[nr] = trace_filtered = true;
        if (!md_trace_syscalls) md_trace_syscalls = 1;
    }
}

long md_syscall(md_ctx *ctx) {
    unsigned nr = (unsigned)ctx->x[8];
    if (nr == MD_SYS_HOSTCALL) return md_hostcall(ctx);
    if (md_trace_syscalls < 0) init_trace();
    if (nr < MAX_SYSCALL && handlers[nr]) {
        uint64_t a0 = ctx->x[0];
        bool traced = md_trace_syscalls && (!trace_filtered || trace_only[nr]);
        ctx->thread->orig_x0 = a0;
        if (traced && md_trace_syscalls > 1)
            md_log(ctx->thread->proc, "pid %d enter %s(0x%llx, 0x%llx, 0x%llx)", ctx->thread->proc->pid, names[nr],
                   (unsigned long long)a0, (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2]);
        long r = handlers[nr](ctx, ctx->x[0], ctx->x[1], ctx->x[2], ctx->x[3], ctx->x[4], ctx->x[5]);
        ctx->thread->syscall_interrupted = r == -MD_EINTR && nr != 139 && nr != 133;
        md_wait_done(ctx);
        if (traced)
            md_log(ctx->thread->proc, "pid %d %s(0x%llx, 0x%llx, 0x%llx) = %ld", ctx->thread->proc->pid, names[nr],
                   (unsigned long long)a0, (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2], r);
        return r;
    }
    if (nr < MAX_SYSCALL && !atomic_exchange(&reported[nr], true)) {
        const char *name = nr < sizeof(known_names) / sizeof(known_names[0]) && known_names[nr] ? known_names[nr] : "?";
        md_log(ctx->thread ? ctx->thread->proc : NULL, "unimplemented syscall %u %s", nr, name);
    }
    return -MD_ENOSYS;
}

void md_sys_init_all(void) {
    static bool done;
    if (done) return;
    done = true;
    md_sys_init_misc();
    md_sys_init_signal();
    md_sys_init_fs();
    md_sys_init_mm();
    md_sys_init_thread();
    md_sys_init_proc();
    md_sys_init_poll();
    md_sys_init_timer();
    md_sys_init_net();
    md_sys_init_ipc();
}
