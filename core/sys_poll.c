#define _GNU_SOURCE
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "pipe.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))
#define HOSTERR() (-md_host_errno_to_linux(errno))

int md_poll_file(struct md_proc *p, int fd, short events, bool *bad);
long md_wait_readable(struct md_file *f);

// ---- epoll: an interest list polled in slices, so it works for in-layer pipes and host fds alike ----

struct epoll_interest { int fd; uint32_t events; uint64_t data; };
struct md_epoll { pthread_mutex_t lock; struct epoll_interest *items; size_t n, cap; };
struct linux_epoll_event { uint32_t events; uint32_t pad; uint64_t data; };
_Static_assert(sizeof(struct linux_epoll_event) == 16, "AArch64 struct epoll_event is not packed");

static void epoll_free(void *object) {
    struct md_epoll *e = object;
    pthread_mutex_destroy(&e->lock);
    free(e->items);
    free(e);
}

SYS(epoll_create1) {
    UNUSED_ARGS;
    struct md_epoll *e = calloc(1, sizeof(*e));
    struct md_file *f = md_file_host(-1, MD_O_ACCMODE & 2, NULL);
    if (!e || !f) { free(e); if (f) md_file_unref(f); return -MD_ENOMEM; }
    pthread_mutex_init(&e->lock, NULL);
    f->kind = MD_FILE_OBJECT;
    f->object = e;
    f->object_free = epoll_free;
    return md_fd_install(PROC(ctx), f, 0, a0 & MD_O_CLOEXEC);
}

SYS(epoll_ctl) {
    UNUSED_ARGS;
    struct md_file *f = md_fd_get(PROC(ctx), (int)a0);
    if (!f) return -MD_EBADF;
    if (f->kind != MD_FILE_OBJECT || f->object_free != epoll_free) { md_file_unref(f); return -MD_EINVAL; }
    struct md_epoll *e = f->object;
    const struct linux_epoll_event *ev = G(a3);
    long r = 0;
    pthread_mutex_lock(&e->lock);
    size_t at = e->n;
    for (size_t i = 0; i < e->n; i++) if (e->items[i].fd == (int)a2) at = i;
    switch (a1) {
    case 1:  // EPOLL_CTL_ADD
        if (at != e->n) { r = -MD_EEXIST; break; }
        if (e->n == e->cap) {
            size_t cap = e->cap ? e->cap * 2 : 16;
            void *grown = realloc(e->items, cap * sizeof(*e->items));
            if (!grown) { r = -MD_ENOMEM; break; }
            e->items = grown;
            e->cap = cap;
        }
        e->items[e->n++] = (struct epoll_interest){(int)a2, ev->events, ev->data};
        break;
    case 2:  // EPOLL_CTL_DEL
        if (at == e->n) { r = -MD_ENOENT; break; }
        e->items[at] = e->items[--e->n];
        break;
    case 3:  // EPOLL_CTL_MOD
        if (at == e->n) { r = -MD_ENOENT; break; }
        e->items[at].events = ev->events;
        e->items[at].data = ev->data;
        break;
    default:
        r = -MD_EINVAL;
    }
    pthread_mutex_unlock(&e->lock);
    md_file_unref(f);
    return r;
}

