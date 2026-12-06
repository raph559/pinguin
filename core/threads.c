#include "futex.h"
#include "host.h"
#include "jitpool.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "syscall.h"
#include "threads.h"
#include <stdlib.h>
#include <string.h>

static void *thread_main(void *arg) {
    struct md_thread *t = arg;
    md_signal_init_thread(&t->ctx);
    md_host_thread_init();
    int nice = __atomic_load_n(&t->proc->nice, __ATOMIC_RELAXED);
    if (nice) md_host_set_thread_nice(nice);
    t->applied_nice = nice;
    md_thread_running(1);
    md_run_thread(&t->ctx, md_syscall);
    md_host_thread_exit();
    md_thread_finished(t);
    return NULL;
}

int md_thread_start(struct md_thread *t) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1 << 20);
    int r = pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    return r ? -MD_EAGAIN : 0;
}

void md_thread_finished(struct md_thread *t) {
    struct md_proc *p = t->proc;
    md_thread_running(-1);
    if (t->clear_child_tid) {
        __atomic_store_n((uint32_t *)(uintptr_t)t->clear_child_tid, 0, __ATOMIC_SEQ_CST);
        md_futex_wake(md_mm_futex_key(p, t->clear_child_tid, true), 1, ~0u);
    }
    pthread_mutex_lock(&p->lock);
    for (struct md_thread **at = &p->threads; *at; at = &(*at)->next) {
        if (*at == t) { *at = t->next; break; }
    }
    md_signal_forget_thread();
    md_jit_release_resume_slot(t->resume_slot);
    t->resume_slot = -1;
    free(t->profile);
    t->profile = NULL;
    bool last = --p->nthreads == 0;
    if (last && !p->exiting) p->exit_status = (t->exit_code & 0xff) << 8;
    if (t != p->main_thread) free(t);
    pthread_mutex_unlock(&p->lock);
    if (last) md_proc_ended(p);
}

void (*md_proc_ended)(struct md_proc *p);

struct md_thread *md_thread_new(struct md_proc *p, int tid) {
    struct md_thread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->proc = p;
    t->tid = tid;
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

long md_clone_thread(md_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                     uint64_t child_tid) {
    struct md_proc *p = ctx->thread->proc;
    int tid = md_next_pid();
    struct md_thread *t = md_thread_new(p, tid);
    if (!t) return -MD_ENOMEM;
    memcpy(&t->ctx, ctx, sizeof(md_ctx));
    t->ctx.thread = t;
    t->ctx.terminate = 0;
    t->ctx.x[0] = 0;
    if (stack) t->ctx.sp = stack;
    if (flags & CLONE_SETTLS) t->ctx.tpidr = tls;
    t->sigmask = ctx->thread->sigmask;
    if (flags & CLONE_PARENT_SETTID) *(int32_t *)(uintptr_t)parent_tid = tid;
    if (flags & CLONE_CHILD_SETTID) *(int32_t *)(uintptr_t)child_tid = tid;
    if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = child_tid;
    int r = md_thread_start(t);
    if (r) {
        pthread_mutex_lock(&p->lock);
        for (struct md_thread **at = &p->threads; *at; at = &(*at)->next)
            if (*at == t) { *at = t->next; break; }
        p->nthreads--;
        pthread_mutex_unlock(&p->lock);
        free(t);
        return r;
    }
    return tid;
}
