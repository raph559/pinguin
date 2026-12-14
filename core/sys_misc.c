#define _GNU_SOURCE
#include "fdtable.h"
#include "family.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "pinguin_signal.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))

void (*pinguin_on_process_exit)(pinguin_ctx *ctx, int wait_status);

SYS(exit_group) {
    UNUSED_ARGS;
    if (pinguin_on_process_exit) pinguin_on_process_exit(ctx, ((int)a0 & 0xff) << 8);
    else { ctx->thread->proc->exit_status = ((int)a0 & 0xff) << 8; ctx->terminate = 1; }
    return 0;
}

void (*pinguin_on_thread_exit)(pinguin_ctx *ctx, int code);

SYS(exit) {
    UNUSED_ARGS;
    if (pinguin_on_thread_exit) pinguin_on_thread_exit(ctx, (int)a0);
    else return sys_exit_group(ctx, a0, a1, a2, a3, a4, a5);
    return 0;
}

SYS(set_tid_address) {
    UNUSED_ARGS;
    ctx->thread->clear_child_tid = a0;
    return ctx->thread->tid;
}

// The list is kept only to be read back (Steam checks it); a dying thread's robust futexes are not released.
SYS(set_robust_list) {
    UNUSED_ARGS;
    if (a1 != 24) return -PINGUIN_EINVAL;
    ctx->thread->robust_head = a0;
    ctx->thread->robust_len = a1;
    return 0;
}

SYS(get_robust_list) {
    UNUSED_ARGS;
    struct pinguin_thread *t = ctx->thread;
    if (a0 && (int)a0 != t->tid) {
        struct pinguin_proc *p = PROC(ctx);
        pthread_mutex_lock(&p->lock);
        for (t = p->threads; t && t->tid != (int)a0; t = t->next) {}
        uint64_t head = t ? t->robust_head : 0, len = t ? t->robust_len : 0;
        pthread_mutex_unlock(&p->lock);
        if (!t) return -PINGUIN_ESRCH;
        *(uint64_t *)(uintptr_t)a1 = head;
        *(uint64_t *)(uintptr_t)a2 = len;
        return 0;
    }
    *(uint64_t *)(uintptr_t)a1 = t->robust_head;
    *(uint64_t *)(uintptr_t)a2 = t->robust_len ? t->robust_len : 24;
    return 0;
}
SYS(rseq) { UNUSED_ARGS; return -PINGUIN_ENOSYS; }
SYS(membarrier) { UNUSED_ARGS; return a0 == 0 ? 0 : 0; }

struct linux_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };

SYS(uname) {
    UNUSED_ARGS;
    struct linux_utsname *u = G(a0);
    memset(u, 0, sizeof(*u));
    strcpy(u->sysname, "Linux");
    strcpy(u->nodename, "pinguin");
    strcpy(u->release, "6.6.0-pinguin");
    strcpy(u->version, "#1 SMP PREEMPT");
    strcpy(u->machine, "aarch64");
    strcpy(u->domainname, "(none)");
    return 0;
}

SYS(getrandom) {
    UNUSED_ARGS;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -PINGUIN_EIO;
    ssize_t n = read(fd, G(a0), (size_t)a1);
    close(fd);
    return n < 0 ? -PINGUIN_EIO : n;
}

// Landlock (create_ruleset, add_rule, restrict_self) answers as a kernel that has it switched off: the layer does not
// sandbox guest programs from each other or from the guest root, and programs that probe for it carry on without.
SYS(landlock) { UNUSED_ARGS; return -PINGUIN_EOPNOTSUPP; }

// FEX-Emu asks which persona it runs as before starting a program. 0xffffffff only queries.
SYS(personality) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    uint32_t old = p->persona;
    if ((uint32_t)a0 != 0xffffffffu) p->persona = (uint32_t)a0;
    return old;
}

SYS(getuid) { UNUSED_ARGS; return PINGUIN_GUEST_UID; }
SYS(getresuid) {
    UNUSED_ARGS;
    if (!a0 || !a1 || !a2) return -PINGUIN_EFAULT;
    uint32_t *r = G(a0), *e = G(a1), *s = G(a2);
    *r = *e = *s = 1000;
    return 0;
}
SYS(setid) { UNUSED_ARGS; return 0; }

