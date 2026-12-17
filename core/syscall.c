#include "syscall.h"
#include "family.h"
#include "ipc_trace.h"
#include "mm.h"
#include "translate.h"
#include "dispatch.h"
#include "filemem.h"
#include "host.h"
#include "hostcall.h"
#include "jitpool.h"
#include "procs.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "profile.h"
#include "sound.h"
#include "pinguin.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { MAX_SYSCALL = 512 };
static pinguin_sys_handler handlers[MAX_SYSCALL];
static const char *names[MAX_SYSCALL];
static atomic_bool reported[MAX_SYSCALL];

void pinguin_sys_register(unsigned nr, const char *name, pinguin_sys_handler h) {
    if (nr < MAX_SYSCALL) {
        handlers[nr] = h;
        names[nr] = name;
    }
}

void pinguin_log(struct pinguin_proc *p, const char *fmt, ...) {
    char line[1024];
    int n = snprintf(line, sizeof(line), "PINGUIN ");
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
    [221] = "execve", [222] = "mmap", [260] = "wait4", [435] = "clone3", [437] = "openat2",
};

int pinguin_trace_syscalls = -1;
// PINGUIN_NATIVE_TRACE_ONLY=194,196 limits tracing to those syscall numbers.
static bool trace_only[MAX_SYSCALL], trace_filtered;
// PINGUIN_NATIVE_TRACE_ERRORS=1 logs failing syscalls (not the routine failures below), up to a limit.
static bool trace_errors;
static atomic_int error_lines;

// Syscalls whose first or second argument is a path, for the error trace: {number, index of the path argument}.
static const struct { unsigned nr, arg; } path_syscalls[] = {
    {34, 1}, {35, 1}, {36, 0}, {37, 1}, {38, 1}, {48, 1}, {53, 1}, {56, 1}, {78, 1}, {79, 1}, {88, 1},
    {276, 1}, {291, 1}, {437, 1}, {439, 1},
};

// Failures programs meet all the time and handle: not worth a line.
static bool routine_failure(unsigned nr, long r) {
    if (r == -PINGUIN_EAGAIN || r == -PINGUIN_EINTR || r == -PINGUIN_ETIMEDOUT || r == -25 /* ENOTTY */) return true;
    if (r == -PINGUIN_ENOENT) return nr == 56 || nr == 437 || nr == 79 || nr == 48 || nr == 439 || nr == 78 || nr == 291 || nr == 35;
    if (r == -PINGUIN_EEXIST) return nr == 34 || nr == 222;  // mkdirat; mmap asking with MAP_FIXED_NOREPLACE
    if (r == -PINGUIN_EINVAL) return nr == 78;  // readlinkat on a file that is not a link
    return false;
}

static void trace_error(pinguin_ctx *ctx, unsigned nr, long r) {
    if (atomic_fetch_add(&error_lines, 1) >= 3000) return;
    const char *path = NULL;
    if (r != -PINGUIN_EFAULT)
        for (size_t i = 0; i < sizeof(path_syscalls) / sizeof(path_syscalls[0]); i++)
            if (path_syscalls[i].nr == nr)
                path = (const char *)(uintptr_t)pinguin_mm_low_to_host(ctx->thread->proc, ctx->thread->orig_x[path_syscalls[i].arg]);
    pinguin_log(ctx->thread->proc, "pid %d tid %d: %s(0x%llx, 0x%llx, 0x%llx) failed with %ld%s%.160s%s", ctx->thread->proc->pid,
           ctx->thread->tid, names[nr] ? names[nr] : "?", (unsigned long long)ctx->thread->orig_x[0],
           (unsigned long long)ctx->thread->orig_x[1], (unsigned long long)ctx->thread->orig_x[2], r,
           path ? " (path \"" : "", path ? path : "", path ? "\")" : "");
}

static void init_trace(void) {
    pinguin_trace_syscalls = getenv("PINGUIN_NATIVE_TRACE") ? atoi(getenv("PINGUIN_NATIVE_TRACE")) : 0;
    trace_errors = getenv("PINGUIN_NATIVE_TRACE_ERRORS") && strcmp(getenv("PINGUIN_NATIVE_TRACE_ERRORS"), "0");
    const char *only = getenv("PINGUIN_NATIVE_TRACE_ONLY");
    for (char *end; only && *only; only = *end ? end + 1 : end) {
        long nr = strtol(only, &end, 10);
        if (end == only) break;
        if (nr >= 0 && nr < MAX_SYSCALL) trace_only[nr] = trace_filtered = true;
        if (!pinguin_trace_syscalls) pinguin_trace_syscalls = 1;
    }
}

// Bitmask of guest pointer arguments (bit k -> argument k) for syscalls whose pointer arguments may live in the
// virtual < 4 GiB aperture (core/sys_mm.c). Conditional/nested pointers (readv/writev, preadv/pwritev, sendmsg/recvmsg,
// execve, futex, ioctl, fcntl, prctl, semctl) are translated in their handlers; mmap/munmap/mprotect/mremap/madvise/shmat
// handle < 4 GiB directly.
static const uint8_t low_ptr_args[MAX_SYSCALL] = {
    [5] = 0x07, [6] = 0x07, [7] = 0x06, [8] = 0x07, [9] = 0x07, [10] = 0x06, [11] = 0x03, [12] = 0x03, [13] = 0x02,
    [14] = 0x03, [15] = 0x03, [16] = 0x02, [17] = 0x01, [21] = 0x08, [22] = 0x12, [27] = 0x02, [33] = 0x02,
    [34] = 0x02, [35] = 0x02, [36] = 0x05, [37] = 0x0a, [38] = 0x0a, [43] = 0x03, [44] = 0x02, [45] = 0x01,
    [48] = 0x02, [49] = 0x01, [53] = 0x02, [54] = 0x02, [56] = 0x02, [59] = 0x01, [61] = 0x02, [63] = 0x02,
    [64] = 0x02, [65] = 0x02, [66] = 0x02, [67] = 0x02, [68] = 0x02, [69] = 0x02, [70] = 0x02, [71] = 0x04,
    [72] = 0x3e, [73] = 0x0d, [78] = 0x06, [79] = 0x06, [80] = 0x02, [86] = 0x0c, [87] = 0x02, [88] = 0x06,
    [95] = 0x14, [96] = 0x01, [100] = 0x06, [101] = 0x03, [102] = 0x02, [103] = 0x06, [107] = 0x06, [108] = 0x02,
    [110] = 0x0c, [113] = 0x02, [114] = 0x02, [115] = 0x0c, [119] = 0x04, [121] = 0x02, [122] = 0x04, [123] = 0x04,
    [132] = 0x03, [133] = 0x01, [134] = 0x06, [135] = 0x06, [136] = 0x01, [137] = 0x07, [148] = 0x07, [150] = 0x07,
    [153] = 0x01, [158] = 0x02, [159] = 0x02, [160] = 0x01, [163] = 0x02, [164] = 0x02, [165] = 0x02, [168] = 0x07,
    [169] = 0x03, [179] = 0x01, [192] = 0x0a, [193] = 0x02, [195] = 0x04, [197] = 0x01, [199] = 0x08,
    [200] = 0x02, [202] = 0x06, [203] = 0x02, [204] = 0x06, [205] = 0x06, [206] = 0x12, [207] = 0x32, [208] = 0x08,
    [209] = 0x18, [211] = 0x02, [212] = 0x02, [221] = 0x07, [242] = 0x06, [243] = 0x12, [260] = 0x0a, [261] = 0x0c,
    [264] = 0x0e, [269] = 0x02, [275] = 0x02, [276] = 0x0a, [278] = 0x01, [279] = 0x01, [281] = 0x0e, [285] = 0x0a,
    [286] = 0x02, [287] = 0x02, [291] = 0x12, [293] = 0x01, [435] = 0x01, [437] = 0x06, [439] = 0x02, [441] = 0x1a,
};

