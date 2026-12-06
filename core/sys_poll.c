#define _GNU_SOURCE
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "pipe.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))
#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

int pinguin_poll_file(struct pinguin_proc *p, int fd, short events, bool *bad);
bool pinguin_fd_guest_only(struct pinguin_proc *p, int fd);
long pinguin_wait_readable(struct pinguin_file *f);
int pinguin_fd_host_pollable(struct pinguin_proc *p, int fd);
void pinguin_poll_pause(struct pollfd *host, int count, bool *woke);

// ---- eventfd: a counter in the layer. The file's host fd is the read end of a notifier pair that holds one byte
// while the counter is nonzero, so poll, epoll and blocking waits treat it like any host fd. ----

struct pinguin_eventfd { atomic_int refs; pthread_mutex_t lock; uint64_t counter; bool semaphore; int notify; };

void pinguin_eventfd_unref(void *object) {
    struct pinguin_eventfd *e = object;
    if (!e || atomic_fetch_sub(&e->refs, 1) != 1) return;
    close(e->notify);
    pthread_mutex_destroy(&e->lock);
    free(e);
}

bool pinguin_eventfd_is(const struct pinguin_file *f) { return f->object_free == pinguin_eventfd_unref; }

void *pinguin_eventfd_ref(const struct pinguin_file *f) {
    if (!f || !pinguin_eventfd_is(f) || !f->object) return NULL;
    struct pinguin_eventfd *e = f->object;
    atomic_fetch_add(&e->refs, 1);
    return e;
}

void pinguin_eventfd_attach(struct pinguin_file *f, void *ev) {
    if (!f || !ev) return;
    f->host_mode = S_IFSOCK;
    f->object = ev;
    f->object_free = pinguin_eventfd_unref;
}

long pinguin_eventfd_read(struct pinguin_file *f, void *buf, size_t len) {
    if (len < 8) return -PINGUIN_EINVAL;
    struct pinguin_eventfd *e = f->object;
    for (;;) {
        pthread_mutex_lock(&e->lock);
        if (e->counter) {
            uint64_t value = e->semaphore ? 1 : e->counter;
            e->counter -= value;
            if (!e->counter) {
                char byte;
                recv(f->host_fd, &byte, 1, MSG_DONTWAIT);
            }
            pthread_mutex_unlock(&e->lock);
            memcpy(buf, &value, 8);
            return 8;
        }
        pthread_mutex_unlock(&e->lock);
        if (f->status_flags & PINGUIN_O_NONBLOCK) return -PINGUIN_EAGAIN;
        long w = pinguin_wait_readable(f);
        if (w) return w;
    }
}

long pinguin_eventfd_write(struct pinguin_file *f, const void *buf, size_t len) {
    if (len < 8) return -PINGUIN_EINVAL;
    uint64_t value;
    memcpy(&value, buf, 8);
    if (value == UINT64_MAX) return -PINGUIN_EINVAL;
    struct pinguin_eventfd *e = f->object;
    pthread_mutex_lock(&e->lock);
    long r = 8;
    if (e->counter > UINT64_MAX - 1 - value) r = -PINGUIN_EAGAIN;
    else if (value) {
        if (!e->counter) send(e->notify, "e", 1, MSG_DONTWAIT);
        e->counter += value;
    }
    pthread_mutex_unlock(&e->lock);
    return r;
}

SYS(eventfd2) {
    UNUSED_ARGS;
    int pair[2];
    struct pinguin_eventfd *e = calloc(1, sizeof(*e));
    if (!e) return -PINGUIN_ENOMEM;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { free(e); return HOSTERR(); }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL) | O_NONBLOCK);
    fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
    atomic_init(&e->refs, 1);
    pthread_mutex_init(&e->lock, NULL);
    e->counter = (uint32_t)a0;
    e->semaphore = a1 & 1;  // EFD_SEMAPHORE
    e->notify = pair[1];
    if (e->counter) send(e->notify, "e", 1, MSG_DONTWAIT);
    bool nonblock = a1 & PINGUIN_O_NONBLOCK;
    struct pinguin_file *f = pinguin_file_host(pair[0], 2 | (nonblock ? PINGUIN_O_NONBLOCK : 0), NULL);
    if (!f) { close(pair[0]); pinguin_eventfd_unref(e); return -PINGUIN_ENOMEM; }
    f->host_mode = S_IFSOCK;
    f->object = e;
    f->object_free = pinguin_eventfd_unref;
    return pinguin_fd_install(PROC(ctx), f, 0, a1 & PINGUIN_O_CLOEXEC);
}

