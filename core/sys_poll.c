#define _GNU_SOURCE
#include "ipc_trace.h"
#include "family.h"
#include "host.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "pipe.h"
#include "procs.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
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
void pinguin_poll_pause(struct pollfd *host, int count, bool *woke, int ms);
int pinguin_poll_slice_ms(pinguin_ctx *ctx, bool host_only, int64_t deadline_ns);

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
    atomic_fetch_add(&((struct pinguin_eventfd *)ev)->refs, 1);  // the message keeps its own reference until consumed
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
        atomic_fetch_add_explicit(&f->read_gen, 1, memory_order_release);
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
struct epoll_interest {
    int fd;
    uint32_t events;
    uint64_t data;
    uint64_t serial;
    uint32_t et_reported;
    uint64_t et_read_gen, et_write_gen, et_pipe_seq;
};
struct pinguin_epoll { pthread_mutex_t lock; struct epoll_interest *items; size_t n, cap; };
struct linux_epoll_event { uint32_t events; uint32_t pad; uint64_t data; };
_Static_assert(sizeof(struct linux_epoll_event) == 16, "AArch64 struct epoll_event is not packed");

static bool epoll_file_pollable(struct pinguin_file *f) {
    if (f->kind == PINGUIN_FILE_PROC) return false;
    if (f->kind != PINGUIN_FILE_HOST || f->object) return true;
    int mode = f->host_mode;
    if (!mode && f->host_fd >= 0) {
        struct stat st;
        if (!fstat(f->host_fd, &st)) mode = f->host_mode = st.st_mode & S_IFMT;
    }
    return !S_ISREG(mode) && !S_ISDIR(mode);
}

static uint64_t file_pipe_seq(struct pinguin_file *f) {
    return (f->kind == PINGUIN_FILE_PIPE_READ || f->kind == PINGUIN_FILE_PIPE_WRITE)
               ? pinguin_pipe_seq(f->pipe, f->kind == PINGUIN_FILE_PIPE_WRITE)
               : 0;
}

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
    struct pinguin_file *tf = pinguin_fd_get(PROC(ctx), (int)a2);
    if (!tf) { pinguin_file_unref(f); return -PINGUIN_EBADF; }
    if ((int)a2 == (int)a0) { pinguin_file_unref(tf); pinguin_file_unref(f); return -PINGUIN_EINVAL; }
    long r = 0;
    uint64_t serial = tf->serial;
    pthread_mutex_lock(&e->lock);
    drop_closed(PROC(ctx), e);
    size_t at = e->n;
    for (size_t i = 0; i < e->n; i++) if (e->items[i].fd == (int)a2) at = i;
    switch (a1) {
    case 1:  // EPOLL_CTL_ADD
        if (!epoll_file_pollable(tf)) { r = -PINGUIN_EPERM; break; }
        if (at != e->n) { r = -PINGUIN_EEXIST; break; }
        if (e->n == e->cap) {
            size_t cap = e->cap ? e->cap * 2 : 16;
            void *grown = realloc(e->items, cap * sizeof(*e->items));
            if (!grown) { r = -PINGUIN_ENOMEM; break; }
            e->items = grown;
            e->cap = cap;
        }
        e->items[e->n++] = (struct epoll_interest){
            .fd = (int)a2,
            .events = ev->events,
            .data = ev->data,
            .serial = serial,
            .et_reported = 0,
            .et_read_gen = atomic_load_explicit(&tf->read_gen, memory_order_acquire),
            .et_write_gen = atomic_load_explicit(&tf->write_gen, memory_order_acquire),
            .et_pipe_seq = file_pipe_seq(tf),
        };
        break;
    case 2:  // EPOLL_CTL_DEL
        if (at == e->n) { r = -PINGUIN_ENOENT; break; }
        e->items[at] = e->items[--e->n];
        break;
    case 3:  // EPOLL_CTL_MOD
        if (at == e->n) { r = -PINGUIN_ENOENT; break; }
        e->items[at].events = ev->events;
        e->items[at].data = ev->data;
        e->items[at].et_reported = 0;
        e->items[at].et_read_gen = atomic_load_explicit(&tf->read_gen, memory_order_acquire);
        e->items[at].et_write_gen = atomic_load_explicit(&tf->write_gen, memory_order_acquire);
        e->items[at].et_pipe_seq = file_pipe_seq(tf);
        break;
    default:
        r = -PINGUIN_EINVAL;
    }
    pthread_mutex_unlock(&e->lock);
    pinguin_file_unref(tf);
    pinguin_file_unref(f);
    return r;
}