// Calls of each Linux system call since the last report (pinguin_native_syscall_report), and the time spent in them,
// waiting included: a futex or ppoll that blocks takes long and uses little of a core.
static struct { _Atomic uint64_t calls, ns; } timing[MAX_SYSCALL];

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void pinguin_native_syscall_report(char *out, size_t cap) {
    enum { TOP = 6 };
    struct { unsigned nr; uint64_t calls, ns; } top[TOP + 1] = {{0, 0, 0}};
    for (unsigned nr = 0; nr < MAX_SYSCALL; nr++) {
        uint64_t calls = atomic_exchange(&timing[nr].calls, 0), ns = atomic_exchange(&timing[nr].ns, 0);
        if (!calls) continue;
        for (int k = 0; k < TOP; k++) {
            if (calls <= top[k].calls) continue;
            memmove(&top[k + 1], &top[k], (size_t)(TOP - 1 - k) * sizeof(top[0]));
            top[k].nr = nr;
            top[k].calls = calls;
            top[k].ns = ns;
            break;
        }
    }
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < TOP && top[k].calls && n + 64 < cap; k++)
        n += (size_t)snprintf(out + n, cap - n, "%s%s %llu x, %.0f ms", k ? "; " : "",
                              names[top[k].nr] ? names[top[k].nr] : "?", (unsigned long long)top[k].calls,
                              top[k].ns / 1e6);
}

// The paths opened or checked most (openat, faccessat, faccessat2, newfstatat) since the last report: a program that
// polls files shows here. Paths beyond the table's size are not counted.
enum { PATHS = 256, PATH_SHOWN = 72 };
static struct { char path[PATH_SHOWN]; uint64_t calls, failed; } paths[PATHS];
static pthread_mutex_t paths_lock = PTHREAD_MUTEX_INITIALIZER;

static bool path_call(unsigned nr) {
    return nr == 56 || nr == 48 || nr == 439 || nr == 79;
}

void pinguin_syscall_note_path(const char *path, long result) {
    char shown[PATH_SHOWN];
    size_t n = strnlen(path, PINGUIN_PATH_MAX);
    // The end of a long path says more than its start.
    snprintf(shown, sizeof(shown), "%s%s", n >= PATH_SHOWN ? "..." : "", n >= PATH_SHOWN ? path + n - (PATH_SHOWN - 4) : path);
    uint64_t hash = 1469598103934665603ull;
    for (const char *c = shown; *c; c++) hash = (hash ^ (uint8_t)*c) * 1099511628211ull;
    pthread_mutex_lock(&paths_lock);
    for (size_t i = 0, slot = hash % PATHS; i < 8; i++, slot = (slot + 1) % PATHS) {
        if (paths[slot].calls && strcmp(paths[slot].path, shown)) continue;
        if (!paths[slot].calls) memcpy(paths[slot].path, shown, sizeof(shown));
        paths[slot].calls++;
        if (result < 0) paths[slot].failed++;
        break;
    }
    pthread_mutex_unlock(&paths_lock);
}

void pinguin_native_path_report(char *out, size_t cap) {
    enum { TOP = 4 };
    struct { char path[PATH_SHOWN]; uint64_t calls, failed; } top[TOP + 1];
    memset(top, 0, sizeof(top));
    pthread_mutex_lock(&paths_lock);
    for (size_t i = 0; i < PATHS; i++) {
        if (!paths[i].calls) continue;
        for (int k = 0; k < TOP; k++) {
            if (paths[i].calls <= top[k].calls) continue;
            memmove(&top[k + 1], &top[k], (size_t)(TOP - 1 - k) * sizeof(top[0]));
            memcpy(top[k].path, paths[i].path, sizeof(top[k].path));
            top[k].calls = paths[i].calls;
            top[k].failed = paths[i].failed;
            break;
        }
    }
    memset(paths, 0, sizeof(paths));
    pthread_mutex_unlock(&paths_lock);
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < TOP && top[k].calls && n + PATH_SHOWN + 40 < cap; k++)
        n += (size_t)snprintf(out + n, cap - n, "%s%s %llu x (%llu failed)", k ? "; " : "", top[k].path,
                              (unsigned long long)top[k].calls, (unsigned long long)top[k].failed);
}

// When a sleep asked for ends, on CLOCK_MONOTONIC; 0 when the time cannot be read.
static uint64_t sleep_end(pinguin_ctx *ctx, unsigned nr) {
    struct pinguin_proc *p = ctx->thread->proc;
    uint64_t at = pinguin_mm_low_to_host(p, nr == 101 ? ctx->x[0] : ctx->x[2]);
    if (!at || !pinguin_mm_readable(p, at, 16)) return 0;
    const int64_t *ts = (const int64_t *)(uintptr_t)at;  // tv_sec, tv_nsec
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return 0;
    uint64_t want = (uint64_t)ts[0] * 1000000000u + (uint64_t)ts[1];
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t mono = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
    if (nr == 101 || !(ctx->x[1] & 1)) return mono + want;  // relative
    struct timespec clock_now;  // TIMER_ABSTIME on CLOCK_REALTIME (0) or a monotonic clock
    clock_gettime(ctx->x[0] == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &clock_now);
    uint64_t c = (uint64_t)clock_now.tv_sec * 1000000000u + (uint64_t)clock_now.tv_nsec;
    return want > c ? mono + (want - c) : mono;
}

// A parent may answer the child using the saved address space. A syscall that can replace it or start another
// user of it must first wait for exec or exit. pinguin_proc_wait handles waits after matching the child. Host calls
// (graphics, sound) run in the turn: they read and write the parent's image as its code does, and host memory they
// allocate is not part of the image.
static void fork_parent_call(pinguin_ctx *ctx, unsigned nr) {
    switch (nr) {
    case 101: case 115:  // nanosleep, clock_nanosleep: the child gets the turn while the parent sleeps, and lends it
        // back when the sleep ends, as a launcher retrying after a pause needs
        if (pinguin_fork_turn_may_yield(ctx)) pinguin_fork_yield_until(ctx, sleep_end(ctx, nr));
        return;
    case 133: case 137:  // rt_sigsuspend, rt_sigtimedwait
        if (pinguin_fork_turn_may_yield(ctx)) pinguin_fork_return(ctx, false);
        return;
    case 214:  // brk(0) just asks for the current break
        if (!ctx->x[0]) return;
        /* fallthrough */
    case 215: case 216: case 222: case 226:  // munmap, mremap, mmap, mprotect
        // The memory layer keeps the parent's changes away from what its child uses, or ends the turn (sys_mm.c).
        if (pinguin_fork_turn_child(ctx->thread->proc)) return;
        break;
    case PINGUIN_SYS_JIT:
        // Query, a thunk (shared by all), counters, the low base, a name.
        if (ctx->x[0] == 0 || ctx->x[0] == 3 || ctx->x[0] == 4 || ctx->x[0] == 5 || ctx->x[0] == 7) return;
        // New code memory, or the parent's own buffer grown in place: nothing the child's FEX knows or reaches.
        if ((ctx->x[0] == 1 || ctx->x[0] == 6) && pinguin_fork_turn_child(ctx->thread->proc)) return;
        break;
    case 93: case 94:  // exit, exit_group
    case 196: case 197:  // shmat, shmdt
    case 221: case 281:  // execve, execveat (clone and clone3 check the flags in sys_clone)
        break;
    default:
        return;
    }
    pinguin_log(ctx->thread->proc, "fork: pid %d waits for child before syscall %u", ctx->thread->proc->pid, nr);
    pinguin_fork_return(ctx, true);
}

