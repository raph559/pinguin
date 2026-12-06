// timerfd: the expiry and interval live in the layer. One host thread puts a byte on the file's notifier pair when a
// timer expires, so poll, epoll and blocking reads treat it like any host fd; read counts the expirations.
#define _GNU_SOURCE
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))
#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

long pinguin_wait_readable(struct pinguin_file *f);

struct pinguin_timerfd {
    struct pinguin_timerfd *next;
    bool realtime;
    int64_t next_ns, interval_ns;  // absolute expiry on the timer's clock, 0 when disarmed
    bool signaled;                 // the notifier holds a byte
    int notify;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct pinguin_timerfd *armed_list;
static pthread_once_t thread_once = PTHREAD_ONCE_INIT;

static int64_t now_ns(bool realtime) {
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void *timer_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        int64_t wait_ns = 1000000000;
        for (struct pinguin_timerfd *t = armed_list; t; t = t->next) {
            if (!t->next_ns || t->signaled) continue;
            int64_t left = t->next_ns - now_ns(t->realtime);
            if (left <= 0) {
                send(t->notify, "t", 1, MSG_DONTWAIT);
                t->signaled = true;
            } else if (left < wait_ns) {
                wait_ns = left;
            }
        }
        int64_t until = now_ns(true) + wait_ns;
        struct timespec ts = {until / 1000000000, until % 1000000000};
        pthread_cond_timedwait(&changed, &lock, &ts);
    }
    return NULL;
}

static void start_thread(void) {
    pthread_t thread;
    pthread_create(&thread, NULL, timer_thread, NULL);
    pthread_detach(thread);
}

static void timerfd_free(void *object) {
    struct pinguin_timerfd *t = object;
    pthread_mutex_lock(&lock);
    for (struct pinguin_timerfd **link = &armed_list; *link; link = &(*link)->next)
        if (*link == t) { *link = t->next; break; }
    pthread_mutex_unlock(&lock);
    close(t->notify);
    free(t);
}

bool pinguin_timerfd_is(const struct pinguin_file *f) { return f->object_free == timerfd_free; }

static void drain_locked(struct pinguin_file *f, struct pinguin_timerfd *t) {
    if (!t->signaled) return;
    char byte;
    recv(f->host_fd, &byte, 1, MSG_DONTWAIT);
    t->signaled = false;
}

long pinguin_timerfd_read(struct pinguin_file *f, void *buf, size_t len) {
    if (len < 8) return -PINGUIN_EINVAL;
    struct pinguin_timerfd *t = f->object;
    for (;;) {
        pthread_mutex_lock(&lock);
        int64_t now = now_ns(t->realtime);
        if (t->next_ns && now >= t->next_ns) {
            uint64_t count = 1 + (t->interval_ns ? (uint64_t)((now - t->next_ns) / t->interval_ns) : 0);
            t->next_ns = t->interval_ns ? t->next_ns + (int64_t)count * t->interval_ns : 0;
            drain_locked(f, t);
            pthread_cond_signal(&changed);
            pthread_mutex_unlock(&lock);
            memcpy(buf, &count, 8);
            return 8;
        }
        pthread_mutex_unlock(&lock);
        if (f->status_flags & PINGUIN_O_NONBLOCK) return -PINGUIN_EAGAIN;
        long w = pinguin_wait_readable(f);
        if (w) return w;
    }
}

SYS(timerfd_create) {
    UNUSED_ARGS;
    if (a0 != 0 && a0 != 1 && a0 != 7) return -PINGUIN_EINVAL;  // realtime, monotonic, boottime
    pthread_once(&thread_once, start_thread);
    int pair[2];
    struct pinguin_timerfd *t = calloc(1, sizeof(*t));
    if (!t) return -PINGUIN_ENOMEM;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { free(t); return HOSTERR(); }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL) | O_NONBLOCK);
    fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
    t->realtime = a0 == 0;
    t->notify = pair[1];
    bool nonblock = a1 & PINGUIN_O_NONBLOCK;
    struct pinguin_file *f = pinguin_file_host(pair[0], 2 | (nonblock ? PINGUIN_O_NONBLOCK : 0), NULL);
    if (!f) { close(pair[0]); close(pair[1]); free(t); return -PINGUIN_ENOMEM; }
    f->host_mode = S_IFSOCK;
    f->object = t;
    f->object_free = timerfd_free;
    pthread_mutex_lock(&lock);
    t->next = armed_list;
    armed_list = t;
    pthread_mutex_unlock(&lock);
    return pinguin_fd_install(PROC(ctx), f, 0, a1 & PINGUIN_O_CLOEXEC);
}

struct linux_itimerspec { int64_t interval_sec, interval_nsec, value_sec, value_nsec; };

static void current_locked(struct pinguin_timerfd *t, struct linux_itimerspec *out) {
    int64_t left = t->next_ns ? t->next_ns - now_ns(t->realtime) : 0;
    if (t->next_ns && left < 1) left = 1;
    out->interval_sec = t->interval_ns / 1000000000;
    out->interval_nsec = t->interval_ns % 1000000000;
    out->value_sec = left / 1000000000;
    out->value_nsec = left % 1000000000;
}

static struct pinguin_file *timerfd_get(pinguin_ctx *ctx, uint64_t fd, long *err) {
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)fd);
    *err = !f ? -PINGUIN_EBADF : !pinguin_timerfd_is(f) ? -PINGUIN_EINVAL : 0;
    if (*err && f) { pinguin_file_unref(f); f = NULL; }
    return f;
}

SYS(timerfd_settime) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = timerfd_get(ctx, a0, &r);
    if (!f) return r;
    struct pinguin_timerfd *t = f->object;
    const struct linux_itimerspec *spec = G(a2);
    pthread_mutex_lock(&lock);
    if (a3) current_locked(t, G(a3));
    int64_t value = spec->value_sec * 1000000000 + spec->value_nsec;
    t->interval_ns = spec->interval_sec * 1000000000 + spec->interval_nsec;
    t->next_ns = !value ? 0 : (a1 & 1) ? value : now_ns(t->realtime) + value;  // TFD_TIMER_ABSTIME
    if (t->next_ns <= 0 && value) t->next_ns = 1;
    drain_locked(f, t);
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    pinguin_file_unref(f);
    return 0;
}

SYS(timerfd_gettime) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = timerfd_get(ctx, a0, &r);
    if (!f) return r;
    pthread_mutex_lock(&lock);
    current_locked(f->object, G(a1));
    pthread_mutex_unlock(&lock);
    pinguin_file_unref(f);
    return 0;
}

SYS(name_to_handle_at) {
    UNUSED_ARGS;
    return -PINGUIN_EOPNOTSUPP;
}

void pinguin_sys_init_timerfd(void) {
    REG(85, timerfd_create); REG(86, timerfd_settime); REG(87, timerfd_gettime); REG(264, name_to_handle_at);
}
