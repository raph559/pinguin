#include "futex.h"
#include "family.h"
#include "host.h"
#include "jitpool.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "syscall.h"
#include "threads.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *thread_main(void *arg) {
    struct pinguin_thread *t = arg;
    pinguin_signal_init_thread(&t->ctx);
    pinguin_host_thread_init();
    int nice = pinguin_thread_nice(t);
    if (nice) pinguin_host_set_thread_nice(nice);
    t->applied_nice = nice;
    pinguin_thread_running(1);
    pinguin_family_hold(t);
    pinguin_run_thread(&t->ctx, pinguin_syscall);
    pinguin_host_thread_exit();
    pinguin_thread_finished(t);
    return NULL;
}

int pinguin_thread_start(struct pinguin_thread *t) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1 << 20);
    int r = pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    return r ? -PINGUIN_EAGAIN : 0;
}

void pinguin_thread_finished(struct pinguin_thread *t) {
    pinguin_fork_return(&t->ctx, true);
    struct pinguin_proc *p = t->proc;
    pinguin_thread_running(-1);
    if (t->clear_child_tid) {
        pinguin_family_hold(t);
        __atomic_store_n((uint32_t *)(uintptr_t)t->clear_child_tid, 0, __ATOMIC_SEQ_CST);
        int woke = pinguin_futex_wake(pinguin_mm_futex_key(p, t->clear_child_tid, true), 1, ~0u);
        if (p->family && getenv("PINGUIN_NATIVE_FAMILY_DEBUG"))
            pinguin_log(p, "family: pid %d tid %d clears its tid at 0x%llx, memory in place %d, woke %d", p->pid, t->tid,
                        (unsigned long long)t->clear_child_tid, pinguin_family_in_place(t), woke);
    }
    pinguin_family_release(t);
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread **at = &p->threads; *at; at = &(*at)->next) {
        if (*at == t) { *at = t->next; break; }
    }
    pinguin_signal_forget_thread();
    pinguin_jit_release_resume_slot(t->resume_slot);
    t->resume_slot = -1;
    free(t->profile);
    t->profile = NULL;
    bool last = --p->nthreads == 0;
    if (p->freezing) pthread_cond_broadcast(&p->ended_cv);
    if (last && !p->exiting) p->exit_status = (t->exit_code & 0xff) << 8;
    // A thread of a process that goes on: whether one a program waits for ended, and how (the process's own end is
    // logged on its own).
    int told = p->thread_end_reports++;
    if (!last && t != p->main_thread && (told < 64 || !(told % 64))) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
        pinguin_log(p, "pid %d tid %d (%s) ended after %.2f s with code %d; %d threads left", p->pid, t->tid,
                    t->name[0] ? t->name : "?", t->born_ns && ns > t->born_ns ? (double)(ns - t->born_ns) / 1e9 : 0.0,
                    t->exit_code, p->nthreads);
    }
    if (t != p->main_thread) free(t);
    pthread_mutex_unlock(&p->lock);
    if (last) pinguin_proc_ended(p);
}

void (*pinguin_proc_ended)(struct pinguin_proc *p);

struct pinguin_thread *pinguin_thread_new(struct pinguin_proc *p, int tid) {
    struct pinguin_thread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->proc = p;
    t->tid = tid;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t->born_ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
    t->ctx.thread = t;
    t->resume_slot = -1;
    pthread_mutex_lock(&p->lock);
    t->next = p->threads;
    p->threads = t;
    p->nthreads++;
    pthread_mutex_unlock(&p->lock);
    return t;
}

enum { CLONE_VM = 0x100, CLONE_FS = 0x200, CLONE_FILES = 0x400, CLONE_SIGHAND = 0x800, CLONE_VFORK = 0x4000,
       CLONE_PARENT = 0x8000, CLONE_THREAD = 0x10000, CLONE_SETTLS = 0x80000, CLONE_PARENT_SETTID = 0x100000,
       CLONE_CHILD_CLEARTID = 0x200000, CLONE_CHILD_SETTID = 0x1000000 };

long pinguin_clone_thread(pinguin_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                     uint64_t child_tid, bool turn) {
    struct pinguin_proc *p = ctx->thread->proc;
    int tid = pinguin_next_pid();
    struct pinguin_thread *t = pinguin_thread_new(p, tid);
    if (!t) return -PINGUIN_ENOMEM;
    memcpy(&t->ctx, ctx, sizeof(pinguin_ctx));
    t->ctx.thread = t;
    t->ctx.terminate = 0;
    t->ctx.x[0] = 0;
    if (stack) t->ctx.sp = stack;
    if (flags & CLONE_SETTLS) t->ctx.tpidr = tls;
    t->sigmask = ctx->thread->sigmask;
    t->has_own_nice = ctx->thread->has_own_nice;  // a new thread starts at its creator's nice, as on Linux
    t->own_nice = ctx->thread->own_nice;
    if (flags & CLONE_PARENT_SETTID) *(int32_t *)(uintptr_t)parent_tid = tid;
    if (flags & CLONE_CHILD_SETTID) *(int32_t *)(uintptr_t)child_tid = tid;
    if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = child_tid;
    if (turn) pinguin_fork_turn_thread_begins(ctx, t);
    int r = pinguin_thread_start(t);
    if (r) {
        pthread_mutex_lock(&p->lock);
        for (struct pinguin_thread **at = &p->threads; *at; at = &(*at)->next)
            if (*at == t) { *at = t->next; break; }
        p->nthreads--;
        pthread_mutex_unlock(&p->lock);
        free(t);
        return r;
    }
    return tid;
}