// When a timed wait ends by itself (CLOCK_MONOTONIC ns), 0 for no end: sleeps, and polls with a timeout.
static uint64_t wait_end(pinguin_ctx *ctx, unsigned nr) {
    struct pinguin_proc *p = ctx->thread->proc;
    uint64_t ts;
    switch (nr) {
    case 101: case 115: return sleep_end(ctx, nr);
    case 22: return (int)ctx->x[3] >= 0 ? now_ns() + (uint64_t)(int)ctx->x[3] * 1000000u : 0;  // epoll_pwait, ms
    case 72: ts = ctx->x[4]; break;  // pselect6
    case 73: ts = ctx->x[2]; break;  // ppoll
    case 441: ts = ctx->x[3]; break;  // epoll_pwait2
    default: return 0;
    }
    uint64_t at = ts ? pinguin_mm_low_to_host(p, ts) : 0;
    if (!at || !pinguin_mm_readable(p, at, 16)) return 0;
    const int64_t *t = (const int64_t *)(uintptr_t)at;  // tv_sec, tv_nsec, relative
    if (t[0] < 0 || t[1] < 0 || t[1] >= 1000000000) return 0;
    return now_ns() + (uint64_t)t[0] * 1000000000u + (uint64_t)t[1];
}

// A thread started in a reply turn runs on the memory the child borrows, as the forking thread does, and keeps to the
// same rules. Where the forking thread would wait for the child, it leaves the turn instead and waits until release.
// The end of its timed wait is noted: parked in it, the thread gets the turn back then (note_turn_thread_waits).
static void turn_thread_call(pinguin_ctx *ctx, unsigned nr) {
    if (!pinguin_fork_on_turn(ctx->thread)) return;
    struct pinguin_proc *p = ctx->thread->proc;
    ctx->thread->turn_wake_ns = wait_end(ctx, nr);
    switch (nr) {
    case 214:
        if (!ctx->x[0]) return;
        /* fallthrough */
    case 215: case 216: case 222: case 226:  // the memory layer keeps to the turn's rules
        if (pinguin_fork_turn_child(p)) return;
        break;
    case PINGUIN_SYS_JIT:
        if (ctx->x[0] == 0 || ctx->x[0] == 3 || ctx->x[0] == 4 || ctx->x[0] == 5 || ctx->x[0] == 7) return;
        if ((ctx->x[0] == 1 || ctx->x[0] == 6) && pinguin_fork_turn_child(p)) return;
        break;
    case 94:  // exit_group
    case 196: case 197:  // shmat, shmdt
    case 221: case 281:  // execve, execveat (clone checks its flags in sys_clone)
        break;
    default:
        return;
    }
    char what[32];
    snprintf(what, sizeof(what), "syscall %u", nr);
    pinguin_fork_turn_end(ctx, what);
}

long pinguin_syscall(pinguin_ctx *ctx) {
    unsigned nr = (unsigned)ctx->x[8];
    if (__builtin_expect(ctx->thread->in_fork_turn, 0)) fork_parent_call(ctx, nr);
    else if (__builtin_expect(ctx->thread->turn_thread, 0)) turn_thread_call(ctx, nr);
    if (nr == PINGUIN_SYS_HOSTCALL) return pinguin_hostcall(ctx);
    if (nr == PINGUIN_SYS_JIT) return pinguin_jit_syscall(ctx);
    if (nr == PINGUIN_SYS_ZEROS) return pinguin_mm_zeros_asked(ctx);
    if (nr == PINGUIN_SYS_STALL) {
        pinguin_profile_stall(ctx->thread->proc, ctx->thread, ctx->x[0]);
        return 0;
    }
    if (pinguin_trace_syscalls < 0) init_trace();
    if (nr < MAX_SYSCALL && handlers[nr]) {
        uint64_t a0 = ctx->x[0];
        bool traced = pinguin_trace_syscalls && (!trace_filtered || trace_only[nr]);
        ctx->thread->orig_x0 = a0;
        ctx->thread->restart_always = false;
        if (trace_errors) memcpy(ctx->thread->orig_x, ctx->x, sizeof(ctx->thread->orig_x));
        if (traced && pinguin_trace_syscalls > 1)
            pinguin_log(ctx->thread->proc, "pid %d enter %s(0x%llx, 0x%llx, 0x%llx)", ctx->thread->proc->pid, names[nr],
                   (unsigned long long)a0, (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2]);
        uint64_t args[6] = {ctx->x[0], ctx->x[1], ctx->x[2], ctx->x[3], ctx->x[4], ctx->x[5]};
        struct pinguin_proc *p = ctx->thread->proc;
        if (p->low_base && low_ptr_args[nr]) {
            uint8_t mask = low_ptr_args[nr];
            for (int k = 0; k < 6; k++)
                if (mask & (1u << k)) args[k] = pinguin_mm_low_to_host(p, args[k]);
        }
        if (__builtin_expect(p->family != NULL, 0) && !pinguin_family_held(ctx->thread)) {
            static int told;
            if (told++ < 20)
                pinguin_log(p, "family: pid %d tid %d entered syscall %u without holding its memory", p->pid,
                            ctx->thread->tid, nr);
        }
        uint64_t began = now_ns();
        ctx->thread->syscall_began_ns = began;
        if (began - ctx->thread->wait_ended_ns > 1000000u) ctx->thread->wait_since_ns = began;
        ctx->thread->in_syscall = (int)nr + 1;
        long r = handlers[nr](ctx, args[0], args[1], args[2], args[3], args[4], args[5]);
        pinguin_family_hold(ctx->thread);  // a wait released the memory: back before guest code runs
        uint64_t took = now_ns() - began;
        atomic_fetch_add_explicit(&timing[nr].calls, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&timing[nr].ns, took, memory_order_relaxed);
        ctx->thread->sys_calls[nr]++;
        ctx->thread->sys_ns[nr] += took;
        if (took >= 100000) {
            struct pinguin_thread *t = ctx->thread;
            unsigned k = t->recent_calls_at++ % (sizeof(t->recent_calls) / sizeof(t->recent_calls[0]));
            t->recent_calls[k].began_ns = began;
            t->recent_calls[k].took_ns = took;
            // clock_nanosleep to a time (the frame pacing's, say) apart from one for a time (a program's own sleep)
            t->recent_calls[k].nr = nr | (nr == 115 && (args[1] & 1) ? 0x10000u : 0);
        }
        // Inside a fault's handler (core/signal.c counts it at its return): where its time goes.
        if (ctx->thread->fault_at_ns) {
            if (nr == 98) {
                ctx->thread->fault_futex_ns += took;
            } else {
                ctx->thread->fault_syscall_ns += took;
                ctx->thread->fault_syscalls++;
            }
        }
        // The handler has read the path unless it answered EFAULT.
        if (path_call(nr) && args[1] && r != -PINGUIN_EFAULT && *(const char *)(uintptr_t)args[1])
            pinguin_syscall_note_path((const char *)(uintptr_t)args[1], r);
        ctx->thread->wait_ended_ns = pinguin_thread_in_wait(ctx->thread) ? now_ns() : 0;
        ctx->thread->in_syscall = 0;
        ctx->thread->turn_wake_ns = 0;
        ctx->thread->syscall_interrupted = r == -PINGUIN_EINTR && nr != 139 && nr != 133;
        pinguin_wait_done(ctx);
        if (__builtin_expect(ctx->thread->in_fork_turn, 0) && r >= 0)
            pinguin_fork_reply(ctx);
        else if (__builtin_expect(ctx->thread->turn_thread, 0) && r >= 0)
            pinguin_fork_turn_note_reply(ctx);
        if (trace_errors && !traced && r < 0 && r >= -4095 && !routine_failure(nr, r)) trace_error(ctx, nr, r);
        if (traced)
            pinguin_log(ctx->thread->proc, "pid %d %s(0x%llx, 0x%llx, 0x%llx) = %ld", ctx->thread->proc->pid, names[nr],
                   (unsigned long long)a0, (unsigned long long)ctx->x[1], (unsigned long long)ctx->x[2], r);
        return r;
    }
    if (nr < MAX_SYSCALL && !atomic_exchange(&reported[nr], true)) {
        const char *name = nr < sizeof(known_names) / sizeof(known_names[0]) && known_names[nr] ? known_names[nr] : "?";
        pinguin_log(ctx->thread ? ctx->thread->proc : NULL, "unimplemented syscall %u %s", nr, name);
    }
    return -PINGUIN_ENOSYS;
}