// A guest runs as one unprivileged user: real, effective and saved user and group ids are all PINGUIN_GUEST_UID.
// Linux lets such a process set an id only to one it already has (-1 keeps it) and refuses any other with EPERM.
// The X server tries seteuid(0) to learn whether it runs setuid; when that works it ignores LIBGL_DRIVERS_PATH.
static bool own_id(uint64_t id) { return (uint32_t)id == 0xffffffffu || (uint32_t)id == PINGUIN_GUEST_UID; }
SYS(setid1) {  // setuid, setgid
    UNUSED_ARGS;
    if ((uint32_t)a0 == 0xffffffffu) return -PINGUIN_EINVAL;
    return own_id(a0) ? 0 : -PINGUIN_EPERM;
}
SYS(setid2) { UNUSED_ARGS; return own_id(a0) && own_id(a1) ? 0 : -PINGUIN_EPERM; }  // setreuid, setregid
SYS(setid3) { UNUSED_ARGS; return own_id(a0) && own_id(a1) && own_id(a2) ? 0 : -PINGUIN_EPERM; }  // setresuid, setresgid
SYS(setfsid) { UNUSED_ARGS; return PINGUIN_GUEST_UID; }  // setfsuid, setfsgid: the previous id, and never an error
SYS(getgroups) { UNUSED_ARGS; if (a0 >= 1) *(uint32_t *)G(a1) = 1000; return 1; }

SYS(getpid) { UNUSED_ARGS; return PROC(ctx)->pid; }
SYS(getppid) { UNUSED_ARGS; return PROC(ctx)->ppid; }
SYS(gettid) { UNUSED_ARGS; return ctx->thread->tid; }

struct linux_rlimit { uint64_t cur, max; };

static void rlimit_of(int resource, struct linux_rlimit *out) {
    const uint64_t inf = ~0ull;
    switch (resource) {
    case 3: *out = (struct linux_rlimit){8 << 20, inf}; break;    // RLIMIT_STACK
    case 7: *out = (struct linux_rlimit){PINGUIN_MAX_FDS, PINGUIN_MAX_FDS}; break;      // RLIMIT_NOFILE
    case 6: *out = (struct linux_rlimit){4096, 4096}; break;      // RLIMIT_NPROC
    case 4: *out = (struct linux_rlimit){0, inf}; break;          // RLIMIT_CORE
    default: *out = (struct linux_rlimit){inf, inf};
    }
}

SYS(prlimit64) {
    UNUSED_ARGS;
    if (a3) rlimit_of((int)a1, G(a3));
    return 0;
}

SYS(getrlimit) { UNUSED_ARGS; rlimit_of((int)a0, G(a1)); return 0; }
SYS(setrlimit) { UNUSED_ARGS; return 0; }

static clockid_t host_clock(uint64_t id) {
    switch (id) {
    case 0: return CLOCK_REALTIME;
    case 1: case 4: case 7: return CLOCK_MONOTONIC;  // monotonic, monotonic raw, boottime
    case 5: return CLOCK_REALTIME;                   // realtime coarse
    case 6: return CLOCK_MONOTONIC;                  // monotonic coarse
    case 2: return CLOCK_PROCESS_CPUTIME_ID;
    case 3: return CLOCK_THREAD_CPUTIME_ID;
    default: return (clockid_t)-1;
    }
}

SYS(clock_gettime) {
    UNUSED_ARGS;
    clockid_t c = host_clock(a0);
    if (c == (clockid_t)-1) return -PINGUIN_EINVAL;
    struct timespec t;
    clock_gettime(c, &t);
    struct pinguin_linux_timespec *out = G(a1);
    out->tv_sec = t.tv_sec;
    out->tv_nsec = t.tv_nsec;
    return 0;
}

SYS(clock_getres) {
    UNUSED_ARGS;
    if (a1) { struct pinguin_linux_timespec *out = G(a1); out->tv_sec = 0; out->tv_nsec = 1; }
    return 0;
}

SYS(gettimeofday) {
    UNUSED_ARGS;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (a0) { int64_t *out = G(a0); out[0] = tv.tv_sec; out[1] = tv.tv_usec; }
    return 0;
}