// inotify: an fd that never reports a change, so programs that watch files keep working without notifications.
SYS(inotify_init1) {
    UNUSED_ARGS;
    return sys_eventfd2(ctx, 0, a0 & (PINGUIN_O_NONBLOCK | PINGUIN_O_CLOEXEC), 0, 0, 0, 0);
}

static int next_watch = 1;

SYS(inotify_add_watch) {
    UNUSED_ARGS;
    return __atomic_fetch_add(&next_watch, 1, __ATOMIC_RELAXED);
}

SYS(inotify_rm_watch) {
    UNUSED_ARGS;
    return 0;
}

// ---- epoll: an interest list polled in slices, so it works for in-layer pipes and host fds alike ----

// Linux drops a registration when its file is closed; here the entry remembers which open file it was made for
// (serial), and entries whose fd no longer holds that file are dropped. Steam closes sockets and adds new ones that
// get the same fd number: keeping the old entry made EPOLL_CTL_ADD fail with EEXIST.
struct epoll_interest { int fd; uint32_t events; uint64_t data; uint64_t serial; };
struct pinguin_epoll { pthread_mutex_t lock; struct epoll_interest *items; size_t n, cap; };
struct linux_epoll_event { uint32_t events; uint32_t pad; uint64_t data; };
_Static_assert(sizeof(struct linux_epoll_event) == 16, "AArch64 struct epoll_event is not packed");

static uint64_t fd_serial(struct pinguin_proc *p, int fd) {
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return 0;
    uint64_t s = f->serial;
    pinguin_file_unref(f);
    return s;
}

// Caller holds e->lock.
static void drop_closed(struct pinguin_proc *p, struct pinguin_epoll *e) {
    for (size_t i = 0; i < e->n;)
        if (fd_serial(p, e->items[i].fd) != e->items[i].serial) e->items[i] = e->items[--e->n];
        else i++;
}

static void epoll_free(void *object) {
    struct pinguin_epoll *e = object;
    pthread_mutex_destroy(&e->lock);
    free(e->items);
    free(e);
}

SYS(epoll_create1) {
    UNUSED_ARGS;
    struct pinguin_epoll *e = calloc(1, sizeof(*e));
    struct pinguin_file *f = pinguin_file_host(-1, PINGUIN_O_ACCMODE & 2, NULL);
    if (!e || !f) { free(e); if (f) pinguin_file_unref(f); return -PINGUIN_ENOMEM; }
    pthread_mutex_init(&e->lock, NULL);
    f->kind = PINGUIN_FILE_OBJECT;
    f->object = e;
    f->object_free = epoll_free;
    return pinguin_fd_install(PROC(ctx), f, 0, a0 & PINGUIN_O_CLOEXEC);
}

SYS(epoll_ctl) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    if (f->kind != PINGUIN_FILE_OBJECT || f->object_free != epoll_free) { pinguin_file_unref(f); return -PINGUIN_EINVAL; }
    struct pinguin_epoll *e = f->object;
    const struct linux_epoll_event *ev = G(a3);
    long r = 0;
    uint64_t serial = fd_serial(PROC(ctx), (int)a2);
    if (!serial) { pinguin_file_unref(f); return -PINGUIN_EBADF; }
    pthread_mutex_lock(&e->lock);
    drop_closed(PROC(ctx), e);
    size_t at = e->n;
    for (size_t i = 0; i < e->n; i++) if (e->items[i].fd == (int)a2) at = i;
    switch (a1) {
    case 1:  // EPOLL_CTL_ADD
        if (at != e->n) { r = -PINGUIN_EEXIST; break; }
        if (e->n == e->cap) {
            size_t cap = e->cap ? e->cap * 2 : 16;
            void *grown = realloc(e->items, cap * sizeof(*e->items));
            if (!grown) { r = -PINGUIN_ENOMEM; break; }
            e->items = grown;
            e->cap = cap;
        }
        e->items[e->n++] = (struct epoll_interest){(int)a2, ev->events, ev->data, serial};
        break;
    case 2:  // EPOLL_CTL_DEL
        if (at == e->n) { r = -PINGUIN_ENOENT; break; }
        e->items[at] = e->items[--e->n];
        break;
    case 3:  // EPOLL_CTL_MOD
        if (at == e->n) { r = -PINGUIN_ENOENT; break; }
        e->items[at].events = ev->events;
        e->items[at].data = ev->data;
        break;
    default:
        r = -PINGUIN_EINVAL;
    }
    pthread_mutex_unlock(&e->lock);
    pinguin_file_unref(f);
    return r;
}

