// POSIX timers and setitimer: each armed timer is a host thread that raises the signal on expiry.
#include "linux_abi.h"
#include "md_signal.h"
#include "procs.h"
#include "syscall.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

struct md_timer {
    struct md_proc *proc;
    int id, signo, tid;  // tid: SIGEV_THREAD_ID target, 0 for the process
    bool realtime;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int64_t next_ns, interval_ns;  // absolute expiry (0: disarmed)
    bool deleted, running;
    int overrun;
};

enum { MAX_TIMERS = 256 };
static struct md_timer *timers[MAX_TIMERS];
static pthread_mutex_t timers_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ns(bool realtime) {
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void fire(struct md_timer *t) {
    if (t->tid) {
        struct md_proc *p = t->proc;
        pthread_mutex_lock(&p->lock);
        for (struct md_thread *th = p->threads; th; th = th->next)
            if (th->tid == t->tid) __atomic_or_fetch(&th->pending, MD_SIG_BIT(t->signo), __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&p->lock);
        md_request_exits(p);
    } else {
        md_signal_send(t->proc, t->signo, -2, 0);  // SI_TIMER
    }
}

static void *timer_thread(void *arg) {
    struct md_timer *t = arg;
    pthread_mutex_lock(&t->lock);
    while (!t->deleted) {
        if (!t->next_ns) { pthread_cond_wait(&t->changed, &t->lock); continue; }
        int64_t now = now_ns(t->realtime);
        if (now < t->next_ns) {
            int64_t until_rt = now_ns(true) + (t->next_ns - now);
            struct timespec until = {until_rt / 1000000000, until_rt % 1000000000};
            pthread_cond_timedwait(&t->changed, &t->lock, &until);
            continue;
        }
        if (t->proc->state == MD_PROC_ZOMBIE || t->proc->exiting) break;
        pthread_mutex_unlock(&t->lock);
        fire(t);
        pthread_mutex_lock(&t->lock);
        t->next_ns = t->interval_ns ? t->next_ns + t->interval_ns : 0;
    }
    t->running = false;
    bool deleted = t->deleted;
    pthread_mutex_unlock(&t->lock);
    if (deleted) {
        pthread_mutex_destroy(&t->lock);
        pthread_cond_destroy(&t->changed);
        free(t);
    }
    return NULL;
}

static struct md_timer *new_timer(struct md_proc *p, int signo, int tid, bool realtime) {
    struct md_timer *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->proc = p;
    t->signo = signo;
    t->tid = tid;
    t->realtime = realtime;
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->changed, NULL);
    pthread_mutex_lock(&timers_lock);
    t->id = -1;
    for (int i = 0; i < MAX_TIMERS; i++) if (!timers[i]) { timers[i] = t; t->id = i; break; }
    pthread_mutex_unlock(&timers_lock);
    if (t->id < 0) { free(t); return NULL; }
    t->running = true;
    pthread_t thread;
    pthread_create(&thread, NULL, timer_thread, t);
    pthread_detach(thread);
    return t;
}

bool md_timer_armed(struct md_proc *p) {
    bool armed = false;
    pthread_mutex_lock(&timers_lock);
    for (int i = 0; i < MAX_TIMERS && !armed; i++)
        if (timers[i] && timers[i]->proc == p && !timers[i]->deleted && timers[i]->signo) armed = timers[i]->next_ns != 0;
    pthread_mutex_unlock(&timers_lock);
    return armed;
}

static struct md_timer *find(struct md_proc *p, int id) {
    if (id < 0 || id >= MAX_TIMERS) return NULL;
    pthread_mutex_lock(&timers_lock);
    struct md_timer *t = timers[id] && timers[id]->proc == p ? timers[id] : NULL;
    pthread_mutex_unlock(&timers_lock);
    return t;
}

struct linux_sigevent { uint64_t value; int32_t signo, notify; int32_t tid; int32_t pad[11]; };
struct linux_itimerspec { struct md_linux_timespec interval, value; };