static long sleep_until(int64_t deadline_ns, bool absolute_realtime, struct pinguin_linux_timespec *remaining) {
    for (;;) {
        struct timespec now;
        clock_gettime(absolute_realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
        int64_t left = deadline_ns - ((int64_t)now.tv_sec * 1000000000 + now.tv_nsec);
        if (left <= 0) return 0;
        if (pinguin_signal_interrupt_check()) {
            pinguin_ctx *ctx = pinguin_current_ctx();
            if (ctx) pinguin_family_hold(ctx->thread);
            if (remaining) { remaining->tv_sec = left / 1000000000; remaining->tv_nsec = left % 1000000000; }
            return -PINGUIN_EINTR;
        }
        int64_t slice = left < 20 * 1000 * 1000 ? left : 20 * 1000 * 1000;
        struct timespec pause = {0, (long)slice};
        nanosleep(&pause, NULL);
    }
}

static int64_t now_ns(bool realtime) {
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

// base plus a duration in nanoseconds, held at INT64_MAX: `sleep infinity` asks for the largest time_t of seconds,
// which overflowed into a deadline already past, so it returned at once.
static int64_t later_ns(int64_t base, int64_t sec, int64_t nsec) {
    if (sec > (INT64_MAX - base - nsec) / 1000000000) return INT64_MAX;
    return base + sec * 1000000000 + nsec;
}

// A sleep for the 10 s report: what was asked (from now to the deadline) and what it took.
static long counted_sleep(struct pinguin_proc *p, int64_t deadline, bool realtime, bool absolute,
                          struct pinguin_linux_timespec *remaining) {
    int64_t began = now_ns(realtime);
    long r = sleep_until(deadline, realtime, remaining);
    int64_t asked = deadline > began ? deadline - began : 0, slept = now_ns(realtime) - began;
    static const int64_t bounds[5] = {1000000, 5000000, 20000000, 50000000, 100000000};
    int k = 0;
    while (k < 5 && asked >= bounds[k]) k++;
    p->sleeps.by_asked[k]++;
    if (absolute) p->sleeps.absolute++; else p->sleeps.relative++;
    if (realtime) p->sleeps.realtime++; else p->sleeps.monotonic++;
    p->sleeps.asked_ns += (uint64_t)(asked < INT64_MAX / 4 ? asked : 0);
    p->sleeps.slept_ns += (uint64_t)slept;
    if (!r && slept > asked) {
        p->sleeps.over_ns += (uint64_t)(slept - asked);
        if ((uint64_t)(slept - asked) > p->sleeps.longest_over_ns) p->sleeps.longest_over_ns = (uint64_t)(slept - asked);
    }
    return r;
}

SYS(nanosleep) {
    UNUSED_ARGS;
    const struct pinguin_linux_timespec *req = G(a0);
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000) return -PINGUIN_EINVAL;
    return counted_sleep(PROC(ctx), later_ns(now_ns(false), req->tv_sec, req->tv_nsec), false, false, G(a1));
}

SYS(clock_nanosleep) {
    UNUSED_ARGS;
    const struct pinguin_linux_timespec *req = G(a2);
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000) return -PINGUIN_EINVAL;
    bool absolute = a1 & 1;
    bool realtime = a0 == 0 || a0 == 5;
    return counted_sleep(PROC(ctx), later_ns(absolute ? 0 : now_ns(realtime), req->tv_sec, req->tv_nsec), realtime,
                         absolute, absolute ? NULL : G(a3));
}