// Whether [addr, addr + len) lies in p's readable memory. Caller holds p->lock.
static bool readable(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    if (!addr || addr + len < addr) return false;
    size_t lo = 0, hi = p->nmaps;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->maps[mid].end <= addr) lo = mid + 1; else hi = mid;
    }
    return lo < p->nmaps && p->maps[lo].start <= addr && addr + len <= p->maps[lo].end &&
           (p->maps[lo].prot & PINGUIN_PROT_READ);
}

void pinguin_thread_recent_calls(struct pinguin_thread *t, uint64_t since, char *out, size_t cap) {
    struct { uint32_t nr, calls; uint64_t ns, longest; } by[8] = {{0, 0, 0, 0}};
    uint64_t total = 0;
    size_t ring = sizeof(t->recent_calls) / sizeof(t->recent_calls[0]);
    uint32_t count = t->recent_calls_at < ring ? t->recent_calls_at : (uint32_t)ring;
    for (uint32_t i = 0; i < count; i++) {
        const __typeof__(t->recent_calls[0]) *c = &t->recent_calls[i];
        if (c->began_ns < since) continue;
        total += c->took_ns;
        for (int k = 0; k < 8; k++) {
            if (by[k].calls && by[k].nr != c->nr) continue;
            by[k].nr = c->nr;
            by[k].calls++;
            by[k].ns += c->took_ns;
            if (c->took_ns > by[k].longest) by[k].longest = c->took_ns;
            break;
        }
    }
    size_t n = (size_t)snprintf(out, cap, "%llu ms in system calls of 0.1 ms or more",
                                (unsigned long long)(total / 1000000));
    for (int k = 0; k < 8 && by[k].calls && n + 80 < cap; k++) {
        const char *name = names[by[k].nr & 0xffff];
        n += (size_t)snprintf(out + n, cap - n, "%s %s%s %u x, %.1f ms (longest %.1f)", k ? ";" : ":", name ? name : "?",
                              by[k].nr >> 16 ? " to a time" : "", by[k].calls, (double)by[k].ns / 1e6,
                              (double)by[k].longest / 1e6);
    }
}

// Guest return addresses: the caller's (x30), then the frame records' (x29 chain), up to n, without the pointer
// authentication code in the top bits. Caller holds p->lock.
static int caller_pcs(struct pinguin_proc *p, uint64_t lr, uint64_t fp, uint64_t *pcs, int n) {
    int got = 0;
    pcs[got++] = lr & 0xffffffffffffull;
    for (; got < n && (fp & 7) == 0 && readable(p, fp, 16); got++) {
        const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
        if (!rec[1] || rec[0] <= fp) break;
        pcs[got] = rec[1] & 0xffffffffffffull;
        fp = rec[0];
    }
    return got;
}

void pinguin_note_map_call(pinguin_ctx *ctx, int is_mmap, uint64_t len) {
    struct pinguin_thread *t = ctx->thread;
    if (!t || (t->map_calls_seen[is_mmap]++ & 15)) return;
    struct pinguin_proc *p = t->proc;
    uint64_t pcs[3] = {0, 0, 0};
    pthread_mutex_lock(&p->lock);
    caller_pcs(p, ctx->x[30], ctx->x[29], pcs, 3);
    // The same caller again, else a free slot, else the one seen least.
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (!memcmp(p->map_callers[is_mmap][i].pcs, pcs, sizeof(pcs))) { slot = i; break; }
        if (p->map_callers[is_mmap][i].calls < p->map_callers[is_mmap][slot].calls) slot = i;
    }
    if (memcmp(p->map_callers[is_mmap][slot].pcs, pcs, sizeof(pcs))) {
        memcpy(p->map_callers[is_mmap][slot].pcs, pcs, sizeof(pcs));
        p->map_callers[is_mmap][slot].calls = 0, p->map_callers[is_mmap][slot].bytes = 0;
    }
    p->map_callers[is_mmap][slot].calls++;
    p->map_callers[is_mmap][slot].bytes += len;
    pthread_mutex_unlock(&p->lock);
}

// "A < B < C" for return addresses, as module+offset where one is known.
static void name_pcs(const uint64_t *pcs, int n, char *out, size_t cap) {
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < n && pcs[i] && at + 48 < cap; i++) {
        char where[160];
        if (pinguin_mm_describe_pc(pcs[i], where, sizeof(where))) {
            const char *slash = strrchr(where, '/');
            at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? " < " : "", slash ? slash + 1 : where);
        } else {
            at += (size_t)snprintf(out + at, cap - at, "%s0x%llx", i ? " < " : "", (unsigned long long)pcs[i]);
        }
    }
}

void pinguin_thread_wait_where(struct pinguin_proc *p, struct pinguin_thread *t, char *out, size_t cap) {
    out[0] = 0;
    int nr = t->in_syscall - 1;
    if (nr < 0 || cap < 64) return;
    size_t n = (size_t)snprintf(out, cap, " in %s(0x%llx)", names[nr] ? names[nr] : "?",
                                (unsigned long long)t->ctx.x[0]);
    // A glibc mutex: its word, then the count, then the owner's tid (struct __pthread_mutex_s).
    uint64_t faddr = pinguin_mm_low_to_host(p, t->ctx.x[0]);
    if (names[nr] && !strcmp(names[nr], "futex") && readable(p, faddr, 12)) {
        const int32_t *word = (const int32_t *)(uintptr_t)faddr;
        n += (size_t)snprintf(out + n, cap - n, " word %d, owner if a mutex %d", word[0], word[2]);
    }
    // Who called: the return address, then the frame records' (x29 chain), as module+offset.
    uint64_t pcs[6] = {t->ctx.x[30] & 0xffffffffffffull}, fp = t->ctx.x[29];
    int npcs = 1;
    for (int i = 0; i < 5 && (fp & 7) == 0 && readable(p, fp, 16); i++) {
        const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
        if (!rec[1] || rec[0] <= fp) break;
        pcs[npcs++] = rec[1] & 0xffffffffffffull;  // without the pointer authentication code in the top bits
        fp = rec[0];
    }
    n += (size_t)snprintf(out + n, cap - n, " from");
    for (int i = 0; i < npcs && n + 48 < cap; i++) {
        char where[160];
        if (pinguin_mm_describe_pc(pcs[i], where, sizeof(where))) {
            const char *slash = strrchr(where, '/');
            n += (size_t)snprintf(out + n, cap - n, "%s %s", i ? " <" : "", slash ? slash + 1 : where);
        } else {
            n += (size_t)snprintf(out + n, cap - n, "%s 0x%llx", i ? " <" : "", (unsigned long long)pcs[i]);
        }
    }
}

