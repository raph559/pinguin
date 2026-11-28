#include "syscall.h"
#include "host.h"
#include "hostcall.h"
#include "procs.h"
#include "linux_abi.h"
#include "md_signal.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
// MD_NATIVE_TRACE_ERRORS=1 logs failing syscalls (not the routine failures below), up to a limit.
static bool trace_errors;
static atomic_int error_lines;

// Syscalls whose first or second argument is a path, for the error trace: {number, index of the path argument}.
static const struct { unsigned nr, arg; } path_syscalls[] = {
    {34, 1}, {35, 1}, {36, 0}, {37, 1}, {38, 1}, {48, 1}, {53, 1}, {56, 1}, {78, 1}, {79, 1}, {88, 1},
    {276, 1}, {291, 1}, {439, 1},
};

// Failures programs meet all the time and handle: not worth a line.
static bool routine_failure(unsigned nr, long r) {
    if (r == -MD_EAGAIN || r == -MD_EINTR || r == -MD_ETIMEDOUT || r == -25 /* ENOTTY */) return true;
    if (r == -MD_ENOENT) return nr == 56 || nr == 79 || nr == 48 || nr == 439 || nr == 78 || nr == 291 || nr == 35;
    if (r == -MD_EEXIST) return nr == 34;
    if (r == -MD_EINVAL) return nr == 78;  // readlinkat on a file that is not a link
    return false;
}

static void trace_error(md_ctx *ctx, unsigned nr, long r) {
    if (atomic_fetch_add(&error_lines, 1) >= 3000) return;
    const char *path = NULL;
    if (r != -MD_EFAULT)
        for (size_t i = 0; i < sizeof(path_syscalls) / sizeof(path_syscalls[0]); i++)
            if (path_syscalls[i].nr == nr) path = (const char *)(uintptr_t)ctx->thread->orig_x[path_syscalls[i].arg];
    md_log(ctx->thread->proc, "pid %d tid %d: %s(0x%llx, 0x%llx, 0x%llx) failed with %ld%s%.160s%s", ctx->thread->proc->pid,
           ctx->thread->tid, names[nr] ? names[nr] : "?", (unsigned long long)ctx->thread->orig_x[0],
           (unsigned long long)ctx->thread->orig_x[1], (unsigned long long)ctx->thread->orig_x[2], r,
           path ? " (path \"" : "", path ? path : "", path ? "\")" : "");
}

static void init_trace(void) {
    md_trace_syscalls = getenv("MD_NATIVE_TRACE") ? atoi(getenv("MD_NATIVE_TRACE")) : 0;
    trace_errors = getenv("MD_NATIVE_TRACE_ERRORS") && strcmp(getenv("MD_NATIVE_TRACE_ERRORS"), "0");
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
        if (trace_errors) memcpy(ctx->thread->orig_x, ctx->x, sizeof(ctx->thread->orig_x));
        if (traced && md_trace_syscalls > 1)
            md_log(ctx->thread->proc, "pid %d enter %s(0x%llx, 0x%llx, 0x%llx)", ctx->thread->proc->pid, names[nr],
                   (unsigned long long)a0, (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2]);
        ctx->thread->in_syscall = (int)nr + 1;
        long r = handlers[nr](ctx, ctx->x[0], ctx->x[1], ctx->x[2], ctx->x[3], ctx->x[4], ctx->x[5]);
        ctx->thread->in_syscall = 0;
        ctx->thread->syscall_interrupted = r == -MD_EINTR && nr != 139 && nr != 133;
        md_wait_done(ctx);
        if (trace_errors && !traced && r < 0 && r >= -4095 && !routine_failure(nr, r)) trace_error(ctx, nr, r);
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

static void dump_proc(struct md_proc *p, void *arg) {
    (void)arg;
    // A stuck thread must not stop the dump: that thread is what it should show.
    for (int tries = 0; pthread_mutex_trylock(&p->lock);) {
        if (++tries == 200) {
            md_log(p, "dump pid %d: its lock is held (deadlock?)", p->pid);
            return;
        }
        struct timespec t = {0, 5000000};
        nanosleep(&t, NULL);
    }
    md_log(p, "dump pid %d ppid %d exiting %d running in parent %d", p->pid, p->ppid, p->exiting,
           p->frozen_parent ? p->frozen_parent->pid : 0);
    for (struct md_thread *t = p->threads; t; t = t->next) {
        int nr = t->in_syscall - 1;
        md_log(p, "dump   tid %d %s%s(0x%llx, 0x%llx, 0x%llx) pc 0x%llx%s", t->tid, nr < 0 ? "running" : "in ",
               nr < 0 ? "" : names[nr] ? names[nr] : "?", (unsigned long long)t->ctx.x[0],
               (unsigned long long)t->ctx.x[1], (unsigned long long)t->ctx.x[2], (unsigned long long)t->ctx.pc,
               t->waiting ? " (untimed wait)" : "");
    }
    pthread_mutex_unlock(&p->lock);
}

static void first_proc(struct md_proc *p, void *arg) {
    struct md_proc **first = arg;
    if (!*first) *first = p;
}

static void log_host_thread(const char *text, void *arg) { md_log(arg, "dump %s", text); }

void md_native_dump(void) {
    struct md_proc *first = NULL;
    md_procs_for_each(first_proc, &first);
    md_host_dump_threads(log_host_thread, first);
    md_procs_for_each(dump_proc, NULL);
}

static void kill_proc(struct md_proc *p, void *arg) {
    (void)arg;
    md_signal_send(p, MD_SIGKILL, 0, 0);
}

void md_native_kill_all(void) {
    md_procs_for_each(kill_proc, NULL);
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
    md_sys_init_timerfd();
}