// The 10 s report's line on p's sleeps, and how far its three clocks went since the last one: they move together on a
// host whose clocks are right, so a game that sleeps much longer than it means to computes its sleeps from another
// time source (an x86 time stamp counter scaled at the wrong rate, say).
void pinguin_sleep_report(struct pinguin_proc *p) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t now[3] = {(uint64_t)now_ns(true), (uint64_t)now_ns(false), (uint64_t)tv.tv_sec * 1000000000u + (uint64_t)tv.tv_usec * 1000u};
    uint64_t moved[3];
    for (int k = 0; k < 3; k++) {
        moved[k] = p->sleeps.clocks_at[k] ? now[k] - p->sleeps.clocks_at[k] : 0;
        p->sleeps.clocks_at[k] = now[k];
    }
    uint64_t n = 0;
    for (int k = 0; k < 6; k++) n += p->sleeps.by_asked[k];
    if (n)
        pinguin_log(p, "sleeps pid %d, 10 s: %llu (asked under 1 ms %llu, 1-5 %llu, 5-20 %llu, 20-50 %llu, 50-100 %llu, "
                       "more %llu; %llu relative, %llu to a deadline; %llu on the real-time clock, %llu monotonic): %.1f "
                       "ms asked a sleep, %.1f ms slept, %.2f ms over on average, %.1f ms at most; clocks moved: real time "
                       "%.3f s, monotonic %.3f s, gettimeofday %.3f s",
                    p->pid, (unsigned long long)n, (unsigned long long)p->sleeps.by_asked[0],
                    (unsigned long long)p->sleeps.by_asked[1], (unsigned long long)p->sleeps.by_asked[2],
                    (unsigned long long)p->sleeps.by_asked[3], (unsigned long long)p->sleeps.by_asked[4],
                    (unsigned long long)p->sleeps.by_asked[5], (unsigned long long)p->sleeps.relative,
                    (unsigned long long)p->sleeps.absolute, (unsigned long long)p->sleeps.realtime,
                    (unsigned long long)p->sleeps.monotonic, (double)p->sleeps.asked_ns / 1e6 / (double)n,
                    (double)p->sleeps.slept_ns / 1e6 / (double)n, (double)p->sleeps.over_ns / 1e6 / (double)n,
                    (double)p->sleeps.longest_over_ns / 1e6, (double)moved[0] / 1e9, (double)moved[1] / 1e9,
                    (double)moved[2] / 1e9);
    memset(p->sleeps.by_asked, 0, sizeof(p->sleeps.by_asked));
    p->sleeps.relative = p->sleeps.absolute = p->sleeps.realtime = p->sleeps.monotonic = 0;
    p->sleeps.asked_ns = p->sleeps.slept_ns = p->sleeps.over_ns = p->sleeps.longest_over_ns = 0;
}

// A thread that yields again and again waits for another without blocking: Tomb Raider's main thread yielded 400 000
// times a second. The host's yield returns at once when no thread of its priority waits for the core (Darwin's
// swtch_pri), so such a thread kept a whole core, one the threads it waited for could have used. Past 32 yields within
// a millisecond, each one sleeps 50 us instead: the core goes to whoever needs it, the thread still looks about 20
// times a millisecond, and what it waits for is seen at most that much later.
SYS(sched_yield) {
    UNUSED_ARGS;
    struct pinguin_thread *t = ctx->thread;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
    if (t && ns - t->yield_since > 1000000) t->yield_since = ns, t->yields = 0;
    if (!t || ++t->yields <= 32) {
        sched_yield();
    } else {
        struct timespec nap = {0, 50000};
        nanosleep(&nap, NULL);
    }
    return 0;
}

SYS(sched_getaffinity) {
    UNUSED_ARGS;
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    size_t bytes = a1 < 128 ? (size_t)a1 : 128;
    memset(G(a2), 0, bytes);
    for (long i = 0; i < cpus && (size_t)i < bytes * 8; i++) ((uint8_t *)G(a2))[i / 8] |= (uint8_t)(1 << (i % 8));
    return (long)(bytes < 8 ? bytes : 8);
}

SYS(sched_setaffinity) { UNUSED_ARGS; return 0; }
SYS(sched_getparam) { UNUSED_ARGS; *(int *)G(a1) = 0; return 0; }
SYS(sched_getscheduler) { UNUSED_ARGS; return 0; }

// What a program asks of the scheduler, logged: the first 64 asks, then one in 256. A thread another one waits on
// that lowered itself runs at a lower host class and answers later (pinguin_host_nice_class).
static _Atomic uint64_t sched_asks;
static bool log_sched_ask(void) {
    uint64_t n = atomic_fetch_add(&sched_asks, 1) + 1;
    return n <= 64 || !(n % 256);
}

static const char *thread_name(pinguin_ctx *ctx, int tid) {
    if (!tid || tid == ctx->thread->tid) return ctx->thread->name[0] ? ctx->thread->name : "?";
    return "another thread";
}

// Every guest thread runs under SCHED_OTHER: a policy or real-time priority asked for is not applied.
SYS(sched_setscheduler) {
    UNUSED_ARGS;
    int priority = a2 ? *(const int *)G(a2) : -1;
    if (log_sched_ask())
        pinguin_log(PROC(ctx), "sched: tid %d (%s) asked policy %d, priority %d for tid %d (%s): not applied",
                    ctx->thread->tid, ctx->thread->name[0] ? ctx->thread->name : "?", (int)a1, priority, (int)a0,
                    thread_name(ctx, (int)a0));
    return 0;
}