static long epoll_wait_until(md_ctx *ctx, int epfd, struct linux_epoll_event *out, int max, int64_t timeout_ms) {
    struct md_proc *p = PROC(ctx);
    struct md_file *f = md_fd_get(p, epfd);
    if (!f) return -MD_EBADF;
    if (f->kind != MD_FILE_OBJECT || f->object_free != epoll_free) { md_file_unref(f); return -MD_EINVAL; }
    struct md_epoll *e = f->object;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    long result;
    for (;;) {
        int n = 0;
        pthread_mutex_lock(&e->lock);
        for (size_t i = 0; i < e->n && n < max; i++) {
            bool bad;
            short want = (short)(e->items[i].events & (POLLIN | POLLOUT | POLLPRI));
            int got = md_poll_file(p, e->items[i].fd, want, &bad);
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
        int r = timeout_ms < 0 && md_wait_interrupted ? md_wait_interrupted() : md_signal_interrupt_check();
        if (r) { result = r; break; }
        struct timespec pause = {0, 2 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    md_file_unref(f);
    return result;
}

SYS(epoll_pwait) {
    UNUSED_ARGS;
    return epoll_wait_until(ctx, (int)a0, G(a1), (int)a2, (int64_t)(int32_t)a3);
}

SYS(epoll_pwait2) {
    UNUSED_ARGS;
    const struct md_linux_timespec *t = G(a3);
    return epoll_wait_until(ctx, (int)a0, G(a1), (int)a2, t ? t->tv_sec * 1000 + t->tv_nsec / 1000000 : -1);
}

// ---- local sockets and descriptor ranges ----

SYS(socketpair) {
    UNUSED_ARGS;
    if (a0 != 1) return -MD_EOPNOTSUPP;  // AF_UNIX only for now
    int type = (int)a1 & 0xf;
    int fds[2];
    if (socketpair(AF_UNIX, type, 0, fds)) return HOSTERR();
    bool cloexec = a1 & 0x80000, nonblock = a1 & 0x800;
    int out[2];
    for (int i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int yes = 1;
        setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
        struct md_file *f = md_file_host(fds[i], 2 | (nonblock ? MD_O_NONBLOCK : 0), NULL);
        if (!f) { close(fds[i]); return -MD_ENOMEM; }
        if (nonblock) fcntl(fds[i], F_SETFL, O_NONBLOCK);
        out[i] = md_fd_install(PROC(ctx), f, 0, cloexec);
        if (out[i] < 0) return out[i];
    }
    int *dst = G(a3);
    dst[0] = out[0];
    dst[1] = out[1];
    return 0;
}

SYS(shutdown) {
    UNUSED_ARGS;
    struct md_file *f = md_fd_get(PROC(ctx), (int)a0);
    if (!f) return -MD_EBADF;
    long r = f->kind == MD_FILE_HOST ? (shutdown(f->host_fd, (int)a1) ? HOSTERR() : 0) : -MD_ENOTSOCK;
    md_file_unref(f);
    return r;
}

static int host_msg_flags(uint64_t l) {
    int h = 0;
    if (l & 0x2) h |= MSG_PEEK;
    if (l & 0x40) h |= MSG_DONTWAIT;
    if (l & 0x100) h |= MSG_WAITALL;
    return h;
}

SYS(recvfrom) {
    UNUSED_ARGS;
    struct md_file *f = md_fd_get(PROC(ctx), (int)a0);
    if (!f) return -MD_EBADF;
    long r;
    if (f->kind != MD_FILE_HOST) r = -MD_ENOTSOCK;
    else {
        r = md_wait_readable(f);
        if (!r) { r = recvfrom(f->host_fd, G(a1), (size_t)a2, host_msg_flags(a3), NULL, NULL); if (r < 0) r = HOSTERR(); }
        if (r >= 0 && a5) *(uint32_t *)G(a5) = 0;
    }
    md_file_unref(f);
    return r;
}

SYS(sendto) {
    UNUSED_ARGS;
    struct md_file *f = md_fd_get(PROC(ctx), (int)a0);
    if (!f) return -MD_EBADF;
    long r = f->kind != MD_FILE_HOST ? -MD_ENOTSOCK : send(f->host_fd, G(a1), (size_t)a2, host_msg_flags(a3));
    if (r < 0 && f->kind == MD_FILE_HOST) r = errno == EPIPE ? (md_signal_raise_thread(ctx, 13), -MD_EPIPE) : HOSTERR();
    md_file_unref(f);
    return r;
}

SYS(close_range) {
    UNUSED_ARGS;
    struct md_proc *p = PROC(ctx);
    unsigned last = a1 >= MD_MAX_FDS ? MD_MAX_FDS - 1 : (unsigned)a1;
    for (unsigned fd = (unsigned)a0; fd <= last; fd++) {
        if (a2 & 4) {  // CLOSE_RANGE_CLOEXEC
            pthread_mutex_lock(&p->fds->lock);
            if (p->fds->files[fd]) p->fds->cloexec[fd] = 1;
            pthread_mutex_unlock(&p->fds->lock);
        } else {
            md_fd_close(p, (int)fd);
        }
    }
    return 0;
}

void md_sys_init_poll(void) {
    REG(20, epoll_create1); REG(21, epoll_ctl); REG(22, epoll_pwait); REG(441, epoll_pwait2);
    REG(199, socketpair); REG(210, shutdown); REG(436, close_range); REG(207, recvfrom); REG(206, sendto);
}