static void arm(struct md_timer *t, const struct linux_itimerspec *v, bool absolute, struct linux_itimerspec *old) {
    pthread_mutex_lock(&t->lock);
    if (old) {
        int64_t left = t->next_ns ? t->next_ns - now_ns(t->realtime) : 0;
        if (left < 0) left = 0;
        old->value = (struct md_linux_timespec){left / 1000000000, left % 1000000000};
        old->interval = (struct md_linux_timespec){t->interval_ns / 1000000000, t->interval_ns % 1000000000};
    }
    if (v) {
        int64_t value = v->value.tv_sec * 1000000000 + v->value.tv_nsec;
        t->interval_ns = v->interval.tv_sec * 1000000000 + v->interval.tv_nsec;
        t->next_ns = value ? (absolute ? value : now_ns(t->realtime) + value) : 0;
        pthread_cond_broadcast(&t->changed);
    }
    pthread_mutex_unlock(&t->lock);
}

SYS(timer_create) {
    UNUSED_ARGS;
    const struct linux_sigevent *ev = G(a1);
    int signo = ev ? ev->signo : MD_SIGALRM, tid = ev && ev->notify == 4 ? ev->tid : 0;
    if (ev && ev->notify == 1) signo = 0;  // SIGEV_NONE
    struct md_timer *t = new_timer(PROC(ctx), signo, tid, a0 == 0);
    if (!t) return -MD_EAGAIN;
    *(int32_t *)G(a2) = t->id;
    return 0;
}

SYS(timer_settime) {
    UNUSED_ARGS;
    struct md_timer *t = find(PROC(ctx), (int)a0);
    if (!t) return -MD_EINVAL;
    arm(t, G(a2), a1 & 1, G(a3));
    return 0;
}

SYS(timer_gettime) {
    UNUSED_ARGS;
    struct md_timer *t = find(PROC(ctx), (int)a0);
    if (!t) return -MD_EINVAL;
    arm(t, NULL, false, G(a1));
    return 0;
}

SYS(timer_getoverrun) { UNUSED_ARGS; return find(PROC(ctx), (int)a0) ? 0 : -MD_EINVAL; }

SYS(timer_delete) {
    UNUSED_ARGS;
    struct md_timer *t = find(PROC(ctx), (int)a0);
    if (!t) return -MD_EINVAL;
    pthread_mutex_lock(&timers_lock);
    timers[t->id] = NULL;
    pthread_mutex_unlock(&timers_lock);
    pthread_mutex_lock(&t->lock);
    t->deleted = true;
    pthread_cond_broadcast(&t->changed);
    pthread_mutex_unlock(&t->lock);
    return 0;
}

struct linux_itimerval { int64_t interval_sec, interval_usec, value_sec, value_usec; };

SYS(setitimer) {
    UNUSED_ARGS;
    if (a0 != 0) return -MD_EINVAL;  // ITIMER_REAL only
    struct md_proc *p = PROC(ctx);
    if (!p->real_timer) {
        p->real_timer = new_timer(p, MD_SIGALRM, 0, false);
        if (!p->real_timer) return -MD_EAGAIN;
    }
    struct md_timer *t = p->real_timer;
    const struct linux_itimerval *v = G(a1);
    struct linux_itimerval *old = G(a2);
    struct linux_itimerspec spec, previous;
    if (v) spec = (struct linux_itimerspec){{v->interval_sec, v->interval_usec * 1000}, {v->value_sec, v->value_usec * 1000}};
    arm(t, v ? &spec : NULL, false, old ? &previous : NULL);
    if (old) *old = (struct linux_itimerval){previous.interval.tv_sec, previous.interval.tv_nsec / 1000,
                                             previous.value.tv_sec, previous.value.tv_nsec / 1000};
    return 0;
}

SYS(getitimer) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    struct linux_itimerval *out = G(a1);
    memset(out, 0, sizeof(*out));
    if (!p->real_timer || a0 != 0) return a0 == 0 ? 0 : -MD_EINVAL;
    struct linux_itimerspec now;
    arm(p->real_timer, NULL, false, &now);
    *out = (struct linux_itimerval){now.interval.tv_sec, now.interval.tv_nsec / 1000, now.value.tv_sec, now.value.tv_nsec / 1000};
    return 0;
}

void md_sys_init_timer(void) {
    REG(107, timer_create); REG(110, timer_settime); REG(108, timer_gettime); REG(109, timer_getoverrun);
    REG(111, timer_delete); REG(103, setitimer); REG(102, getitimer);
}