SYS(sched_setparam) {
    UNUSED_ARGS;
    int priority = a1 ? *(const int *)G(a1) : -1;
    if (log_sched_ask())
        pinguin_log(PROC(ctx), "sched: tid %d (%s) asked priority %d for tid %d (%s): not applied", ctx->thread->tid,
                    ctx->thread->name[0] ? ctx->thread->name : "?", priority, (int)a0, thread_name(ctx, (int)a0));
    return 0;
}
// SCHED_FIFO and SCHED_RR span 1 to 99; the other policies have no priorities.
SYS(sched_get_priority_max) { UNUSED_ARGS; return a0 == 1 || a0 == 2 ? 99 : 0; }
SYS(sched_get_priority_min) { UNUSED_ARGS; return a0 == 1 || a0 == 2 ? 1 : 0; }
static struct pinguin_proc *find_prio_proc(struct pinguin_proc *self, int who) {
    if (who == 0 || who == self->pid) return pinguin_proc_ref(self);
    struct pinguin_proc *target = pinguin_procs_find(who);
    if (target) return target;
    pthread_mutex_lock(&self->lock);
    for (struct pinguin_thread *t = self->threads; t; t = t->next) {
        if (t->tid == who) {
            target = pinguin_proc_ref(self);
            break;
        }
    }
    pthread_mutex_unlock(&self->lock);
    return target;
}

struct pgrp_prio { int pgid, nice, matched; };

static void set_pgrp_nice(struct pinguin_proc *q, void *arg) {
    struct pgrp_prio *pp = arg;
    if (q->pgid != pp->pgid) return;
    __atomic_store_n(&q->nice, pp->nice, __ATOMIC_RELEASE);
    pinguin_request_exits(q);
    pp->matched = 1;
}

static void get_pgrp_nice(struct pinguin_proc *q, void *arg) {
    struct pgrp_prio *pp = arg;
    if (q->pgid != pp->pgid) return;
    int n = __atomic_load_n(&q->nice, __ATOMIC_RELAXED);
    if (!pp->matched || n < pp->nice) pp->nice = n;
    pp->matched = 1;
}

// For PRIO_PROCESS: the thread `who` names on its own, as Linux takes it (nice is a thread's there): 0, the calling
// thread, or the tid of one of the process's threads other than its first, whose tid is the process's pid. NULL for a
// process's pid, which sets the whole process (renice -p of Steam's helpers by compat-exec moves all their threads).
// An engine that lowers one worker thread (an asynchronous loader, an audio streamer) lowered every thread of the game
// before: on iOS its main thread then ran at the background class, whose timers fire up to ~100 ms late, and Rocket
// League's 10 ms frame sleeps took 97 ms (build 261, 9-10 fps).
static struct pinguin_thread *own_thread(pinguin_ctx *ctx, int who) {
    if (who == 0) return ctx->thread;
    struct pinguin_proc *self = PROC(ctx);
    if (who == self->pid) return NULL;
    struct pinguin_thread *found = NULL;
    pthread_mutex_lock(&self->lock);
    for (struct pinguin_thread *t = self->threads; t && !found; t = t->next)
        if (t->tid == who) found = t;
    pthread_mutex_unlock(&self->lock);
    return found;
}

SYS(getpriority) {
    UNUSED_ARGS;
    struct pinguin_proc *self = PROC(ctx);
    int which = (int)a0, who = (int)a1;
    if (which == 0) {
        struct pinguin_thread *t = own_thread(ctx, who);
        if (t) return 20 - pinguin_thread_nice(t);
        struct pinguin_proc *target = find_prio_proc(self, who);
        if (!target) return -PINGUIN_ESRCH;
        int n = __atomic_load_n(&target->nice, __ATOMIC_RELAXED);
        pinguin_proc_unref(target);
        return 20 - n;
    }
    if (which == 1) {
        struct pgrp_prio pp = {who ? who : self->pgid, 0, 0};
        pinguin_procs_for_each(get_pgrp_nice, &pp);
        return pp.matched ? 20 - pp.nice : -PINGUIN_ESRCH;
    }
    if (which == 2) return 20 - __atomic_load_n(&self->nice, __ATOMIC_RELAXED);
    return -PINGUIN_EINVAL;
}