static long epoll_wait_until(pinguin_ctx *ctx, int epfd, struct linux_epoll_event *out, int max, int64_t timeout_ms) {
    struct pinguin_proc *p = PROC(ctx);
    struct pinguin_file *f = pinguin_fd_get(p, epfd);
    if (!f) return -PINGUIN_EBADF;
    if (f->kind != PINGUIN_FILE_OBJECT || f->object_free != epoll_free) { pinguin_file_unref(f); return -PINGUIN_EINVAL; }
    struct pinguin_epoll *e = f->object;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long result;
    bool guest_only = true;
    pthread_mutex_lock(&e->lock);
    drop_closed(p, e);
    for (size_t i = 0; i < e->n; i++) if (!pinguin_fd_guest_only(p, e->items[i].fd)) guest_only = false;
    // The interest list is read once per call for the host pause below; changes from other threads are seen on
    // the next 2 ms pass, as before.
    struct pollfd host[64];
    int nhost = 0;
    for (size_t i = 0; i < e->n && nhost < 64; i++) {
        int h = pinguin_fd_host_pollable(p, e->items[i].fd);
        if (h >= 0) host[nhost++] = (struct pollfd){h, (short)(e->items[i].events & (POLLIN | POLLOUT | POLLPRI)), 0};
    }
    pthread_mutex_unlock(&e->lock);
    bool woke = false;
    for (;;) {
        int n = 0;
        pthread_mutex_lock(&e->lock);
        for (size_t i = 0; i < e->n && n < max; i++) {
            bool bad;
            short want = (short)(e->items[i].events & (POLLIN | POLLOUT | POLLPRI));
            int got = pinguin_poll_file(p, e->items[i].fd, want, &bad);
            got &= (int)(e->items[i].events | 0x8 | 0x10);
            if (!got) continue;
            out[n].events = (uint32_t)got;
            out[n].data = e->items[i].data;
            n++;
            if (e->items[i].events & (1u << 30)) e->items[i].events = 0;  // EPOLLONESHOT
        }
        pthread_mutex_unlock(&e->lock);
        if (n) { result = n; break; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t waited = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (timeout_ms >= 0 && waited >= timeout_ms) { result = 0; break; }
        int r = timeout_ms < 0 && guest_only && pinguin_wait_interrupted ? pinguin_wait_interrupted() : pinguin_signal_interrupt_check();
        if (r) { result = r; break; }
        pinguin_poll_pause(host, nhost, &woke);
    }
    pinguin_file_unref(f);
    return result;
}

SYS(epoll_pwait) {
    UNUSED_ARGS;
    return epoll_wait_until(ctx, (int)a0, G(a1), (int)a2, (int64_t)(int32_t)a3);
}

SYS(epoll_pwait2) {
    UNUSED_ARGS;
    const struct pinguin_linux_timespec *t = G(a3);
    return epoll_wait_until(ctx, (int)a0, G(a1), (int)a2, t ? t->tv_sec * 1000 + t->tv_nsec / 1000000 : -1);
}

// ---- descriptor ranges ----






SYS(close_range) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    unsigned last = a1 >= PINGUIN_MAX_FDS ? PINGUIN_MAX_FDS - 1 : (unsigned)a1;
    for (unsigned fd = (unsigned)a0; fd <= last; fd++) {
        if (a2 & 4) {  // CLOSE_RANGE_CLOEXEC
            pthread_mutex_lock(&p->fds->lock);
            if (p->fds->files[fd]) p->fds->cloexec[fd] = 1;
            pthread_mutex_unlock(&p->fds->lock);
        } else {
            pinguin_fd_close(p, (int)fd);
        }
    }
    return 0;
}

void pinguin_sys_init_poll(void) {
    REG(26, inotify_init1); REG(27, inotify_add_watch); REG(28, inotify_rm_watch);
    REG(19, eventfd2); REG(20, epoll_create1); REG(21, epoll_ctl); REG(22, epoll_pwait); REG(441, epoll_pwait2);
    REG(436, close_range);
}
