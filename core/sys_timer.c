// POSIX timers and setitimer: each timer owns a worker until it is deleted or its guest process ends.
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "procs.h"
#include "syscall.h"
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#define G(p) ((void *)(uintptr_t)(p))

struct pinguin_timer {
    struct pinguin_proc *proc;
    int signo, tid;  // tid: SIGEV_THREAD_ID target, 0 for the process
    bool realtime;
    pthread_t worker;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int64_t next_ns, interval_ns;  // absolute expiry (0: disarmed)
    bool stopping;
};

enum { MAX_TIMERS = 256 };
static struct pinguin_timer *timers[MAX_TIMERS];
static pthread_mutex_t timers_lock = PTHREAD_MUTEX_INITIALIZER;  // timers[] and each process's real_timer

static const int64_t ns_per_second = 1000000000;

static int64_t now_ns(bool realtime) {
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * ns_per_second + t.tv_nsec;
}

static int64_t add_ns(int64_t start, int64_t delay) {
    return start > INT64_MAX - delay ? INT64_MAX : start + delay;
}

static void fire(struct pinguin_timer *t) {
    if (!t->signo) return;
    if (t->tid) {
        struct pinguin_proc *p = t->proc;
        pthread_mutex_lock(&p->lock);
        for (struct pinguin_thread *th = p->threads; th; th = th->next)
            if (th->tid == t->tid) __atomic_or_fetch(&th->pending, PINGUIN_SIG_BIT(t->signo), __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&p->lock);
        pinguin_request_exits(p);
    } else {
        pinguin_signal_send(t->proc, t->signo, -2, 0);  // SI_TIMER
    }
}

static void *timer_thread(void *arg) {
    struct pinguin_timer *t = arg;
    pthread_mutex_lock(&t->lock);
    while (!t->stopping) {
        if (!t->next_ns) { pthread_cond_wait(&t->changed, &t->lock); continue; }
        int64_t now = now_ns(t->realtime);
        if (now < t->next_ns) {
            int64_t until_rt = t->realtime ? t->next_ns : add_ns(now_ns(true), t->next_ns - now);
            struct timespec until = {until_rt / ns_per_second, until_rt % ns_per_second};
            pthread_cond_timedwait(&t->changed, &t->lock, &until);
            continue;
        }
        if (__atomic_load_n(&t->proc->exiting, __ATOMIC_ACQUIRE)) break;
        // A concurrent timer_settime must be able to replace this schedule while the signal is sent.
        t->next_ns = t->interval_ns ? add_ns(t->next_ns, t->interval_ns) : 0;
        pthread_mutex_unlock(&t->lock);
        fire(t);
        pthread_mutex_lock(&t->lock);
    }
    pthread_mutex_unlock(&t->lock);
    return NULL;
}

static struct pinguin_timer *new_timer(struct pinguin_proc *p, int signo, int tid, bool realtime) {
    struct pinguin_timer *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->proc = p;
    t->signo = signo;
    t->tid = tid;
    t->realtime = realtime;
    if (!pthread_mutex_init(&t->lock, NULL)) {
        if (!pthread_cond_init(&t->changed, NULL)) {
            if (!pthread_create(&t->worker, NULL, timer_thread, t)) return t;
            pthread_cond_destroy(&t->changed);
        }
        pthread_mutex_destroy(&t->lock);
    }
    free(t);
    return NULL;
}

static void stop_timer(struct pinguin_timer *t) {
    pthread_mutex_lock(&t->lock);
    t->stopping = true;
    pthread_cond_signal(&t->changed);
    pthread_mutex_unlock(&t->lock);
}