// struct sched_attr of the size Linux knows (SCHED_ATTR_SIZE_VER1): every guest thread runs under SCHED_OTHER with
// its process's nice value. .NET reads it for each thread it starts.
SYS(sched_getattr) {
    UNUSED_ARGS;
    uint32_t size = (uint32_t)a2;
    if (!a1 || (int)a0 < 0 || size < 48 || size > 4096 || a3) return -PINGUIN_EINVAL;
    int nice;
    struct pinguin_thread *own = own_thread(ctx, (int)a0);
    if (own) {
        nice = pinguin_thread_nice(own);
    } else {
        struct pinguin_proc *target = find_prio_proc(PROC(ctx), (int)a0);
        if (!target) return -PINGUIN_ESRCH;
        nice = __atomic_load_n(&target->nice, __ATOMIC_RELAXED);
        pinguin_proc_unref(target);
    }
    uint8_t *attr = G(a1);
    memset(attr, 0, size);
    uint32_t known = size < 56 ? size : 56;
    memcpy(attr, &known, 4);       // size; sched_policy 0 (SCHED_OTHER) and sched_flags 0 follow
    memcpy(attr + 16, &nice, 4);   // sched_nice; priority, runtime, deadline, period and clamps stay 0
    return 0;
}

SYS(setpriority) {
    UNUSED_ARGS;
    struct pinguin_proc *self = PROC(ctx);
    int which = (int)a0, who = (int)a1, prio = (int)a2;
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    if (log_sched_ask())
        pinguin_log(self, "sched: tid %d (%s) set nice %d for %s %d (%s): host class %s", ctx->thread->tid,
                    ctx->thread->name[0] ? ctx->thread->name : "?", prio,
                    which == 0 ? "thread or process" : which == 1 ? "process group" : "user", who,
                    which == 0 ? thread_name(ctx, who) : "-", pinguin_host_nice_class(prio));
    if (which == 0) {
        struct pinguin_thread *t = own_thread(ctx, who);
        if (t) {
            __atomic_store_n(&t->own_nice, prio, __ATOMIC_RELEASE);
            t->has_own_nice = true;
            if (t == ctx->thread) {
                pinguin_host_set_thread_nice(prio);
                t->applied_nice = prio;
            } else {
                pinguin_request_exits(self);  // the other thread applies it at its next exit (native.c after_exit)
            }
            return 0;
        }
        struct pinguin_proc *target = find_prio_proc(self, who);
        if (!target) return -PINGUIN_ESRCH;
        __atomic_store_n(&target->nice, prio, __ATOMIC_RELEASE);
        if (target == self) {
            int nice = pinguin_thread_nice(ctx->thread);  // a thread with a nice of its own keeps it
            pinguin_host_set_thread_nice(nice);
            ctx->thread->applied_nice = nice;
        }
        if (target != self || target->nthreads > 1) pinguin_request_exits(target);
        pinguin_proc_unref(target);
        return 0;
    }
    if (which == 1) {
        struct pgrp_prio pp = {who ? who : self->pgid, prio, 0};
        pinguin_procs_for_each(set_pgrp_nice, &pp);
        if (!pp.matched) return -PINGUIN_ESRCH;
        if (self->pgid == pp.pgid) {
            pinguin_host_set_thread_nice(prio);
            ctx->thread->applied_nice = prio;
        }
        return 0;
    }
    if (which == 2) return 0;
    return -PINGUIN_EINVAL;
}

struct linux_sysinfo { int64_t uptime; uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
                       uint16_t procs, pad; uint32_t pad2; uint64_t totalhigh, freehigh; uint32_t mem_unit; char f[4]; };

SYS(sysinfo) {
    UNUSED_ARGS;
    struct linux_sysinfo *s = G(a0);
    memset(s, 0, sizeof(*s));
    s->uptime = now_ns(false) / 1000000000;
    pinguin_host_memory_info(&s->totalram, &s->freeram);
    s->procs = 1;
    s->mem_unit = 1;
    return 0;
}

SYS(prctl) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    switch (a0) {
    case 15: strncpy(ctx->thread->name, G(pinguin_mm_low_to_host(p, a1)), 15); ctx->thread->name[15] = 0; return 0;  // PR_SET_NAME
    case 16: strcpy(G(pinguin_mm_low_to_host(p, a1)), ctx->thread->name[0] ? ctx->thread->name : "pinguin"); return 0;  // PR_GET_NAME
    case 1: case 36: case 38: case 4: case 22: case 29: case 0x59616d61: case 0x53564d41: return 0;  // pdeathsig, child subreaper, no_new_privs, dumpable, seccomp, timerslack, ptracer, set_vma
    case 30: return 50000;  // PR_GET_TIMERSLACK
    case 3: return 1;  // PR_GET_DUMPABLE
    default: return -PINGUIN_EINVAL;
    }
}