// [addr, addr + len) of p's memory into out, wherever it is now (core/family.c): the threads a dump looks at may have
// left their memory to another member of their family by the time it reads it.
static bool dump_copy(struct pinguin_proc *p, uint64_t addr, void *out, uint64_t len) {
    if (!pinguin_mm_readable(p, addr, len)) return false;
    int r = pinguin_family_copy(p, addr, out, len, PINGUIN_FAMILY_WAIT | PINGUIN_FAMILY_CHECK);
    if (r == -2) memcpy(out, (const void *)(uintptr_t)addr, (size_t)len);
    return r != 0;
}

static void dump_proc(struct pinguin_proc *p, void *arg) {
    (void)arg;
    // A stuck thread must not stop the dump: that thread is what it should show.
    for (int tries = 0; pthread_mutex_trylock(&p->lock);) {
        if (++tries == 200) {
            pinguin_log(p, "dump pid %d: its lock is held (deadlock?)", p->pid);
            return;
        }
        struct timespec t = {0, 5000000};
        nanosleep(&t, NULL);
    }
    struct { int tid; uint64_t pc, x28; } running[16];
    unsigned nrunning = 0;
    pinguin_log(p, "dump pid %d ppid %d exiting %d running in parent %d", p->pid, p->ppid, p->exiting,
           p->frozen_parent ? p->frozen_parent->pid : 0);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        int nr = t->in_syscall - 1;
        // The pc as the module and offset it lies in, when it lies in a mapped file (generated code has none).
        char where[200] = "";
        if (pinguin_mm_describe_pc(t->ctx.pc, where + 2, sizeof(where) - 3)) where[0] = ' ', where[1] = '=';
        // A running thread's registers and pc are those of its last exit from translated code. Its fault count, and
        // the last fault, show a thread that keeps faulting on the same access.
        pinguin_log(p, "dump   tid %d %s%s(0x%llx, 0x%llx, 0x%llx) pc 0x%llx%s%s; %llu faults, last at 0x%llx", t->tid,
               nr < 0 ? "running" : "in ", nr < 0 ? "" : names[nr] ? names[nr] : "?", (unsigned long long)t->ctx.x[0],
               (unsigned long long)t->ctx.x[1], (unsigned long long)t->ctx.x[2], (unsigned long long)t->ctx.pc, where,
               t->waiting ? " (untimed wait)" : "", (unsigned long long)t->faults_delivered,
               (unsigned long long)t->fault_addr);
        if (nr == 98 && p->family) {
            // A futex wait in a family: the word as the process has it, wherever its memory is now, against the value
            // the wait expects (a wake lost, or a store that went to another member's memory).
            uint64_t host = pinguin_mm_low_to_host(p, t->ctx.x[0]);
            uint32_t word;
            if (host && pinguin_family_copy(p, host, &word, 4, PINGUIN_FAMILY_WAIT | PINGUIN_FAMILY_CHECK) == 1)
                pinguin_log(p, "dump   tid %d: its futex word holds 0x%x in its own memory (at 0x%llx), the wait expects "
                            "0x%llx", t->tid, word, (unsigned long long)pinguin_family_address_in(p, host),
                            (unsigned long long)t->ctx.x[2]);
        }
        if (nr < 0) {
            // Asked to step out of guest code, so that the next dump shows where it now runs, with its code. FEX's code
            // run as it is never looks at the request: the kick below moves a thread found there.
            pinguin_request_thread_exit(&t->ctx);
            if (nrunning < 16)
                running[nrunning].tid = t->tid, running[nrunning].x28 = t->ctx.x[28], running[nrunning++].pc = t->ctx.pc & ~3ull;
        }
    }
    // For a thread that left FEX's code run as it is, the x86 code it ran there (FEX's state is at x28 in that code).
    for (unsigned i = 0; i < nrunning; i++) {
        if (!pinguin_jit_native(running[i].pc)) continue;
        char x86[400];
        pinguin_profile_describe_x86(p, running[i].x28, running[i].pc, x86, sizeof(x86));
        pinguin_log(p, "dump   tid %d in FEX's code with %s", running[i].tid, x86);
    }
    pthread_mutex_unlock(&p->lock);
    if (nrunning) pinguin_jit_kick_request();
    for (unsigned i = 0; i < nrunning; i++) {
        uint32_t w[16];
        if (!dump_copy(p, running[i].pc, w, sizeof(w))) continue;
        pinguin_log(p, "dump   tid %d code %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
               running[i].tid, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13],
               w[14], w[15]);
        // Diagnosis (FEX exit stubs): the other places nearby followed by the same 8 bytes as this word, and what
        // their first word holds.
        uint64_t follow = (uint64_t)w[1] | (uint64_t)w[2] << 32, lo = 0, span = 0;
        for (uint64_t try = 0x40000; try >= 0x1000 && !span; try >>= 1) {
            uint64_t start = (running[i].pc & ~(try - 1)) - (try > 0x1000 ? try / 2 : 0);
            if (pinguin_mm_readable(p, start, try * 2 > 0x2000 ? try * 2 : try)) lo = start, span = try * 2 > 0x2000 ? try * 2 : try;
        }
        uint32_t *area = span ? malloc(span) : NULL;
        if (!area || !dump_copy(p, lo, area, span)) {
            free(area);
            continue;
        }
        unsigned shown = 0, total = 0;
        for (size_t k = 0; k + 2 < span / 4; k++) {
            if (((uint64_t)area[k + 1] | (uint64_t)area[k + 2] << 32) != follow) continue;
            total++;
            if (shown++ < 12)
                pinguin_log(p, "dump   tid %d stub at 0x%llx: %08x (word before %08x)", running[i].tid,
                       (unsigned long long)(lo + k * 4), area[k], k ? area[k - 1] : 0);
        }
        pinguin_log(p, "dump   tid %d: %u stubs alike in 0x%llx+0x%llx", running[i].tid, total, (unsigned long long)lo,
               (unsigned long long)span);
        free(area);
    }
}

static void first_proc(struct pinguin_proc *p, void *arg) {
    struct pinguin_proc **first = arg;
    if (!*first) *first = pinguin_proc_ref(p);
}

static void log_host_thread(const char *text, void *arg) { pinguin_log(arg, "dump %s", text); }

// ---- memory report ----

enum { REPORT_PROCS = 24 };
struct range { uint64_t start, end; int owner; };
struct report {
    struct range *ranges;
    size_t n, cap;
    struct { int pid; char name[32]; uint64_t anon, file; } procs[REPORT_PROCS];
    int nprocs;
    uint64_t cache_rx, cache_rw, cache_size, pool_size, cache, pool, guest_other, malloc_bytes, stacks, other, total;
    uint64_t other_tags[256];
    uint64_t biggest_at, biggest_size, biggest_dirty;  // the "other" region holding the most
    struct { uint64_t at, size, dirty; int owner; } guest_top[3];  // the guest's regions holding the most
    uint64_t class_count[3], class_dirty[3];  // the guest's written regions under 1 MB, under 16 MB, and larger
};

static void collect_ranges(struct pinguin_proc *p, void *arg) {
    struct report *r = arg;
    if (pthread_mutex_trylock(&p->lock)) return;
    int owner = -1;
    if (r->nprocs < REPORT_PROCS) {
        owner = r->nprocs++;
        const char *slash = strrchr(p->exe, '/');
        r->procs[owner].pid = p->pid;
        snprintf(r->procs[owner].name, sizeof(r->procs[owner].name), "%s", slash ? slash + 1 : p->exe);
    }
    for (size_t i = 0; i < p->nmaps; i++) {
        if (p->maps[i].inherited) continue;
        if (r->n == r->cap) {
            size_t cap = r->cap ? r->cap * 2 : 4096;
            struct range *grown = realloc(r->ranges, cap * sizeof(*grown));
            if (!grown) break;
            r->ranges = grown;
            r->cap = cap;
        }
        r->ranges[r->n++] = (struct range){p->maps[i].start, p->maps[i].end, owner};
    }
    pthread_mutex_unlock(&p->lock);
}