static void join_timer(struct pinguin_timer *t) {
    pthread_join(t->worker, NULL);
    pthread_cond_destroy(&t->changed);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

void pinguin_timers_release(struct pinguin_proc *p, bool exec) {
    struct pinguin_timer *removed[MAX_TIMERS + 1];
    int count = 0;
    pthread_mutex_lock(&timers_lock);
    for (int i = 0; i < MAX_TIMERS; i++) if (timers[i] && timers[i]->proc == p) {
        removed[count++] = timers[i];
        timers[i] = NULL;
    }
    if (!exec && p->real_timer) {
        removed[count++] = p->real_timer;
        p->real_timer = NULL;
    }
    pthread_mutex_unlock(&timers_lock);
    for (int i = 0; i < count; i++) stop_timer(removed[i]);
    for (int i = 0; i < count; i++) join_timer(removed[i]);
}

static bool is_armed(struct pinguin_timer *t) {
    if (!t || !t->signo) return false;
    pthread_mutex_lock(&t->lock);
    bool armed = t->next_ns != 0;
    pthread_mutex_unlock(&t->lock);
    return armed;
}

bool pinguin_timer_armed(struct pinguin_proc *p) {
    pthread_mutex_lock(&timers_lock);
    bool armed = is_armed(p->real_timer);
    for (int i = 0; i < MAX_TIMERS && !armed; i++)
        if (timers[i] && timers[i]->proc == p) armed = is_armed(timers[i]);
    pthread_mutex_unlock(&timers_lock);
    return armed;
}

// Return with the timer locked so removal cannot free it while the caller uses it.
static struct pinguin_timer *lock_timer(struct pinguin_proc *p, int id) {
    if (id < 0 || id >= MAX_TIMERS) return NULL;
    pthread_mutex_lock(&timers_lock);
    struct pinguin_timer *t = timers[id] && timers[id]->proc == p ? timers[id] : NULL;
    if (t) pthread_mutex_lock(&t->lock);
    pthread_mutex_unlock(&timers_lock);
    return t;
}

static struct pinguin_timer *lock_real_timer(struct pinguin_proc *p, bool create) {
    pthread_mutex_lock(&timers_lock);
    if (!p->real_timer && create) p->real_timer = new_timer(p, PINGUIN_SIGALRM, 0, false);
    struct pinguin_timer *t = p->real_timer;
    if (t) pthread_mutex_lock(&t->lock);
    pthread_mutex_unlock(&timers_lock);
    return t;
}

struct linux_sigevent { uint64_t value; int32_t signo, notify; int32_t tid; int32_t pad[11]; };
struct linux_itimerspec { struct pinguin_linux_timespec interval, value; };

static bool valid(struct pinguin_linux_timespec t) {
    return t.tv_sec >= 0 && t.tv_nsec >= 0 && t.tv_nsec < ns_per_second;
}

static int64_t to_ns(struct pinguin_linux_timespec t) {
    if (t.tv_sec > (INT64_MAX - t.tv_nsec) / ns_per_second) return INT64_MAX;
    return t.tv_sec * ns_per_second + t.tv_nsec;
}

static void arm_locked(struct pinguin_timer *t, const struct linux_itimerspec *v, bool absolute, struct linux_itimerspec *old) {
    if (old) {
        int64_t left = t->next_ns ? t->next_ns - now_ns(t->realtime) : 0;
        if (left < 0) left = 0;
        old->value = (struct pinguin_linux_timespec){left / ns_per_second, left % ns_per_second};
        old->interval = (struct pinguin_linux_timespec){t->interval_ns / ns_per_second, t->interval_ns % ns_per_second};
    }
    if (v) {
        int64_t value = to_ns(v->value);
        t->interval_ns = to_ns(v->interval);
        t->next_ns = value ? (absolute ? value : add_ns(now_ns(t->realtime), value)) : 0;
        pthread_cond_signal(&t->changed);
    }
}

SYS(timer_create) {
    UNUSED_ARGS;
    const struct linux_sigevent *ev = G(a1);
    int signo = ev ? ev->signo : PINGUIN_SIGALRM, tid = ev && ev->notify == 4 ? ev->tid : 0;
    if (ev && ev->notify == 1) signo = 0;  // SIGEV_NONE
    else if (signo <= 0 || signo > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    if (!a2) return -PINGUIN_EFAULT;
    pthread_mutex_lock(&timers_lock);
    int id = 0;
    while (id < MAX_TIMERS && timers[id]) id++;
    bool created = id < MAX_TIMERS && (timers[id] = new_timer(PROC(ctx), signo, tid, a0 == 0));
    pthread_mutex_unlock(&timers_lock);
    if (!created) return -PINGUIN_EAGAIN;
    *(int32_t *)G(a2) = id;
    return 0;
}

SYS(timer_settime) {
    UNUSED_ARGS;
    if (!a2) return -PINGUIN_EFAULT;
    struct linux_itimerspec spec = *(const struct linux_itimerspec *)G(a2), old;
    if ((a1 & ~1ull) || !valid(spec.value) || !valid(spec.interval)) return -PINGUIN_EINVAL;
    struct pinguin_timer *t = lock_timer(PROC(ctx), (int)a0);
    if (!t) return -PINGUIN_EINVAL;
    arm_locked(t, &spec, a1 & 1, a3 ? &old : NULL);
    pthread_mutex_unlock(&t->lock);
    if (a3) *(struct linux_itimerspec *)G(a3) = old;
    return 0;
}

SYS(timer_gettime) {
    UNUSED_ARGS;
    if (!a1) return -PINGUIN_EFAULT;
    struct pinguin_timer *t = lock_timer(PROC(ctx), (int)a0);
    if (!t) return -PINGUIN_EINVAL;
    struct linux_itimerspec spec;
    arm_locked(t, NULL, false, &spec);
    pthread_mutex_unlock(&t->lock);
    *(struct linux_itimerspec *)G(a1) = spec;
    return 0;
}

SYS(timer_getoverrun) {
    UNUSED_ARGS;
    struct pinguin_timer *t = lock_timer(PROC(ctx), (int)a0);
    if (!t) return -PINGUIN_EINVAL;
    pthread_mutex_unlock(&t->lock);
    return 0;
}

SYS(timer_delete) {
    UNUSED_ARGS;
    int id = (int)a0;
    if (id < 0 || id >= MAX_TIMERS) return -PINGUIN_EINVAL;
    pthread_mutex_lock(&timers_lock);
    struct pinguin_timer *t = timers[id];
    if (t && t->proc == PROC(ctx)) timers[id] = NULL;
    else t = NULL;
    pthread_mutex_unlock(&timers_lock);
    if (!t) return -PINGUIN_EINVAL;
    stop_timer(t);
    join_timer(t);
    return 0;
}

struct linux_itimerval { int64_t interval_sec, interval_usec, value_sec, value_usec; };

SYS(setitimer) {
    UNUSED_ARGS;
    if (a0 != 0) return -PINGUIN_EINVAL;  // ITIMER_REAL only
    struct linux_itimerval *old = G(a2);
    struct linux_itimerspec spec = {0}, previous = {0};
    if (a1) {
        struct linux_itimerval v = *(const struct linux_itimerval *)G(a1);
        if (v.interval_sec < 0 || v.interval_usec < 0 || v.interval_usec >= 1000000 ||
            v.value_sec < 0 || v.value_usec < 0 || v.value_usec >= 1000000) return -PINGUIN_EINVAL;
        spec = (struct linux_itimerspec){{v.interval_sec, v.interval_usec * 1000}, {v.value_sec, v.value_usec * 1000}};
    }
    bool armed = spec.value.tv_sec || spec.value.tv_nsec;
    struct pinguin_timer *t = lock_real_timer(PROC(ctx), armed);
    if (t) {
        arm_locked(t, &spec, false, old ? &previous : NULL);
        pthread_mutex_unlock(&t->lock);
    } else if (armed) return -PINGUIN_EAGAIN;
    if (old) *old = (struct linux_itimerval){previous.interval.tv_sec, previous.interval.tv_nsec / 1000,
                                             previous.value.tv_sec, previous.value.tv_nsec / 1000};
    return 0;
}

SYS(getitimer) {
    UNUSED_ARGS;
    if (a0 != 0) return -PINGUIN_EINVAL;
    if (!a1) return -PINGUIN_EFAULT;
    struct linux_itimerspec now = {0};
    struct pinguin_timer *t = lock_real_timer(PROC(ctx), false);
    if (t) {
        arm_locked(t, NULL, false, &now);
        pthread_mutex_unlock(&t->lock);
    }
    *(struct linux_itimerval *)G(a1) = (struct linux_itimerval){now.interval.tv_sec, now.interval.tv_nsec / 1000,
                                                              now.value.tv_sec, now.value.tv_nsec / 1000};
    return 0;
}

void pinguin_sys_init_timer(void) {
    REG(107, timer_create); REG(110, timer_settime); REG(108, timer_gettime); REG(109, timer_getoverrun);
    REG(111, timer_delete); REG(103, setitimer); REG(102, getitimer);
}