SYS(times) {
    UNUSED_ARGS;
    if (a0) memset(G(a0), 0, 32);
    return (long)(now_ns(false) / 10000000);
}

SYS(getrusage) {
    UNUSED_ARGS;
    memset(G(a1), 0, 144);
    return 0;
}

SYS(getcpu) {
    UNUSED_ARGS;
    if (a0) *(uint32_t *)G(a0) = 0;
    if (a1) *(uint32_t *)G(a1) = 0;
    return 0;
}

// kcmp(pid1, pid2, type, idx1, idx2): Mesa/DXVK/Wine compare open file descriptions with KCMP_FILE (0).
SYS(kcmp) {
    UNUSED_ARGS;
    if (a2 != 0) return -PINGUIN_EOPNOTSUPP;
    struct pinguin_proc *self = PROC(ctx);
    struct pinguin_proc *p1 = (int)a0 == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find((int)a0);
    if (!p1) return -PINGUIN_ESRCH;
    struct pinguin_proc *p2 = (int)a1 == self->pid ? pinguin_proc_ref(self) : pinguin_procs_find((int)a1);
    if (!p2) { pinguin_proc_unref(p1); return -PINGUIN_ESRCH; }
    struct pinguin_file *f1 = pinguin_fd_get(p1, (int)a3), *f2 = pinguin_fd_get(p2, (int)a4);
    long r;
    if (!f1 || !f2) r = -PINGUIN_EBADF;
    else r = f1 == f2 ? 0 : (uintptr_t)f1 < (uintptr_t)f2 ? 1 : 2;
    if (f1) pinguin_file_unref(f1);
    if (f2) pinguin_file_unref(f2);
    pinguin_proc_unref(p1);
    pinguin_proc_unref(p2);
    return r;
}

void pinguin_sys_init_misc(void) {
    REG(92, personality);
    REG(444, landlock); REG(445, landlock); REG(446, landlock);
    REG(94, exit_group); REG(93, exit); REG(96, set_tid_address); REG(99, set_robust_list); REG(100, get_robust_list); REG(293, rseq);
    REG(283, membarrier); REG(160, uname); REG(278, getrandom);
    pinguin_sys_register(174, "getuid", sys_getuid); pinguin_sys_register(175, "geteuid", sys_getuid);
    pinguin_sys_register(176, "getgid", sys_getuid); pinguin_sys_register(177, "getegid", sys_getuid);
    pinguin_sys_register(148, "getresuid", sys_getresuid); pinguin_sys_register(150, "getresgid", sys_getresuid);
    pinguin_sys_register(143, "setregid", sys_setid2); pinguin_sys_register(144, "setgid", sys_setid1);
    pinguin_sys_register(145, "setreuid", sys_setid2); pinguin_sys_register(146, "setuid", sys_setid1);
    pinguin_sys_register(147, "setresuid", sys_setid3); pinguin_sys_register(149, "setresgid", sys_setid3);
    pinguin_sys_register(151, "setfsuid", sys_setfsid); pinguin_sys_register(152, "setfsgid", sys_setfsid);
    REG(158, getgroups); pinguin_sys_register(159, "setgroups", sys_setid);
    REG(172, getpid); REG(173, getppid); REG(178, gettid); REG(261, prlimit64); REG(163, getrlimit);
    REG(164, setrlimit); REG(113, clock_gettime); REG(114, clock_getres); REG(169, gettimeofday);
    REG(101, nanosleep); REG(115, clock_nanosleep); REG(124, sched_yield); REG(123, sched_getaffinity);
    REG(122, sched_setaffinity); REG(121, sched_getparam); REG(120, sched_getscheduler); REG(275, sched_getattr);
    REG(119, sched_setscheduler); REG(118, sched_setparam); REG(125, sched_get_priority_max); REG(126, sched_get_priority_min);
    REG(141, getpriority); REG(140, setpriority); REG(179, sysinfo);
    REG(167, prctl); REG(153, times); REG(165, getrusage); REG(168, getcpu); REG(272, kcmp);
}