static int by_start(const void *a, const void *b) {
    const struct range *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static void count_region(uint64_t start, uint64_t size, uint64_t dirty, unsigned tag, bool file, void *arg) {
    struct report *r = arg;
    // The code region's two mappings are one memory: count the executable one. It holds the cache, then FEX's code.
    uint64_t region = r->cache_size + r->pool_size;
    if (start < r->cache_rw + region && start + size > r->cache_rw) return;
    r->total += dirty;
    if (start < r->cache_rx + region && start + size > r->cache_rx) {
        r->cache += dirty;  // the walk gives a region's written pages, not where they are: FEX's are taken out after it
        return;
    }
    size_t lo = 0, hi = r->n;
    while (lo < hi) {  // the last guest range starting at or below the region
        size_t mid = (lo + hi) / 2;
        if (r->ranges[mid].start <= start) lo = mid + 1; else hi = mid;
    }
    const struct range *g = lo && r->ranges[lo - 1].end > start ? &r->ranges[lo - 1] : NULL;
    if (g) {
        int size_class = size < (1u << 20) ? 0 : size < (16u << 20) ? 1 : 2;
        r->class_count[size_class]++;
        r->class_dirty[size_class] += dirty;
        for (int i = 0; i < 3; i++) {
            if (dirty <= r->guest_top[i].dirty) continue;
            memmove(&r->guest_top[i + 1], &r->guest_top[i], (size_t)(2 - i) * sizeof(r->guest_top[0]));
            r->guest_top[i].at = start;
            r->guest_top[i].size = size;
            r->guest_top[i].dirty = dirty;
            r->guest_top[i].owner = g->owner;
            break;
        }
        if (g->owner < 0) r->guest_other += dirty;
        else if (file) r->procs[g->owner].file += dirty;
        else r->procs[g->owner].anon += dirty;
    } else if (tag >= 1 && tag <= 12) {  // VM_MEMORY_MALLOC*
        r->malloc_bytes += dirty;
    } else if (tag == 30) {  // VM_MEMORY_STACK
        r->stacks += dirty;
    } else {
        r->other += dirty;
        if (tag < 256) r->other_tags[tag] += dirty;
        if (dirty > r->biggest_dirty) { r->biggest_at = start; r->biggest_size = size; r->biggest_dirty = dirty; }
    }
}

void pinguin_native_memory_report(void) {
    struct report *r = calloc(1, sizeof(*r));
    if (!r) return;
    struct pinguin_proc *first __attribute__((cleanup(pinguin_proc_drop))) = NULL;
    pinguin_procs_for_each(first_proc, &first);
    size_t cache_size, pool_size;
    pinguin_cache_mappings(&r->cache_rx, &r->cache_rw, &cache_size, &pool_size);
    r->cache_size = cache_size;
    r->pool_size = pool_size;
    pinguin_procs_for_each(collect_ranges, r);
    if (r->n > 1) qsort(r->ranges, r->n, sizeof(*r->ranges), by_start);
    pinguin_host_regions(count_region, r);
    // FEX's code memory, counted page by page: split in proportion, a pool of free chunks the debugger wrote looked
    // the same as one full of FEX's code.
    if (r->pool_size && r->cache) {
        uint64_t pool = pinguin_host_written_bytes((const void *)(uintptr_t)(r->cache_rx + r->cache_size), r->pool_size);
        r->pool = pool < r->cache ? pool : r->cache;
        r->cache -= r->pool;
    }
    if (r->total) {
        char line[1600];
        size_t len = (size_t)snprintf(line, sizeof(line),
            "memory: %llu MB written or compressed: translation cache %llu of %llu, FEX code memory %llu of %llu, "
            "host malloc %llu, stacks %llu, other %llu",
            (unsigned long long)(r->total >> 20), (unsigned long long)(r->cache >> 20),
            (unsigned long long)(r->cache_size >> 20), (unsigned long long)(r->pool >> 20),
            (unsigned long long)(r->pool_size >> 20),
            (unsigned long long)(r->malloc_bytes >> 20), (unsigned long long)(r->stacks >> 20),
            (unsigned long long)(r->other >> 20));
        for (int i = 0; i < 3 && len < sizeof(line); i++) {
            unsigned tag = 0;
            for (unsigned j = 1; j < 256; j++) if (r->other_tags[j] > r->other_tags[tag]) tag = j;
            if (r->other_tags[tag] < (1u << 20)) break;
            len += (size_t)snprintf(line + len, sizeof(line) - len, " tag[%u]=%llu", tag,
                                    (unsigned long long)(r->other_tags[tag] >> 20));
            r->other_tags[tag] = 0;
        }
        if (r->biggest_dirty >= (16u << 20) && len < sizeof(line))
            len += (size_t)snprintf(line + len, sizeof(line) - len, " (the most at 0x%llx, %llu of %llu MB)",
                                    (unsigned long long)r->biggest_at, (unsigned long long)(r->biggest_dirty >> 20),
                                    (unsigned long long)(r->biggest_size >> 20));
        if (len < sizeof(line)) len += (size_t)snprintf(line + len, sizeof(line) - len, "; guest");
        for (int i = 0; i < r->nprocs && len < sizeof(line); i++) {
            if (r->procs[i].anon + r->procs[i].file < (8u << 20)) continue;
            len += (size_t)snprintf(line + len, sizeof(line) - len, " %s(%d) %llu+%llu file,", r->procs[i].name,
                                    r->procs[i].pid, (unsigned long long)(r->procs[i].anon >> 20),
                                    (unsigned long long)(r->procs[i].file >> 20));
        }
        if (len < sizeof(line) && r->guest_other)
            len += (size_t)snprintf(line + len, sizeof(line) - len, " others %llu", (unsigned long long)(r->guest_other >> 20));
        // The guest's largest written regions (one allocator arena, or many small ones), and how much it gave back.
        for (int i = 0; i < 3 && len < sizeof(line) && r->guest_top[i].dirty >= (16u << 20); i++)
            len += (size_t)snprintf(line + len, sizeof(line) - len, "%s %llu of %llu MB at 0x%llx (pid %d)",
                                    i ? "," : "; largest", (unsigned long long)(r->guest_top[i].dirty >> 20),
                                    (unsigned long long)(r->guest_top[i].size >> 20),
                                    (unsigned long long)r->guest_top[i].at,
                                    r->guest_top[i].owner >= 0 ? r->procs[r->guest_top[i].owner].pid : 0);
        pinguin_log(first, "%s", line);
        // A second line: a log line holds 1 KiB. Where the guest's memory is by region size, and since the start, for
        // all processes, what the guest mapped and gave back and the zeros the layer wrote for it.
        snprintf(line, sizeof(line),
                 "memory, guest: regions under 1 MB %llu holding %llu MB, under 16 MB %llu holding %llu, larger %llu "
                 "holding %llu; mmap anonymous %llu MB (%llu fixed), munmap %llu MB, mremap moved %llu MB (copied %llu), "
                 "madvise asked %llu MB and gave back %llu, zeros written %llu MB",
                 (unsigned long long)r->class_count[0], (unsigned long long)(r->class_dirty[0] >> 20),
                 (unsigned long long)r->class_count[1], (unsigned long long)(r->class_dirty[1] >> 20),
                 (unsigned long long)r->class_count[2], (unsigned long long)(r->class_dirty[2] >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.mmap_anon) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.mmap_anon_fixed) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.munmap_bytes) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.mremap_bytes) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.mremap_copied) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.madvise_asked) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.madvise_freed) >> 20),
                 (unsigned long long)(atomic_load(&pinguin_stats.zeros_written) >> 20));
        pinguin_log(first, "%s", line);
        // A third: guest memory kept in a file (core/filemem.c), which iOS does not count against the app.
        struct pinguin_filemem_stats fm;
        pinguin_filemem_stats(&fm);
        pinguin_log(first, "memory, file: %llu MB mapped from it (%llu files), %llu MB of it on the disk, %llu MB punched out (%llu "
                    "punches, %llu refused, %llu ms, longest %llu ms, %llu MB waiting, %llu MB skipped), %llu pages found on the disk, "
                    "%llu missed by SEEK_DATA, %llu page-ins, %llu mappings it could not take, %llu MB kept in RAM "
                    "for memory given back (%s)",
                    (unsigned long long)(fm.mapped >> 20), (unsigned long long)fm.files,
                    (unsigned long long)(fm.on_disk >> 20),
                    (unsigned long long)(fm.punched >> 20), (unsigned long long)fm.punches,
                    (unsigned long long)fm.punch_failures, (unsigned long long)fm.punch_ms,
                    (unsigned long long)fm.punch_longest_ms, (unsigned long long)(fm.punch_waiting >> 20),
                    (unsigned long long)(fm.punch_skipped >> 20),
                    (unsigned long long)fm.found_on_disk, (unsigned long long)fm.rescued,
                    (unsigned long long)fm.page_ins,
                    (unsigned long long)fm.refused, (unsigned long long)(fm.reused >> 20), fm.where);
    }
    free(r->ranges);
    free(r);
}