static struct pinguin_fork_reader *epoll_readers(struct pinguin_proc *p, void *arg, bool parent_only) {
    struct pinguin_epoll *e = arg;
    struct pinguin_fork_reader *list = NULL;
    pthread_mutex_lock(&e->lock);
    drop_closed(p, e);
    for (size_t i = 0; i < e->n; i++) {
        if (!(e->items[i].events & POLLIN)) continue;
        struct pinguin_fork_reader *before = list;
        pinguin_fork_watch(p, e->items[i].fd, parent_only, &list);
        if (list != before) list->edge = (e->items[i].events & 0x80000000u) != 0;  // EPOLLET
    }
    pthread_mutex_unlock(&e->lock);
    return list;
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
    PINGUIN_FORK_WAIT(fork_wait, ctx, NULL);
    fork_wait.readers = epoll_readers;
    fork_wait.readers_arg = e;
    bool woke = false, tried = false;
    // Events gather in a copy of the layer's: the thread gives the guest's memory up while it waits.
    struct linux_epoll_event few[16], *guest_out = out;
    if (max > 0 && !(out = max <= 16 ? few : malloc((size_t)max * sizeof(*out)))) {
        pinguin_file_unref(f);
        return -PINGUIN_ENOMEM;
    }
    int64_t deadline = timeout_ms < 0 ? -1 : (int64_t)start.tv_sec * 1000000000 + start.tv_nsec + timeout_ms * 1000000;
    for (;;) {
        int n = 0;
        bool guest_only = true, host_only = true;
        struct pollfd host[64];
        int nhost = 0;
        pthread_mutex_lock(&e->lock);
        drop_closed(p, e);
        for (size_t i = 0; i < e->n && n < max; i++) {
            struct epoll_interest *it = &e->items[i];
            if (!it->events) continue;
            struct pinguin_file *tf = pinguin_fd_get(p, it->fd);
            if (!tf) continue;
            bool et = (it->events & 0x80000000u) != 0;  // EPOLLET
            if (et) {
                uint64_t rgen = atomic_load_explicit(&tf->read_gen, memory_order_acquire);
                uint64_t wgen = atomic_load_explicit(&tf->write_gen, memory_order_acquire);
                uint64_t pseq = file_pipe_seq(tf);
                if (rgen != it->et_read_gen) {
                    it->et_reported &= ~(uint32_t)(POLLIN | POLLPRI | 0x2000u);
                    it->et_read_gen = rgen;
                }
                if (wgen != it->et_write_gen) {
                    it->et_reported &= ~(uint32_t)POLLOUT;
                    it->et_write_gen = wgen;
                }
                if (pseq != it->et_pipe_seq) {
                    it->et_reported = 0;
                    it->et_pipe_seq = pseq;
                }
            }
            bool bad;
            short want = (short)(it->events & (POLLIN | POLLOUT | POLLPRI));
            int got = pinguin_poll_file(p, it->fd, want, &bad);
            got &= (int)(it->events | 0x8 | 0x10);
            if (et) {
                it->et_reported &= (uint32_t)got;
                if ((uint32_t)got & ~it->et_reported) it->et_reported = (uint32_t)got;
                else got = 0;
            }
            if (got) {
                out[n].events = (uint32_t)got;
                out[n].data = it->data;
                n++;
                if (it->events & (1u << 30)) it->events = 0;  // EPOLLONESHOT
            } else if (!n) {
                if (!(tf->kind == PINGUIN_FILE_PIPE_READ || tf->kind == PINGUIN_FILE_PIPE_WRITE || tf->fifo_end))
                    guest_only = false;
                if (!(nhost < 64 && tf->kind == PINGUIN_FILE_HOST && tf->host_fd >= 0)) host_only = false;
                if (nhost < 64 && tf->kind == PINGUIN_FILE_HOST && tf->host_fd >= 0) {
                    short hmask = want;
                    bool skip = false;
                    if (et) {
                        hmask &= ~(short)(it->et_reported & (POLLIN | POLLOUT | POLLPRI));
                        if (it->et_reported & (POLLERR | POLLHUP)) skip = true;
                    }
                    if (!skip) host[nhost++] = (struct pollfd){tf->host_fd, hmask, 0};
                }
            }
            pinguin_file_unref(tf);
        }
        pthread_mutex_unlock(&e->lock);
        if (n) { result = n; break; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t waited = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (timeout_ms >= 0 && waited >= timeout_ms) { result = 0; break; }
        int r = pinguin_poll_check(ctx, timeout_ms >= 0, guest_only, &tried, epoll_readers, e);
        if (r > 0) continue;
        if (r) { result = r; break; }
        pinguin_poll_pause(host, nhost, &woke, pinguin_poll_slice_ms(ctx, host_only && nhost, deadline));
    }
    pinguin_file_unref(f);
    pinguin_family_hold(ctx->thread);
    if (result > 0) memcpy(guest_out, out, (size_t)result * sizeof(*out));
    if (out != few && out != guest_out) free(out);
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

static size_t trace_watch(struct pinguin_fdtable *table, int fd, uint64_t serial, unsigned mask,
                          char *out, size_t cap) {
    if (fd < 0 || fd >= PINGUIN_MAX_FDS) return 0;
    struct pinguin_file *target = table->files[fd];
    char info[180];
    if (!target || serial != target->serial || !pinguin_ipc_describe(target, info, sizeof(info))) return 0;
    return (size_t)snprintf(out, cap, " watch %d mask %x %s;", fd, mask, info);
}

// Sample under the process reporter's locks. Never wait for an epoll or
// descriptor lock, take a file reference, consume data or rearm an edge.
bool pinguin_ipc_wait(struct pinguin_thread *t) {
    int nr = t->in_syscall - 1, fd = (int)t->orig_x0;
    bool epoll = nr == 22 || nr == 441;
    bool direct = nr == 73;
    if (!direct && !epoll && nr != 212 && nr != 207 && nr != 63 && nr != 65) return false;
    struct pinguin_proc *p = t->proc;
    struct pinguin_fdtable *table = p->fds;
    if ((!direct && (fd < 0 || fd >= PINGUIN_MAX_FDS)) || !table || pthread_mutex_trylock(&table->lock)) return false;
    struct pinguin_file *f = direct ? NULL : table->files[fd];
    char details[780] = {0};
    if (direct) {
        const struct pinguin_ppoll_trace *s = &t->ppoll_trace;
        if (s->began && s->began == t->syscall_began_ns) {
            fd = (int)s->total;
            size_t used = 0;
            for (unsigned i = 0; i < s->count && used + 220 < sizeof(details); i++)
                used += trace_watch(table, s->watches[i].fd, s->watches[i].serial, s->watches[i].events,
                                    details + used, sizeof(details) - used);
        }
    } else if (f && epoll && f->object_free == epoll_free) {
        struct pinguin_epoll *e = f->object;
        if (!pthread_mutex_trylock(&e->lock)) {
            size_t used = 0, i = 0;
            for (; i < e->n && i < 128 && used + 220 < sizeof(details); i++) {
                struct epoll_interest *it = &e->items[i];
                used += trace_watch(table, it->fd, it->serial, it->events, details + used, sizeof(details) - used);
            }
            if (i < e->n) snprintf(details + used, sizeof(details) - used, " %zu more interests", e->n - i);
            pthread_mutex_unlock(&e->lock);
        }
    } else if (f && !epoll) pinguin_ipc_describe(f, details, sizeof(details));
    pthread_mutex_unlock(&table->lock);
    if (!details[0]) return false;
    pinguin_log(p, "ipc wait: pid %d tid %d %s syscall %d %s %d %s", p->pid, t->tid,
                p->state == PINGUIN_PROC_FROZEN ? "frozen" : "running", nr, direct ? "nfds" : "fd", fd,
                details + (details[0] == ' '));
    return true;
}