struct cpu_use { int tid; char name[16]; uint64_t ns; };

_Static_assert(sizeof(((struct pinguin_thread *)0)->sys_ns) / sizeof(uint64_t) == MAX_SYSCALL, "one count per call");

// A thread's three system calls that took the most time since the last report, then counted again from zero: what a
// thread that uses little of a core waits in (People Playground's loading thread and main thread, both mostly waiting).
static void thread_calls(struct pinguin_thread *t, char *out, size_t cap) {
    int best[3] = {-1, -1, -1};
    for (int nr = 0; nr < MAX_SYSCALL; nr++) {
        if (!t->sys_calls[nr]) continue;
        for (int k = 0; k < 3; k++) {
            if (best[k] >= 0 && t->sys_ns[nr] <= t->sys_ns[best[k]]) continue;
            memmove(&best[k + 1], &best[k], (2 - (size_t)k) * sizeof(best[0]));
            best[k] = nr;
            break;
        }
    }
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < 3 && best[k] >= 0 && n + 64 < cap; k++)
        n += (size_t)snprintf(out + n, cap - n, "%s%s %u x, %llu ms", k ? "; " : "",
                              names[best[k]] ? names[best[k]] : "?", t->sys_calls[best[k]],
                              (unsigned long long)(t->sys_ns[best[k]] / 1000000));
    // Its nice and what the host made of it, and how fast it ran again when another thread woke its futex waits.
    int nice = pinguin_thread_nice(t);
    if (n && n + 64 < cap)
        n += (size_t)snprintf(out + n, cap - n, "; nice %d (%s)", nice, pinguin_host_nice_class(nice));
    if (n && t->woken && n + 120 < cap)
        n += (size_t)snprintf(out + n, cap - n, "; woken %u x, running again %llu us after on average, %u%% within "
                                                "50 us, at most %.1f ms", t->woken,
                              (unsigned long long)(t->woken_ns / t->woken / 1000), t->woken_fast * 100 / t->woken,
                              (double)t->woken_max_ns / 1e6);
    t->woken = t->woken_fast = 0;
    t->woken_ns = t->woken_max_ns = 0;
    memset(t->sys_calls, 0, sizeof(t->sys_calls));
    memset(t->sys_ns, 0, sizeof(t->sys_ns));
}

static void report_proc(struct pinguin_proc *p, void *arg) {
    uint64_t elapsed = *(const uint64_t *)arg;
    struct cpu_use top[8] = {{0}}, woken = {0};
    // Three calls, the nice and the wakes: 200 bytes left the wakes out after three long call names.
    char calls[8][320] = {{0}}, woken_calls[320] = "";
    unsigned woken_most = 0;
    uint64_t all = 0, wall = now_ns();
    unsigned sampled = 0;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        if (pinguin_ipc_trace && p->ipc_reports < 4 && sampled < 4 && pinguin_ipc_wait(t)) sampled++;
        // A thread in one system call for 10 s or more, named once a wait: what a hang waits on (a futex's word and
        // owner, a descriptor), whether or not frames still come (a loading screen keeps drawing while its loader
        // waits). The stall report only covers a frame that is late.
        uint64_t since = t->syscall_began_ns;
        // since can be after wall: the thread began a call while this report ran.
        if (t->in_syscall && since && since < wall && wall - since >= 10000000000ull && t->long_wait_told != since) {
            t->long_wait_told = since;
            char wait[400];
            pinguin_thread_wait_where(p, t, wait, sizeof(wait));
            if (wait[0])
                pinguin_log(p, "waits: tid %d (%s) for %llu s%s", t->tid, t->name[0] ? t->name : "?",
                            (unsigned long long)((wall - since) / 1000000000u), wait);
        }
        uint64_t now = pinguin_host_thread_cpu_ns(t->host), used = now > t->cpu_ns_seen ? now - t->cpu_ns_seen : 0;
        t->cpu_ns_seen = now;
        all += used;
        // Where it ran since the last report, if it was sampled; sampled from now on if it was busy (a twentieth of a
        // core or more: Mesa's own threads, which run translated Zink, use 5 to 15% each).
        pinguin_profile_report(p, t);
        t->profile_hot = elapsed && used * 20 >= elapsed;
        unsigned wakes = t->woken;
        int at = -1;
        for (int k = 0; k < 8; k++) {
            if (used <= top[k].ns) continue;
            memmove(&top[k + 1], &top[k], (7 - (size_t)k) * sizeof(top[0]));
            memmove(&calls[k + 1], &calls[k], (7 - (size_t)k) * sizeof(calls[0]));
            top[k] = (struct cpu_use){t->tid, {0}, used};
            memcpy(top[k].name, t->name, sizeof(top[k].name));
            thread_calls(t, calls[k], sizeof(calls[k]));
            at = k;
            break;
        }
        // The thread other threads woke most, 100 times a second or more, is listed whatever its share of a core: on a
        // fast CPU a thread that takes work at each wake (Feral's GL dispatch thread) stays under the 3 % below, and
        // how soon it ran again went unsaid (GitHub's arm64 runners).
        if (elapsed && wakes > woken_most && (uint64_t)wakes * 1000000000ull >= 100ull * elapsed) {
            woken_most = wakes;
            woken = (struct cpu_use){t->tid, {0}, used};
            memcpy(woken.name, t->name, sizeof(woken.name));
            if (at >= 0) memcpy(woken_calls, calls[at], sizeof(woken_calls));
            else thread_calls(t, woken_calls, sizeof(woken_calls));
        }
        // Counted from zero again for every thread, listed or not.
        memset(t->sys_calls, 0, sizeof(t->sys_calls));
        memset(t->sys_ns, 0, sizeof(t->sys_ns));
        t->woken = t->woken_fast = 0;
        t->woken_ns = t->woken_max_ns = 0;
    }
    if (sampled) p->ipc_reports++;
    // Who mapped and unmapped the most since the last report, then counted from zero.
    typeof(p->map_callers) callers;
    memcpy(callers, p->map_callers, sizeof(callers));
    memset(p->map_callers, 0, sizeof(p->map_callers));
    pthread_mutex_unlock(&p->lock);
    for (int kind = 0; kind < 2; kind++) {
        int best[3] = {-1, -1, -1};
        for (int i = 0; i < 8; i++) {
            if (callers[kind][i].calls < 64) continue;  // a thousand calls in 10 s or more
            for (int k = 0; k < 3; k++) {
                if (best[k] >= 0 && callers[kind][i].calls <= callers[kind][best[k]].calls) continue;
                memmove(&best[k + 1], &best[k], (2 - (size_t)k) * sizeof(best[0]));
                best[k] = i;
                break;
            }
        }
        if (best[0] < 0) continue;
        char line[900];
        int n = snprintf(line, sizeof(line), "threads pid %d: %s most from", p->pid, kind ? "mmap" : "munmap");
        for (int k = 0; k < 3 && best[k] >= 0 && n < (int)sizeof(line) - 200; k++) {
            char where[300];
            name_pcs(callers[kind][best[k]].pcs, 3, where, sizeof(where));
            n += snprintf(line + n, sizeof(line) - (size_t)n, "%s %s (%u x, %llu MB, sampled 1 in 16)", k ? ";" : "",
                          where, callers[kind][best[k]].calls * 16,
                          (unsigned long long)(callers[kind][best[k]].bytes * 16 >> 20));
        }
        pinguin_log(p, "%s", line);
    }
    if (elapsed) pinguin_sleep_report(p);
    if (!elapsed) return;  // first call
    bool woken_told = false;
    if (all * 100 / elapsed >= 5) {  // else idle: only its most woken thread, if any
        char line[512];
        int n = snprintf(line, sizeof(line), "threads pid %d: %llu%% of a core in all, %zu memory regions;", p->pid,
                         (unsigned long long)(all * 100 / elapsed), p->nmaps);
        for (int k = 0; k < 8 && top[k].ns * 100 / elapsed >= 3 && n < (int)sizeof(line) - 48; k++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %s (%d) %llu%%,", top[k].name[0] ? top[k].name : "?",
                          top[k].tid, (unsigned long long)(top[k].ns * 100 / elapsed));
        if (line[n - 1] == ',') line[n - 1] = 0;
        pinguin_log(p, "%s", line);
        for (int k = 0; k < 8 && top[k].ns * 100 / elapsed >= 3; k++)
            if (calls[k][0]) {
                pinguin_log(p, "threads pid %d: %s (%d) spent the most in %s", p->pid,
                            top[k].name[0] ? top[k].name : "?", top[k].tid, calls[k]);
                woken_told |= woken_most && top[k].tid == woken.tid;
            }
    }
    if (woken_most && !woken_told && woken_calls[0])
        pinguin_log(p, "threads pid %d: %s (%d) spent the most in %s", p->pid, woken.name[0] ? woken.name : "?",
                    woken.tid, woken_calls);
}

void pinguin_native_thread_report(void) {
    static uint64_t last;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t now = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec, elapsed = last ? now - last : 0;
    last = now;
    pinguin_profile_start();
    pinguin_procs_for_each(report_proc, &elapsed);
    pinguin_sound_report();
}

void pinguin_native_dump(void) {
    struct pinguin_proc *first __attribute__((cleanup(pinguin_proc_drop))) = NULL;
    pinguin_procs_for_each(first_proc, &first);
    pinguin_host_dump_threads(log_host_thread, first);
    pinguin_procs_for_each(dump_proc, NULL);
}

static void kill_proc(struct pinguin_proc *p, void *arg) {
    (void)arg;
    pinguin_signal_send(p, PINGUIN_SIGKILL, 0, 0);
}

void pinguin_native_kill_all(void) {
    pinguin_procs_for_each(kill_proc, NULL);
    pinguin_pause_wake();
}

static void signal_proc(struct pinguin_proc *p, void *arg) {
    pinguin_signal_send(p, *(const int *)arg, 0, 0);
}

void pinguin_native_signal_all(int sig) {
    pinguin_procs_for_each(signal_proc, &sig);
}

struct named_signal { const char *name; int sig, count; };

static void signal_named(struct pinguin_proc *p, void *arg) {
    struct named_signal *n = arg;
    const char *slash = strrchr(p->exe, '/');
    if (strcmp(slash ? slash + 1 : p->exe, n->name)) return;
    pinguin_signal_send(p, n->sig, 0, 0);
    n->count++;
}

static void count_named(struct pinguin_proc *p, void *arg) {
    struct named_signal *n = arg;
    const char *slash = strrchr(p->exe, '/');
    if (!strcmp(slash ? slash + 1 : p->exe, n->name)) n->count++;
}

int pinguin_native_processes_named(const char *name) {
    struct named_signal n = {name, 0, 0};
    pinguin_procs_for_each(count_named, &n);
    return n.count;
}

int pinguin_native_signal_named(const char *name, int sig) {
    struct named_signal n = {name, sig, 0};
    pinguin_procs_for_each(signal_named, &n);
    return n.count;
}

struct session_signal { int sid, sig, count; };

static void signal_session(struct pinguin_proc *p, void *arg) {
    struct session_signal *s = arg;
    if (p->sid != s->sid) return;
    pinguin_signal_send(p, s->sig, 0, 0);
    s->count++;
}

int pinguin_native_signal_session(int sid, int sig) {
    struct session_signal s = {sid, sig, 0};
    if (sid > 0) pinguin_procs_for_each(signal_session, &s);
    return s.count;
}

static void count_session(struct pinguin_proc *p, void *arg) {
    struct session_signal *s = arg;
    if (p->sid == s->sid) s->count++;
}

int pinguin_native_session_processes(int sid) {
    struct session_signal s = {sid, 0, 0};
    if (sid > 0) pinguin_procs_for_each(count_session, &s);
    return s.count;
}

struct session_walk { int sid; pinguin_session_activity *out; };

static void session_activity(struct pinguin_proc *p, void *arg) {
    struct session_walk *w = arg;
    if (p->sid != w->sid) return;
    pinguin_session_activity *out = w->out;
    out->processes++;
    out->file_bytes_read += __atomic_load_n(&p->file_bytes_read, __ATOMIC_RELAXED);
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        if (!t->host) continue;
        uint64_t now = pinguin_host_thread_cpu_ns(t->host);
        uint64_t used = t->cpu_ns_activity && now > t->cpu_ns_activity ? now - t->cpu_ns_activity : 0;
        t->cpu_ns_activity = now;
        out->threads++;
        out->cpu_ns += now;
        if (used <= out->busiest_ns) continue;
        out->busiest_ns = used;
        memcpy(out->busiest, t->name, sizeof(out->busiest));
        out->busiest[sizeof(out->busiest) - 1] = 0;
    }
    pthread_mutex_unlock(&p->lock);
}

int pinguin_native_session_activity(int sid, pinguin_session_activity *out) {
    memset(out, 0, sizeof(*out));
    if (sid <= 0) return 0;
    struct session_walk w = {sid, out};
    pinguin_procs_for_each(session_activity, &w);
    out->fex_blocks = pinguin_jit_compiled_in_session(sid);
    return out->processes;
}

void pinguin_sys_init_all(void) {
    static bool done;
    if (done) return;
    done = true;
    pinguin_sys_init_misc();
    pinguin_sys_init_signal();
    pinguin_sys_init_fs();
    pinguin_sys_init_mm();
    pinguin_sys_init_thread();
    pinguin_sys_init_proc();
    pinguin_sys_init_poll();
    pinguin_sys_init_timer();
    pinguin_sys_init_net();
    pinguin_sys_init_ipc();
    pinguin_sys_init_timerfd();
}
