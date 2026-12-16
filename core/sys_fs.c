#define _GNU_SOURCE
#include "ipc_trace.h"
#include "family.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "pipe.h"
#include "procs.h"
#include "pinguin_signal.h"
#include "syscall.h"
#include "vfs.h"
#include "devices.h"
#include "sound.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

#define HOSTERR() (-pinguin_host_errno_to_linux(errno))
#define G(p) ((void *)(uintptr_t)(p))

static int resolve(pinguin_ctx *ctx, uint64_t dirfd, uint64_t path, int flags, char out[PINGUIN_PATH_MAX]) {
    return pinguin_vfs_resolve(PROC(ctx), (int)dirfd, (const char *)G(path), flags, out);
}

static int root_fd(pinguin_ctx *ctx) { return PROC(ctx)->root_fd; }

// ---- FIFOs: a blocking open waits for the other end, counted across guest processes ----

struct fifo_count { uint64_t dev, ino; int readers, writers; unsigned writer_opens; struct fifo_count *next; };
static struct fifo_count *fifos;
static pthread_mutex_t fifo_lock = PTHREAD_MUTEX_INITIALIZER;

static struct fifo_count *fifo_get_locked(uint64_t dev, uint64_t ino) {
    for (struct fifo_count *f = fifos; f; f = f->next)
        if (f->dev == dev && f->ino == ino) return f;
    struct fifo_count *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->dev = dev;
    f->ino = ino;
    f->next = fifos;
    fifos = f;
    return f;
}

void pinguin_fifo_release(uint64_t dev, uint64_t ino, int end) {
    pthread_mutex_lock(&fifo_lock);
    struct fifo_count *f = fifo_get_locked(dev, ino);
    if (f) { if (end == 1) f->readers--; else f->writers--; }
    pthread_mutex_unlock(&fifo_lock);
}

// Waits until the other end of the FIFO is open, then counts this end. A reader holds its host fd before it
// is counted, and a writer opens its host fd before it is counted, so a released peer always finds the host
// end it needs. A reader goes on once a writer has opened since it came, even one that has closed again: Linux wakes
// it at the writer's open, and `echo hi > fifo` on a fast machine opened, wrote and closed between two of the
// reader's looks, which then waited for good. What that writer wrote waits in the reader's host fd. Returns the end
// (1 read, 2 write, 3 both) or -errno.
static long fifo_open(pinguin_ctx *ctx, const struct stat *st, int flags, int (*open_host)(void *), void *arg) {
    int access = flags & PINGUIN_O_ACCMODE;
    int end = access == 0 ? 1 : access == 1 ? 2 : 3;
    pthread_mutex_lock(&fifo_lock);
    struct fifo_count *f = fifo_get_locked(st->st_dev, st->st_ino);
    if (!f) { pthread_mutex_unlock(&fifo_lock); return -PINGUIN_ENOMEM; }
    if (end == 1) f->readers++;
    unsigned writer_opens = f->writer_opens;
    for (;;) {
        bool ready = end == 3 || (flags & PINGUIN_O_NONBLOCK && end == 1) ||
                     (end == 1 ? f->writers > 0 || f->writer_opens != writer_opens : f->readers > 0);
        if (ready) break;
        if (end == 2 && (flags & PINGUIN_O_NONBLOCK)) { pthread_mutex_unlock(&fifo_lock); return -PINGUIN_ENXIO; }
        pthread_mutex_unlock(&fifo_lock);
        int r = pinguin_wait_interrupted ? pinguin_wait_interrupted() : 0;
        if (!r) { struct timespec pause = {0, 5 * 1000 * 1000}; nanosleep(&pause, NULL); }
        pthread_mutex_lock(&fifo_lock);
        if (r) {
            if (end == 1) f->readers--;
            pthread_mutex_unlock(&fifo_lock);
            return r;
        }
    }
    if (end != 1) {
        pthread_mutex_unlock(&fifo_lock);
        int r = open_host(arg);
        pthread_mutex_lock(&fifo_lock);
        if (r < 0) { pthread_mutex_unlock(&fifo_lock); return r; }
        if (end & 1) f->readers++;
        f->writers++;
        f->writer_opens++;
    }
    pthread_mutex_unlock(&fifo_lock);
    return end;
}

struct fifo_host { int dir; const char *rel; int flags; int fd; };

static int fifo_host_open(void *arg) {
    struct fifo_host *h = arg;
    for (int attempt = 0; attempt < 200; attempt++) {
        h->fd = openat(h->dir, h->rel, h->flags);
        if (h->fd >= 0) return 0;
        if (errno != ENXIO) break;
        struct timespec pause = {0, 5 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    h->fd = HOSTERR();
    return h->fd;
}

// ---- open / close ----

static long open_path(pinguin_ctx *ctx, uint64_t dirfd, uint64_t path, int flags, uint64_t mode, int vfs_flags) {
    struct pinguin_proc *p = PROC(ctx);
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, dirfd, path, vfs_flags | ((flags & PINGUIN_O_NOFOLLOW) ? 0 : PINGUIN_FOLLOW_LAST), abs);
    if (r) return r;
    struct pinguin_file *f = NULL;
    if (pinguin_vfs_is_special(abs)) {
        r = pinguin_vfs_open_special(p, abs, flags, &f);
        if (r < 0) return r;
        if (r == 0) return pinguin_fd_install(p, f, 0, flags & PINGUIN_O_CLOEXEC);
    }
    int host_flags = pinguin_host_open_flags(flags & ~(PINGUIN_O_CLOEXEC | PINGUIN_O_LARGEFILE | PINGUIN_O_NOATIME | PINGUIN_O_DIRECT)) | O_CLOEXEC;
    struct stat st;
    int err = 0;
    bool known = pinguin_vfs_take_lookup(p, abs, &st, &err);
    bool fifo = known ? !err && S_ISFIFO(st.st_mode) : !fstatat(root_fd(ctx), pinguin_vfs_host_rel(abs), &st, 0) && S_ISFIFO(st.st_mode);
    int fifo_end = 0, fd = -1;
    if (fifo) {
        struct fifo_host h = {root_fd(ctx), pinguin_vfs_host_rel(abs), host_flags | O_NONBLOCK, -1};
        if ((flags & PINGUIN_O_ACCMODE) == 0 && fifo_host_open(&h) < 0) return h.fd;
        long e = fifo_open(ctx, &st, flags, fifo_host_open, &h);
        if (e < 0) { if (h.fd >= 0) close(h.fd); return e; }
        fifo_end = (int)e;
        fd = h.fd;
        if (fd >= 0 && !(flags & PINGUIN_O_NONBLOCK)) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    } else {
        fd = openat(root_fd(ctx), pinguin_vfs_host_rel(abs), host_flags, (mode_t)(mode & 07777 & ~p->umask));
    }
    if (fd < 0) {
        long e = HOSTERR();
        if (fifo_end) pinguin_fifo_release(st.st_dev, st.st_ino, fifo_end);
        return e;
    }
    if ((flags & PINGUIN_O_CREAT) && !(known && !err)) pinguin_vfs_forget();
    else if (flags & PINGUIN_O_TRUNC) pinguin_vfs_forget_path(abs);
    f = pinguin_file_host(fd, flags & ~(PINGUIN_O_CLOEXEC | PINGUIN_O_CREAT | PINGUIN_O_EXCL | PINGUIN_O_TRUNC | PINGUIN_O_NOCTTY), abs);
    if (!f) { close(fd); return -PINGUIN_ENOMEM; }
    if (fifo_end) { f->fifo_dev = st.st_dev; f->fifo_ino = st.st_ino; f->fifo_end = fifo_end; }
    return pinguin_fd_install(p, f, 0, flags & PINGUIN_O_CLOEXEC);
}

SYS(openat) {
    UNUSED_ARGS;
    return open_path(ctx, a0, a1, (int)a2, a3, 0);
}

// FEX opens the files of its x86 root with RESOLVE_IN_ROOT and, without this call, looked outside that root. The
// other resolve flags answer as a kernel without openat2 does, so programs fall back as they did.
SYS(openat2) {
    UNUSED_ARGS;
    enum { RESOLVE_IN_ROOT = 0x10, HOW_SIZE = 24, HOW_MAX = 4096 };
    if (a3 < HOW_SIZE) return -PINGUIN_EINVAL;
    if (a3 > HOW_MAX) return -PINGUIN_E2BIG;
    const uint8_t *bytes = G(a2);
    if (!bytes) return -PINGUIN_EFAULT;
    for (uint64_t i = HOW_SIZE; i < a3; i++)
        if (bytes[i]) return -PINGUIN_E2BIG;
    uint64_t how[3];  // flags, mode, resolve
    memcpy(how, bytes, sizeof(how));
    if (how[2] & ~(uint64_t)RESOLVE_IN_ROOT) return -PINGUIN_ENOSYS;
    if (how[0] >> 32 || how[1] & ~07777ull) return -PINGUIN_EINVAL;
    if (how[1] && !(how[0] & PINGUIN_O_CREAT) && (how[0] & PINGUIN_O_TMPFILE) != PINGUIN_O_TMPFILE) return -PINGUIN_EINVAL;
    return open_path(ctx, a0, a1, (int)how[0], how[1], how[2] & RESOLVE_IN_ROOT ? PINGUIN_IN_ROOT : 0);
}

SYS(close) {
    UNUSED_ARGS;
    return pinguin_fd_close(PROC(ctx), (int)a0);
}

// ---- read / write ----

struct relay_probe {
    struct pinguin_proc *parent;
    struct pinguin_file *reader;
    bool found;
};

static void check_relay_writer(struct pinguin_proc *p, void *arg) {
    struct relay_probe *probe = arg;
    if (!probe->found && p != probe->parent && p->frozen_parent != probe->parent &&
        p->state == PINGUIN_PROC_RUNNING && p->fds)
        probe->found = pinguin_fork_has_writer(p, probe->reader);
}

// FIFOs, sockets and terminals can block forever: wait for them in slices that notice signals, exit_group
// and (for guest-only FIFOs) deadlocks.
static long wait_host_fd_released(struct pinguin_file *f, short events);

// Its callers read into or write from guest memory next.
static long wait_host_fd(struct pinguin_file *f, short events) {
    long r = wait_host_fd_released(f, events);
    pinguin_ctx *ctx = pinguin_current_ctx();
    if (ctx) pinguin_family_hold(ctx->thread);
    return r;
}

static long wait_host_fd_released(struct pinguin_file *f, short events) {
    if (!f->host_mode) {
        struct stat st;
        f->host_mode = fstat(f->host_fd, &st) ? S_IFREG : (st.st_mode & S_IFMT);
    }
    if (f->host_mode != S_IFIFO && f->host_mode != S_IFSOCK && f->host_mode != S_IFCHR) return 0;
    if (f->status_flags & PINGUIN_O_NONBLOCK) return 0;
    pinguin_ctx *ctx = pinguin_current_ctx();
    if (ctx) pinguin_family_release(ctx->thread);  // before the first poll: it may block
    PINGUIN_FORK_WAIT(fork_wait, ctx, events == POLLIN ? f : NULL);
    bool try_parent = ctx && events == POLLIN && f->unix_peer && PROC(ctx)->frozen_parent;
    bool waiting_on_parent = false;
    unsigned relay_slices = 0;
    for (;;) {
        struct pollfd pfd = {f->host_fd, events, 0};
        int ready = poll(&pfd, 1, try_parent ? 0 : 50);
        if (ready > 0) return 0;
        if (ready < 0 && errno != EINTR) return HOSTERR();
        if (ready < 0) {
            int r = pinguin_signal_interrupt_check();
            if (r) return r;
            continue;
        }
        if (ctx && ctx->thread->in_fork_turn) {
            // A launcher may need a PID from a separate process before it can answer its child.
            // For a blocking startup pipe, recheck the independent writer at each
            // deadline. Other waits must let the child run after the first interval.
            const struct pinguin_fork_reader *readers = PROC(ctx)->fork_readers;
            struct pinguin_thread *waiter = readers && readers->file->kind == PINGUIN_FILE_PIPE_READ ? readers->waiter : NULL;
            if (events == POLLIN && f->unix_packet && (!relay_slices || (relay_slices == 1 && waiter))) {
                struct relay_probe probe = {PROC(ctx), f, false};
                pinguin_procs_for_each(check_relay_writer, &probe);
                if (probe.found) relay_slices = 40;
            }
            if (relay_slices > 1 && !(waiter && pinguin_fork_wait_interrupted(waiter))) {
                relay_slices--;
                int r = pinguin_signal_interrupt_check();
                if (r) return r;
                pinguin_fork_reply(ctx);
                continue;
            }
            if (events == POLLIN) pinguin_fork_yield_read(ctx, f);
            else if (pinguin_fork_turn_may_yield(ctx)) pinguin_fork_return(ctx, false);
            else {
                int r = pinguin_signal_interrupt_check();
                if (r) return r;
            }
            continue;
        }
        if (try_parent) {
            try_parent = false;
            waiting_on_parent = pinguin_fork_has_writer(PROC(ctx)->frozen_parent, f);
            bool relay = !waiting_on_parent && pinguin_fork_can_relay(PROC(ctx), f);
            if (relay) pinguin_log(PROC(ctx), "fork: pid %d waits on a socket shared with parent %d",
                                   PROC(ctx)->pid, PROC(ctx)->frozen_parent->pid);
            // The first turn is the parent's fork() returning: offered at the child's first blocking wait, whatever it
            // waits for.
            if ((waiting_on_parent || relay || !PROC(ctx)->gave_turn) && pinguin_fork_read(ctx, f)) continue;
        }
        if (ctx && pinguin_fork_lend_turn(ctx)) continue;
        int r = (f->fifo_end || waiting_on_parent) && pinguin_wait_interrupted ?
                pinguin_wait_interrupted() : pinguin_signal_interrupt_check();
        if (r) return r;
    }
}

long pinguin_wait_readable(struct pinguin_file *f) { return wait_host_fd(f, POLLIN); }
long pinguin_wait_writable(struct pinguin_file *f) { return wait_host_fd(f, POLLOUT); }

bool pinguin_eventfd_is(const struct pinguin_file *f);
long pinguin_eventfd_read(struct pinguin_file *f, void *buf, size_t len);
long pinguin_eventfd_write(struct pinguin_file *f, const void *buf, size_t len);
bool pinguin_timerfd_is(const struct pinguin_file *f);
long pinguin_timerfd_read(struct pinguin_file *f, void *buf, size_t len);

// Counts what a read of a file returned (not a socket's: those have no path), for pinguin_native_session_activity.
static void count_read(pinguin_ctx *ctx, const struct pinguin_file *f, ssize_t n) {
    if (n > 0 && f->guest_path) __atomic_fetch_add(&PROC(ctx)->file_bytes_read, (uint64_t)n, __ATOMIC_RELAXED);
}

static ssize_t file_read_impl(pinguin_ctx *ctx, struct pinguin_file *f, void *buf, size_t len) {
    atomic_fetch_add_explicit(&f->read_gen, 1, memory_order_release);
    switch (f->kind) {
    case PINGUIN_FILE_HOST: {
        if (pinguin_eventfd_is(f)) return pinguin_eventfd_read(f, buf, len);
        if (pinguin_timerfd_is(f)) return pinguin_timerfd_read(f, buf, len);
        long w = wait_host_fd(f, POLLIN);
        if (w) return w;
        if (f->unix_packet) return pinguin_unix_packet_io(f, PROC(ctx)->pid, buf, len, false, 0);
        for (;;) {
            ssize_t n = read(f->host_fd, buf, len);
            if (n >= 0) { count_read(ctx, f, n); return n; }
            if (errno != EINTR) return HOSTERR();
        }
    }
    case PINGUIN_FILE_PIPE_READ: {
        bool nonblock = (f->status_flags & PINGUIN_O_NONBLOCK) != 0;
        PINGUIN_FORK_WAIT(fork_wait, nonblock ? NULL : ctx, f);
        if (!nonblock && len > 0 && (ctx->thread->in_fork_turn || PROC(ctx)->frozen_parent) &&
            !pinguin_pipe_poll(f->pipe, false)) {
            if (ctx->thread->in_fork_turn) pinguin_fork_yield_read(ctx, f);
            else if ((pinguin_fork_has_writer(PROC(ctx)->frozen_parent, f) || !PROC(ctx)->gave_turn) &&
                     pinguin_fork_read(ctx, f)) {
                // The parent can cancel the child instead of writing a reply.
                int interrupted = pinguin_signal_interrupt_check();
                if (interrupted) return interrupted;
            }
        }
        if (!nonblock && len > 0 && pinguin_proc_borrows_parent(PROC(ctx)) &&
            !pinguin_pipe_poll(f->pipe, false) &&
            pinguin_proc_pipe_writers_frozen(PROC(ctx), f->pipe)) {
            return -PINGUIN_EDEADLK;
        }
        return pinguin_pipe_read(f->pipe, buf, len, nonblock);
    }
    case PINGUIN_FILE_PROC: {
        if (f->offset >= f->synthetic_len) return 0;
        size_t n = f->synthetic_len - f->offset < len ? f->synthetic_len - f->offset : len;
        memcpy(buf, f->synthetic + f->offset, n);
        f->offset += n;
        return (ssize_t)n;
    }
    default:
        return -PINGUIN_EBADF;
    }
}

static ssize_t file_read(pinguin_ctx *ctx, struct pinguin_file *f, void *buf, size_t len) {
    ssize_t n = file_read_impl(ctx, f, buf, len);
    if (pinguin_ipc_trace && f->unix_peer && len) pinguin_ipc_io(ctx, f, false, n, buf);
    if (n > 0 && f->unix_peer) pinguin_x11_read(ctx, f, buf, n);
    return n;
}

static ssize_t file_write(pinguin_ctx *ctx, struct pinguin_file *f, const void *buf, size_t len) {
    ssize_t res = -PINGUIN_EBADF;
    switch (f->kind) {
    case PINGUIN_FILE_HOST: {
        if (pinguin_eventfd_is(f)) { res = pinguin_eventfd_write(f, buf, len); break; }
        if (f->device == PINGUIN_DEVICE_GAMEPAD) { res = pinguin_gamepad_write(f, buf, len); break; }
        long w = wait_host_fd(f, POLLOUT);
        if (w) { res = w; break; }
        if (f->unix_packet) {
            res = pinguin_unix_packet_io(f, PROC(ctx)->pid, (void *)buf, len, true, 0);
            if (res == -PINGUIN_EPIPE) pinguin_signal_raise_thread(ctx, 13);
            break;
        }
        for (;;) {
            ssize_t n = write(f->host_fd, buf, len);
            if (n > 0) pinguin_vfs_forget_path(f->guest_path);
            if (n >= 0) { res = n; break; }
            if (errno == EPIPE) { pinguin_signal_raise_thread(ctx, 13); res = -PINGUIN_EPIPE; break; }
            if (errno != EINTR) { res = HOSTERR(); break; }
        }
        break;
    }
    case PINGUIN_FILE_PIPE_WRITE: {
        // A reply larger than the pipe cannot wait for the suspended child to drain it.
        bool bounded = !ctx->thread->in_fork_turn && !pinguin_proc_borrows_parent(ctx->thread->proc);
        res = pinguin_pipe_write(f->pipe, buf, len, bounded, f->status_flags & PINGUIN_O_NONBLOCK);
        if (res == -PINGUIN_EPIPE) pinguin_signal_raise_thread(ctx, 13);
        break;
    }
    default:
        break;
    }
    if (res == -PINGUIN_EAGAIN || (res >= 0 && (size_t)res < len))
        atomic_fetch_add_explicit(&f->write_gen, 1, memory_order_release);
    if (pinguin_ipc_trace && f->unix_peer) pinguin_ipc_io(ctx, f, true, res, NULL);
    return res;
}

SYS(read) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    ssize_t n = file_read(ctx, f, G(a1), (size_t)a2);
    pinguin_file_unref(f);
    return n;
}

SYS(write) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    ssize_t n = file_write(ctx, f, G(a1), (size_t)a2);
    pinguin_file_unref(f);
    return n;
}

struct linux_iovec { uint64_t base, len; };

SYS(readv) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    const struct linux_iovec *iov = G(a1);
    ssize_t total = 0;
    for (uint64_t i = 0; i < a2; i++) {
        if (!iov[i].len) continue;
        ssize_t n = file_read(ctx, f, G(pinguin_mm_low_to_host(PROC(ctx), iov[i].base)), (size_t)iov[i].len);
        if (n < 0) { if (!total) total = n; break; }
        total += n;
        if ((uint64_t)n < iov[i].len) break;
    }
    pinguin_file_unref(f);
    return total;
}

SYS(writev) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    const struct linux_iovec *iov = G(a1);
    ssize_t total = 0;
    for (uint64_t i = 0; i < a2; i++) {
        if (!iov[i].len) continue;
        ssize_t n = file_write(ctx, f, G(pinguin_mm_low_to_host(PROC(ctx), iov[i].base)), (size_t)iov[i].len);
        if (n < 0) { if (!total) total = n; break; }
        total += n;
        if ((uint64_t)n < iov[i].len) break;
    }
    pinguin_file_unref(f);
    return total;
}

SYS(pread64) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    ssize_t n;
    if (f->kind == PINGUIN_FILE_HOST) n = pread(f->host_fd, G(pinguin_mm_low_to_host(PROC(ctx), a1)), (size_t)a2, (off_t)a3);
    else { pinguin_file_unref(f); return -PINGUIN_ESPIPE; }
    if (n < 0) n = HOSTERR();
    count_read(ctx, f, n);
    pinguin_file_unref(f);
    return n;
}

SYS(pwrite64) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    ssize_t n;
    if (f->kind == PINGUIN_FILE_HOST) n = pwrite(f->host_fd, G(pinguin_mm_low_to_host(PROC(ctx), a1)), (size_t)a2, (off_t)a3);
    else { pinguin_file_unref(f); return -PINGUIN_ESPIPE; }
    if (n < 0) n = HOSTERR();
    else if (n) pinguin_vfs_forget_path(f->guest_path);
    pinguin_file_unref(f);
    return n;
}

static long preadv_common(pinguin_ctx *ctx, int fd, uint64_t iov_addr, uint64_t iovcnt, int64_t pos, bool write_op) {
    struct pinguin_proc *p = PROC(ctx);
    iov_addr = pinguin_mm_low_to_host(p, iov_addr);
    if (pos == -1) return write_op ? sys_writev(ctx, (uint64_t)fd, iov_addr, iovcnt, 0, 0, 0)
                                   : sys_readv(ctx, (uint64_t)fd, iov_addr, iovcnt, 0, 0, 0);
    if (pos < 0) return -PINGUIN_EINVAL;
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return -PINGUIN_EBADF;
    if (f->kind != PINGUIN_FILE_HOST) { pinguin_file_unref(f); return -PINGUIN_ESPIPE; }
    const struct linux_iovec *iov = G(iov_addr);
    ssize_t total = 0;
    for (uint64_t i = 0; i < iovcnt; i++) {
        if (!iov[i].len) continue;
        void *buf = G(pinguin_mm_low_to_host(p, iov[i].base));
        ssize_t n = write_op ? pwrite(f->host_fd, buf, (size_t)iov[i].len, (off_t)(pos + total))
                             : pread(f->host_fd, buf, (size_t)iov[i].len, (off_t)(pos + total));
        if (n < 0) { if (!total) total = HOSTERR(); break; }
        total += n;
        if ((uint64_t)n < iov[i].len) break;
    }
    if (write_op && total > 0) pinguin_vfs_forget_path(f->guest_path);
    if (!write_op) count_read(ctx, f, total);
    pinguin_file_unref(f);
    return total;
}

SYS(preadv) { UNUSED_ARGS; return preadv_common(ctx, (int)a0, a1, a2, (int64_t)a3, false); }
SYS(pwritev) { UNUSED_ARGS; return preadv_common(ctx, (int)a0, a1, a2, (int64_t)a3, true); }
SYS(preadv2) { UNUSED_ARGS; return preadv_common(ctx, (int)a0, a1, a2, (int64_t)a3, false); }
SYS(pwritev2) { UNUSED_ARGS; return preadv_common(ctx, (int)a0, a1, a2, (int64_t)a3, true); }

SYS(lseek) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r;
    if (f->kind == PINGUIN_FILE_HOST) {
        r = lseek(f->host_fd, (off_t)a1, (int)a2);
        if (r < 0) r = HOSTERR();
        if (r == 0 && f->dir) rewinddir(f->dir);
    } else if (f->kind == PINGUIN_FILE_PROC) {
        int64_t base = a2 == 0 ? 0 : a2 == 1 ? (int64_t)f->offset : (int64_t)f->synthetic_len;
        int64_t pos = base + (int64_t)a1;
        r = pos < 0 ? -PINGUIN_EINVAL : (long)(f->offset = (uint64_t)pos);
    } else {
        r = -PINGUIN_ESPIPE;
    }
    pinguin_file_unref(f);
    return r;
}

// ---- stat ----

static long stat_path(pinguin_ctx *ctx, int dirfd, uint64_t path, int at_flags, struct pinguin_linux_stat *out) {
    struct pinguin_proc *p = PROC(ctx);
    const char *s = G(path);
    struct stat st;
    if ((at_flags & PINGUIN_AT_EMPTY_PATH) && s && !*s) {
        struct pinguin_file *f = pinguin_fd_get(p, dirfd);
        if (!f) return -PINGUIN_EBADF;
        long r = 0;
        if (f->device > 0) {
            pinguin_device_stat(f->device, out);  // the character device, not the socket behind it
        } else if (f->kind == PINGUIN_FILE_HOST) {
            if (fstat(f->host_fd, &st)) r = HOSTERR();
            else pinguin_host_stat_to_linux(&st, out);
        } else {
            memset(out, 0, sizeof(*out));
            out->st_mode = f->kind == PINGUIN_FILE_PROC ? (f->synthetic_dir ? S_IFDIR | 0555 : S_IFREG | 0444) : S_IFIFO | 0600;
            out->st_nlink = 1;
            out->st_uid = out->st_gid = 1000;
            out->st_blksize = 4096;
            // An open /proc entry stats as its path does: Chromium counts its threads by the link count of an open
            // /proc/self/task (two plus one per thread) and aborted on the 1 it got here.
            bool handled = false;
            if (f->kind == PINGUIN_FILE_PROC && f->guest_path &&
                (pinguin_vfs_stat_special(p, f->guest_path, out, true, &handled) || !handled)) {
                memset(out, 0, sizeof(*out));
                out->st_mode = f->synthetic_dir ? S_IFDIR | 0555 : S_IFREG | 0444;
                out->st_nlink = f->synthetic_dir ? 2 : 1;
                out->st_uid = out->st_gid = 1000;
                out->st_blksize = 4096;
            }
            out->st_ino = (uint64_t)(uintptr_t)f;
        }
        pinguin_file_unref(f);
        return r;
    }
    char abs[PINGUIN_PATH_MAX];
    int r = pinguin_vfs_resolve(p, dirfd, s, (at_flags & PINGUIN_AT_SYMLINK_NOFOLLOW) ? 0 : PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    bool handled;
    r = pinguin_vfs_stat_special(p, abs, out, !(at_flags & PINGUIN_AT_SYMLINK_NOFOLLOW), &handled);
    if (handled) return r;
    if (!strncmp(abs, "/dev/", 5)) {
        if (stat(abs, &st) == 0) { pinguin_host_stat_to_linux(&st, out); return 0; }
    }
    int err;
    if (pinguin_vfs_take_lookup(p, abs, &st, &err)) {
        if (err) return -pinguin_host_errno_to_linux(err);
    } else if (fstatat(p->root_fd, pinguin_vfs_host_rel(abs), &st, AT_SYMLINK_NOFOLLOW)) {
        return HOSTERR();
    }
    pinguin_host_stat_to_linux(&st, out);
    return 0;
}

SYS(newfstatat) {
    UNUSED_ARGS;
    return stat_path(ctx, (int)a0, a1, (int)a3, G(a2));
}

SYS(fstat) {
    UNUSED_ARGS;
    return stat_path(ctx, (int)a0, (uint64_t)(uintptr_t)"", PINGUIN_AT_EMPTY_PATH, G(a1));
}

SYS(statx) {
    UNUSED_ARGS;
    struct pinguin_linux_stat st;
    long r = stat_path(ctx, (int)a0, a1, (int)a2, &st);
    if (r) return r;
    struct pinguin_linux_statx *x = G(a4);
    memset(x, 0, sizeof(*x));
    x->stx_mask = 0x7ff;
    x->stx_blksize = (uint32_t)st.st_blksize;
    x->stx_nlink = st.st_nlink;
    x->stx_uid = st.st_uid;
    x->stx_gid = st.st_gid;
    x->stx_mode = (uint16_t)st.st_mode;
    x->stx_ino = st.st_ino;
    x->stx_size = (uint64_t)st.st_size;
    x->stx_blocks = (uint64_t)st.st_blocks;
    x->stx_atime = (struct pinguin_linux_statx_timestamp){st.st_atim.tv_sec, (uint32_t)st.st_atim.tv_nsec, 0};
    x->stx_mtime = (struct pinguin_linux_statx_timestamp){st.st_mtim.tv_sec, (uint32_t)st.st_mtim.tv_nsec, 0};
    x->stx_ctime = (struct pinguin_linux_statx_timestamp){st.st_ctim.tv_sec, (uint32_t)st.st_ctim.tv_nsec, 0};
    x->stx_btime = x->stx_mtime;
    x->stx_dev_major = (uint32_t)(st.st_dev >> 8);
    x->stx_dev_minor = (uint32_t)(st.st_dev & 0xff);
    return 0;
}

struct linux_statfs { int64_t type, bsize, blocks, bfree, bavail, files, ffree; int32_t fsid[2]; int64_t namelen, frsize, flags, spare[4]; };

// The real size and free space of the disk the guest root is on: a made-up 32 GiB free let Steam plan installs that
// would fill the phone. Reported as ext4, which is what programs expect of a Linux root.
static long fill_statfs(struct pinguin_proc *p, struct linux_statfs *s) {
    struct statvfs host;
    if (fstatvfs(p->root_fd, &host)) return HOSTERR();
    memset(s, 0, sizeof(*s));
    s->type = 0xef53;
    s->bsize = s->frsize = host.f_frsize ? host.f_frsize : 4096;
    s->blocks = host.f_blocks;
    s->bfree = host.f_bfree;
    s->bavail = host.f_bavail;
    s->files = host.f_files;
    s->ffree = host.f_ffree;
    s->namelen = 255;
    return 0;
}

SYS(statfs) { UNUSED_ARGS; return fill_statfs(PROC(ctx), G(a1)); }
SYS(fstatfs) { UNUSED_ARGS; return fill_statfs(PROC(ctx), G(a1)); }

SYS(faccessat2) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, (a3 & PINGUIN_AT_SYMLINK_NOFOLLOW) ? 0 : PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    bool handled;
    struct pinguin_linux_stat st;
    r = pinguin_vfs_stat_special(p, abs, &st, !(a3 & PINGUIN_AT_SYMLINK_NOFOLLOW), &handled);
    if (handled) return r;
    if (pinguin_device_at(abs)) return 0;
    if (!strncmp(abs, "/dev/", 5)) return access(abs, (int)a2) ? HOSTERR() : 0;
    // Execute permission comes from the mode, as on Linux: iOS answers EPERM for files in the app's data.
    int mode = (int)a2, err;
    struct stat found;
    if (mode == F_OK && pinguin_vfs_take_lookup(p, abs, &found, &err)) return err ? -pinguin_host_errno_to_linux(err) : 0;
    if (mode & X_OK) {
        struct stat host;
        if (fstatat(p->root_fd, pinguin_vfs_host_rel(abs), &host, 0)) return HOSTERR();
        if (!(host.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH))) return -PINGUIN_EACCES;
        mode &= ~X_OK;
    }
    return faccessat(p->root_fd, pinguin_vfs_host_rel(abs), mode, 0) ? HOSTERR() : 0;
}

SYS(faccessat) { return sys_faccessat2(ctx, a0, a1, a2, 0, a4, a5); }

SYS(readlinkat) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, 0, abs);
    if (r) return r;
    bool handled;
    r = pinguin_vfs_readlink_special(p, abs, G(a2), (size_t)a3, &handled);
    if (handled) return r;
    ssize_t n = readlinkat(p->root_fd, pinguin_vfs_host_rel(abs), G(a2), (size_t)a3);
    return n < 0 ? HOSTERR() : n;
}

// ---- directories ----

SYS(getcwd) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    size_t n = strlen(p->cwd) + 1;
    if (n > a1) return -PINGUIN_ERANGE;
    memcpy(G(a0), p->cwd, n);
    return (long)n;
}

static long change_dir(struct pinguin_proc *p, const char *abs) {
    struct stat st;
    if (fstatat(p->root_fd, pinguin_vfs_host_rel(abs), &st, 0)) return HOSTERR();
    if (!S_ISDIR(st.st_mode)) return -PINGUIN_ENOTDIR;
    snprintf(p->cwd, sizeof(p->cwd), "%s", abs);
    return 0;
}

SYS(chdir) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, (uint64_t)(int64_t)PINGUIN_AT_FDCWD, a0, PINGUIN_FOLLOW_LAST, abs);
    return r ? r : change_dir(PROC(ctx), abs);
}

SYS(fchdir) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = f->guest_path ? change_dir(PROC(ctx), f->guest_path) : -PINGUIN_ENOTDIR;
    pinguin_file_unref(f);
    return r;
}

struct linux_dirent64 { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; };

SYS(getdents64) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    if (f->kind == PINGUIN_FILE_PROC && f->synthetic_dir) {
        char *out = G(a1);
        size_t used = 0;
        while (f->offset < f->synthetic_len) {
            const char *name = f->synthetic + f->offset;
            const char *end = memchr(name, '\n', f->synthetic_len - f->offset);
            size_t name_len = end ? (size_t)(end - name) : f->synthetic_len - f->offset;
            size_t reclen = (offsetof(struct linux_dirent64, name) + name_len + 1 + 7) & ~(size_t)7;
            if (used + reclen > a2) {
                if (!used) { pinguin_file_unref(f); return -PINGUIN_EINVAL; }
                break;
            }
            struct linux_dirent64 *e = (struct linux_dirent64 *)(out + used);
            e->ino = f->offset + 1;
            e->off = (int64_t)(f->offset + name_len + 1);
            e->reclen = (uint16_t)reclen;
            e->type = name[0] >= '0' && name[0] <= '9' ? (!strncmp(f->guest_path ? f->guest_path : "", "/proc", 5) &&
                       strstr(f->guest_path ? f->guest_path : "", "/fd") ? 10 : 4) : 0;
            memcpy(e->name, name, name_len);
            e->name[name_len] = '\0';
            used += reclen;
            f->offset += name_len + 1;
        }
        pinguin_file_unref(f);
        return (long)used;
    }
    if (f->kind != PINGUIN_FILE_HOST) { pinguin_file_unref(f); return -PINGUIN_ENOTDIR; }
    if (!f->dir) {
        int dup_fd = dup(f->host_fd);
        f->dir = dup_fd >= 0 ? fdopendir(dup_fd) : NULL;
        if (!f->dir) { long e = HOSTERR(); if (dup_fd >= 0) close(dup_fd); pinguin_file_unref(f); return e; }
    }
    char *out = G(a1);
    size_t used = 0;
    for (;;) {
        long pos = telldir(f->dir);
        struct dirent *d = readdir(f->dir);
        if (!d) break;
        size_t name_len = strlen(d->d_name);
        size_t reclen = (offsetof(struct linux_dirent64, name) + name_len + 1 + 7) & ~(size_t)7;
        if (used + reclen > a2) {
            seekdir(f->dir, pos);
            if (!used) { pinguin_file_unref(f); return -PINGUIN_EINVAL; }
            break;
        }
        struct linux_dirent64 *e = (struct linux_dirent64 *)(out + used);
        e->ino = d->d_ino;
        e->off = telldir(f->dir);
        e->reclen = (uint16_t)reclen;
        e->type = d->d_type;
        memcpy(e->name, d->d_name, name_len + 1);
        used += reclen;
    }
    pinguin_file_unref(f);
    return (long)used;
}

SYS(mkdirat) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, 0, abs);
    if (r) return r;
    r = mkdirat(root_fd(ctx), pinguin_vfs_host_rel(abs), (mode_t)(a2 & 07777 & ~PROC(ctx)->umask)) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return r;
}

static long make_node(pinguin_ctx *ctx, uint64_t a0, uint64_t a1, uint64_t a2) {
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, 0, abs);
    if (r) return r;
    mode_t mode = (mode_t)(a2 & 07777 & ~PROC(ctx)->umask);
    switch (a2 & S_IFMT) {
    case S_IFIFO:
#ifdef __APPLE__
        if (__builtin_available(iOS 16.0, macOS 13.0, *))
            return mkfifoat(root_fd(ctx), pinguin_vfs_host_rel(abs), mode) ? HOSTERR() : 0;
        return -PINGUIN_EPERM;
#else
        return mkfifoat(root_fd(ctx), pinguin_vfs_host_rel(abs), mode) ? HOSTERR() : 0;
#endif
    case 0:
    case S_IFREG: {
        int fd = openat(root_fd(ctx), pinguin_vfs_host_rel(abs), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, mode);
        if (fd < 0) return HOSTERR();
        close(fd);
        return 0;
    }
    default:
        return -PINGUIN_EPERM;
    }
}

SYS(mknodat) {
    UNUSED_ARGS;
    long r = make_node(ctx, a0, a1, a2);
    pinguin_vfs_forget();
    return r;
}

SYS(unlinkat) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, 0, abs);
    if (r) return r;
    int failed = unlinkat(root_fd(ctx), pinguin_vfs_host_rel(abs), (a2 & PINGUIN_AT_REMOVEDIR) ? AT_REMOVEDIR : 0);
    int host_err = errno;
    pinguin_vfs_forget();
    errno = host_err;
    if (failed) {
        // Darwin answers EPERM for unlinking a directory where Linux answers EISDIR, which programs (Steam's file
        // code) take as "remove it as a directory".
        struct stat st;
        if (errno == EPERM && !(a2 & PINGUIN_AT_REMOVEDIR) &&
            !fstatat(root_fd(ctx), pinguin_vfs_host_rel(abs), &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode))
            return -PINGUIN_EISDIR;
        return HOSTERR();
    }
    if (!(a2 & PINGUIN_AT_REMOVEDIR)) pinguin_net_unlinked(abs);
    return 0;
}

SYS(renameat2) {
    UNUSED_ARGS;
    if (a4) return -PINGUIN_EINVAL;
    char from[PINGUIN_PATH_MAX], to[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, 0, from);
    if (!r) r = resolve(ctx, a2, a3, 0, to);
    if (r) return r;
    r = renameat(root_fd(ctx), pinguin_vfs_host_rel(from), root_fd(ctx), pinguin_vfs_host_rel(to)) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return r;
}

SYS(renameat) { return sys_renameat2(ctx, a0, a1, a2, a3, 0, a5); }

SYS(symlinkat) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a1, a2, 0, abs);
    if (r) return r;
    r = symlinkat(G(a0), root_fd(ctx), pinguin_vfs_host_rel(abs)) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return r;
}

SYS(linkat) {
    UNUSED_ARGS;
    char from[PINGUIN_PATH_MAX], to[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, (a4 & PINGUIN_AT_SYMLINK_FOLLOW) ? PINGUIN_FOLLOW_LAST : 0, from);
    if (!r) r = resolve(ctx, a2, a3, 0, to);
    if (r) return r;
    r = linkat(root_fd(ctx), pinguin_vfs_host_rel(from), root_fd(ctx), pinguin_vfs_host_rel(to), 0) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return r;
}

SYS(ftruncate) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = f->kind == PINGUIN_FILE_HOST ? (ftruncate(f->host_fd, (off_t)a1) ? HOSTERR() : 0) : -PINGUIN_EINVAL;
    pinguin_vfs_forget_path(f->guest_path);
    pinguin_file_unref(f);
    return r;
}

SYS(truncate) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, (uint64_t)(int64_t)PINGUIN_AT_FDCWD, a0, PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    int fd = openat(root_fd(ctx), pinguin_vfs_host_rel(abs), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return HOSTERR();
    r = ftruncate(fd, (off_t)a1) ? HOSTERR() : 0;
    pinguin_vfs_forget_path(abs);
    close(fd);
    return r;
}

SYS(fchmod) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = f->kind == PINGUIN_FILE_HOST ? (fchmod(f->host_fd, (mode_t)(a1 & 07777)) ? HOSTERR() : 0) : 0;
    pinguin_vfs_forget_path(f->guest_path);
    pinguin_file_unref(f);
    return r;
}

SYS(fchmodat) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    r = fchmodat(root_fd(ctx), pinguin_vfs_host_rel(abs), (mode_t)(a2 & 07777), 0) ? HOSTERR() : 0;
    pinguin_vfs_forget_path(abs);
    return r;
}

SYS(fchownat) {
    UNUSED_ARGS;
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, (a4 & PINGUIN_AT_SYMLINK_NOFOLLOW) ? 0 : PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    struct stat st;
    return fstatat(root_fd(ctx), pinguin_vfs_host_rel(abs), &st, AT_SYMLINK_NOFOLLOW) ? HOSTERR() : 0;
}

SYS(fchown) { UNUSED_ARGS; struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0); if (!f) return -PINGUIN_EBADF; pinguin_file_unref(f); return 0; }

SYS(utimensat) {
    UNUSED_ARGS;
    const struct pinguin_linux_timespec *t = G(a2);
    struct timespec ts[2];
    if (t) {
        for (int i = 0; i < 2; i++) {
            ts[i].tv_sec = t[i].tv_sec;
            ts[i].tv_nsec = t[i].tv_nsec == 0x3fffffff ? UTIME_NOW : t[i].tv_nsec == 0x3ffffffe ? UTIME_OMIT : t[i].tv_nsec;
        }
    }
    if (!a1) {
        struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
        if (!f) return -PINGUIN_EBADF;
        long r = f->kind == PINGUIN_FILE_HOST ? (futimens(f->host_fd, t ? ts : NULL) ? HOSTERR() : 0) : 0;
        pinguin_vfs_forget_path(f->guest_path);
        pinguin_file_unref(f);
        return r;
    }
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, a0, a1, (a3 & PINGUIN_AT_SYMLINK_NOFOLLOW) ? 0 : PINGUIN_FOLLOW_LAST, abs);
    if (r) return r;
    r = utimensat(root_fd(ctx), pinguin_vfs_host_rel(abs), t ? ts : NULL, AT_SYMLINK_NOFOLLOW) ? HOSTERR() : 0;
    pinguin_vfs_forget_path(abs);
    return r;
}

SYS(umask) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    uint32_t old = p->umask;
    p->umask = (uint32_t)a0 & 0777;
    return old;
}

// ---- descriptors ----

SYS(dup) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    return pinguin_fd_install(PROC(ctx), f, 0, false);
}

SYS(dup3) {
    UNUSED_ARGS;
    if (a0 == a1) return -PINGUIN_EINVAL;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    return pinguin_fd_install_at(PROC(ctx), f, (int)a1, a2 & PINGUIN_O_CLOEXEC);
}

enum { F_DUPFD_L = 0, F_GETFD_L = 1, F_SETFD_L = 2, F_GETFL_L = 3, F_SETFL_L = 4, F_GETLK_L = 5, F_SETLK_L = 6,
       F_SETLKW_L = 7, F_DUPFD_CLOEXEC_L = 1030, F_GETPIPE_SZ_L = 1032, F_ADD_SEALS_L = 1033, F_OFD_SETLK_L = 37,
       F_OFD_SETLKW_L = 38, F_OFD_GETLK_L = 36 };

SYS(fcntl) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    int fd = (int)a0;
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return -PINGUIN_EBADF;
    long r = 0;
    switch ((int)a1) {
    case F_DUPFD_L:
    case F_DUPFD_CLOEXEC_L:
        return pinguin_fd_install(p, f, (int)a2, a1 == F_DUPFD_CLOEXEC_L);
    case F_GETFD_L:
        pthread_mutex_lock(&p->fds->lock);
        r = p->fds->cloexec[fd] ? 1 : 0;
        pthread_mutex_unlock(&p->fds->lock);
        break;
    case F_SETFD_L:
        pthread_mutex_lock(&p->fds->lock);
        p->fds->cloexec[fd] = a2 & 1;
        pthread_mutex_unlock(&p->fds->lock);
        break;
    case F_GETFL_L:
        r = f->status_flags;
        break;
    case F_SETFL_L: {
        int keep = PINGUIN_O_APPEND | PINGUIN_O_NONBLOCK;
        f->status_flags = (f->status_flags & ~keep) | ((int)a2 & keep);
        if (f->kind == PINGUIN_FILE_HOST && f->host_fd >= 0 &&
            f->device != PINGUIN_DEVICE_SND_PCM && f->device != PINGUIN_DEVICE_SND_CTL) {
            int host = fcntl(f->host_fd, F_GETFL);
            host = (a2 & PINGUIN_O_APPEND) ? host | O_APPEND : host & ~O_APPEND;
            host = (a2 & PINGUIN_O_NONBLOCK) ? host | O_NONBLOCK : host & ~O_NONBLOCK;
            fcntl(f->host_fd, F_SETFL, host);
        }
        break;
    }
    case F_GETLK_L:
    case F_OFD_GETLK_L: {
        int16_t *type = G(pinguin_mm_low_to_host(p, a2));
        *type = 2;  // F_UNLCK
        break;
    }
    case F_SETLK_L:
    case F_SETLKW_L:
    case F_OFD_SETLK_L:
    case F_OFD_SETLKW_L:
    case F_ADD_SEALS_L:
        break;
    case F_GETPIPE_SZ_L:
        r = 65536;
        break;
    case 1034:  // F_GET_SEALS: seals are accepted and not enforced
        r = 0;
        break;
    default:
        r = -PINGUIN_EINVAL;
    }
    pinguin_file_unref(f);
    return r;
}

// BSD locks on the host file. A blocking request polls in slices so signals and exit_group still end the wait.
SYS(flock) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = 0;
    if (f->kind == PINGUIN_FILE_HOST) {
        int op = (int)a1 & (LOCK_SH | LOCK_EX | LOCK_UN);
        for (;;) {
            if (!flock(f->host_fd, op | LOCK_NB)) { r = 0; break; }
            if (errno != EWOULDBLOCK || (a1 & LOCK_NB) || (op & LOCK_UN)) { r = HOSTERR(); break; }
            r = pinguin_signal_interrupt_check();
            if (r) break;
            usleep(20 * 1000);
        }
    }
    pinguin_file_unref(f);
    return r;
}

// An anonymous file: an unlinked host temporary file, which supports ftruncate and shared mappings.
SYS(memfd_create) {
    UNUSED_ARGS;
    const char *tmp = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/pinguin-memfd-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) return HOSTERR();
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    char guest_path[300];
    snprintf(guest_path, sizeof(guest_path), "/memfd:%.250s (deleted)", (const char *)G(a0));
    struct pinguin_file *f = pinguin_file_host(fd, 2, guest_path);
    if (!f) { close(fd); unlink(path); return -PINGUIN_ENOMEM; }
#ifdef __APPLE__
    // Darwin has no /proc/self/fd: reopening the file (read-only shared memory) goes through its path.
    f->unlink_path = strdup(path);
#else
    unlink(path);
#endif
    return pinguin_fd_install(PROC(ctx), f, 0, a1 & 1);  // MFD_CLOEXEC
}

enum { TCGETS_L = 0x5401, TIOCGWINSZ_L = 0x5413, TIOCGPGRP_L = 0x540f, TIOCSPGRP_L = 0x5410, FIONREAD_L = 0x541b,
       FIONBIO_L = 0x5421, FIOCLEX_L = 0x5451, FIONCLEX_L = 0x5450 };

SYS(ioctl) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    uint64_t value = a2;
    a2 = pinguin_mm_low_to_host(p, a2);
    struct pinguin_file *f = pinguin_fd_get(p, (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = -PINGUIN_ENOTTY;
    if (f->device == PINGUIN_DEVICE_GAMEPAD && (((unsigned)a1 >> 8) & 0xff) == 'E') {
        r = pinguin_gamepad_ioctl(f, (unsigned)a1, G(a2), value);
        pinguin_file_unref(f);
        return r;
    }
    if (f->device == PINGUIN_DEVICE_SND_PCM || f->device == PINGUIN_DEVICE_SND_CTL) {
        r = f->device == PINGUIN_DEVICE_SND_PCM ? pinguin_sound_pcm_ioctl(p, f, (unsigned)a1, G(a2))
                                           : pinguin_sound_ctl_ioctl(f, (unsigned)a1, G(a2));
        pinguin_file_unref(f);
        return r;
    }
    switch ((unsigned)a1) {
    case FIONREAD_L:
        if (f->kind == PINGUIN_FILE_PIPE_READ) { *(int *)G(a2) = (int)pinguin_pipe_available(f->pipe); r = 0; }
        else if (f->kind == PINGUIN_FILE_HOST) {
            struct stat st;
            off_t pos = lseek(f->host_fd, 0, SEEK_CUR);
            if (!fstat(f->host_fd, &st) && pos >= 0) { *(int *)G(a2) = (int)(st.st_size - pos); r = 0; }
        }
        break;
    case FIONBIO_L:
        if (*(int *)G(a2)) f->status_flags |= PINGUIN_O_NONBLOCK; else f->status_flags &= ~PINGUIN_O_NONBLOCK;
        if (f->kind == PINGUIN_FILE_HOST && f->host_fd >= 0 &&
            f->device != PINGUIN_DEVICE_SND_PCM && f->device != PINGUIN_DEVICE_SND_CTL) {
            int host = fcntl(f->host_fd, F_GETFL);
            fcntl(f->host_fd, F_SETFL, *(int *)G(a2) ? host | O_NONBLOCK : host & ~O_NONBLOCK);
        }
        r = 0;
        break;
    case FIOCLEX_L:
    case FIONCLEX_L:
        pthread_mutex_lock(&p->fds->lock);
        p->fds->cloexec[(int)a0] = a1 == FIOCLEX_L;
        pthread_mutex_unlock(&p->fds->lock);
        r = 0;
        break;
    default:
        break;
    }
    pinguin_file_unref(f);
    return r;
}

SYS(pipe2) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    struct pinguin_pipe *pipe = pinguin_pipe_new();
    if (!pipe) return -PINGUIN_ENOMEM;
    struct pinguin_file *r = pinguin_file_host(-1, PINGUIN_O_ACCMODE & 0, NULL), *w = pinguin_file_host(-1, 1, NULL);
    if (!r || !w) return -PINGUIN_ENOMEM;
    r->kind = PINGUIN_FILE_PIPE_READ;
    w->kind = PINGUIN_FILE_PIPE_WRITE;
    r->pipe = w->pipe = pipe;
    r->status_flags |= (int)a1 & PINGUIN_O_NONBLOCK;
    w->status_flags |= (int)a1 & PINGUIN_O_NONBLOCK;
    int rfd = pinguin_fd_install(p, r, 0, a1 & PINGUIN_O_CLOEXEC);
    if (rfd < 0) { pinguin_file_unref(w); return rfd; }
    int wfd = pinguin_fd_install(p, w, 0, a1 & PINGUIN_O_CLOEXEC);
    if (wfd < 0) { pinguin_fd_close(p, rfd); return wfd; }
    int *fds = G(a0);
    fds[0] = rfd;
    fds[1] = wfd;
    return 0;
}

// ---- polling ----

// True when only other guest threads can make fd ready: in-layer pipes and guest FIFOs, not host sockets or
// terminals. Waits on such fds alone take part in deadlock detection.
bool pinguin_fd_guest_only(struct pinguin_proc *p, int fd) {
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return true;
    bool only = f->kind == PINGUIN_FILE_PIPE_READ || f->kind == PINGUIN_FILE_PIPE_WRITE || f->fifo_end;
    pinguin_file_unref(f);
    return only;
}

int pinguin_poll_file(struct pinguin_proc *p, int fd, short events, bool *bad) {
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    *bad = !f;
    if (!f) return 0x20;  // POLLNVAL
    int r = 0;
    if (f->kind == PINGUIN_FILE_PIPE_READ || f->kind == PINGUIN_FILE_PIPE_WRITE) {
        r = pinguin_pipe_poll(f->pipe, f->kind == PINGUIN_FILE_PIPE_WRITE);
    } else if (f->kind == PINGUIN_FILE_PROC) {
        r = 1 | 4;
    } else {
        struct pollfd pfd = {f->host_fd, (short)(events & (POLLIN | POLLOUT | POLLPRI)), 0};
        if (poll(&pfd, 1, 0) > 0) r = pfd.revents;
    }
    pinguin_file_unref(f);
    return r & (events | 0x8 | 0x10 | 0x20);
}

// The host fd behind a guest fd that host poll() can wait on, or -1 (in-layer pipes, /proc files, epoll objects).
int pinguin_fd_host_pollable(struct pinguin_proc *p, int fd) {
    struct pinguin_file *f = pinguin_fd_get(p, fd);
    if (!f) return -1;
    bool pollable = f->kind != PINGUIN_FILE_PIPE_READ && f->kind != PINGUIN_FILE_PIPE_WRITE && f->kind != PINGUIN_FILE_PROC &&
                    f->kind != PINGUIN_FILE_OBJECT;
    int host = pollable ? f->host_fd : -1;
    pinguin_file_unref(f);
    return host;
}

// One pause of a polling wait: up to `ms` (pinguin_poll_slice_ms), ended early when one of the host fds becomes ready,
// so a socket that drains or fills is served at once instead of on the next tick (a frame over the X or RFB socket
// takes dozens of these waits). In-layer pipes and signals are checked again after each pause. After a wake-up that
// the caller did not count as ready (a hang-up it did not ask for, say), the next pause is a plain sleep of 2 ms, so a
// host fd stuck in that state cannot turn the wait into a spin.
void pinguin_poll_pause(struct pollfd *host, int count, bool *woke, int ms) {
    if (count > 0 && !*woke) {
        *woke = poll(host, (nfds_t)count, ms) > 0;
        return;
    }
    *woke = false;
    struct timespec pause = {0, 2 * 1000 * 1000};
    nanosleep(&pause, NULL);
}

// The longest pause of a polling wait (pinguin_poll_pause). What else than its host fds can end the wait (the layer's
// own pipes and objects, a fork's turns, a signal, a fork stopping the process's threads) is checked between pauses.
// Waiting on host fds alone, outside a fork's turns, a pause lasts up to 50 ms, as a futex wait's slices do, so a
// signal or a fork waits no longer than it can already: a thread blocked in poll then wakes 20 times a second instead
// of 500 (an idle X session, its server, window manager and client: 1390 wakeups a second). Otherwise 2 ms. Never past
// the wait's deadline (deadline_ns, CLOCK_MONOTONIC; -1 for none).
int pinguin_poll_slice_ms(pinguin_ctx *ctx, bool host_only, int64_t deadline_ns) {
    struct pinguin_thread *t = ctx->thread;
    if (!host_only || t->in_fork_turn || t->proc->fork_turn || pinguin_proc_borrows_parent(t->proc)) return 2;
    int ms = 50;
    if (deadline_ns >= 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left = (deadline_ns - ((int64_t)now.tv_sec * 1000000000 + now.tv_nsec) + 999999) / 1000000;
        if (left < ms) ms = left < 1 ? 1 : (int)left;
    }
    return ms;
}

struct linux_pollfd { int32_t fd; int16_t events, revents; };

static int64_t deadline_ns(const struct pinguin_linux_timespec *t) {
    if (!t) return -1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + t->tv_sec * 1000000000 + t->tv_nsec;
}

static bool past(int64_t deadline) {
    if (deadline < 0) return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec >= deadline;
}

struct poll_set { struct linux_pollfd *fds; uint64_t count; };

static struct pinguin_fork_reader *poll_readers(struct pinguin_proc *p, void *arg, bool parent_only) {
    struct poll_set *set = arg;
    struct pinguin_fork_reader *list = NULL;
    for (uint64_t i = 0; i < set->count; i++)
        if (set->fds[i].fd >= 0 && (set->fds[i].events & POLLIN)) pinguin_fork_watch(p, set->fds[i].fd, parent_only, &list);
    return list;
}

// A frozen parent's pollfd array can now contain the child's data. Snapshot
// the interests before handoff, without keeping any guest pointer or file.
static void trace_ppoll(struct pinguin_thread *t, const struct linux_pollfd *fds, uint64_t n) {
    struct pinguin_ppoll_trace sample = {.began = t->syscall_began_ns, .total = n};
    struct pinguin_fdtable *table = t->proc->fds;
    for (uint64_t i = 0; i < n && i < 128 && sample.count < 8; i++) {
        int fd = fds[i].fd;
        if (fd < 0 || fd >= PINGUIN_MAX_FDS) continue;
        unsigned events = (uint16_t)fds[i].events;
        if (pthread_mutex_trylock(&table->lock)) return;
        struct pinguin_file *f = table->files[fd];
        if (f && f->unix_peer) {
            sample.watches[sample.count].fd = fd;
            sample.watches[sample.count].events = events;
            sample.watches[sample.count++].serial = f->serial;
        }
        pthread_mutex_unlock(&table->lock);
    }
    if (!sample.count || pthread_mutex_trylock(&t->proc->lock)) return;
    t->ppoll_trace = sample;
    pthread_mutex_unlock(&t->proc->lock);
}

SYS(ppoll) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    struct linux_pollfd *fds = G(a0);
    bool capture = pinguin_ipc_trace;
    int64_t deadline = deadline_ns(G(a2));
    bool guest_only = true;
    for (uint64_t i = 0; i < a1; i++) if (fds[i].fd >= 0 && !pinguin_fd_guest_only(p, fds[i].fd)) guest_only = false;
    struct pollfd host[64];
    int nhost = 0;
    bool host_only = a1 <= 64;
    for (uint64_t i = 0; i < a1 && nhost < 64; i++) {
        int h = fds[i].fd >= 0 ? pinguin_fd_host_pollable(p, fds[i].fd) : -1;
        if (h >= 0) host[nhost++] = (struct pollfd){h, (short)(fds[i].events & (POLLIN | POLLOUT | POLLPRI)), 0};
        else if (fds[i].fd >= 0) host_only = false;
    }
    // The wait works on a copy of the guest's array: its threads give the guest's memory up while they wait.
    struct linux_pollfd few[16], *mine = a1 <= 16 ? few : malloc(a1 * sizeof(*mine));
    if (!mine) return -PINGUIN_ENOMEM;
    memcpy(mine, fds, a1 * sizeof(*mine));
    bool no_wait = a2 && !((struct pinguin_linux_timespec *)G(a2))->tv_sec && !((struct pinguin_linux_timespec *)G(a2))->tv_nsec;
    struct linux_pollfd *guest_fds = fds;
    fds = mine;
    PINGUIN_FORK_WAIT(fork_wait, ctx, NULL);
    struct poll_set set = {fds, a1};
    fork_wait.readers = poll_readers;
    fork_wait.readers_arg = &set;
    bool woke = false, tried = false;
    long result;
    for (;;) {
        int ready = 0;
        for (uint64_t i = 0; i < a1; i++) {
            bool bad;
            fds[i].revents = fds[i].fd < 0 ? 0 : (int16_t)pinguin_poll_file(p, fds[i].fd, fds[i].events, &bad);
            if (fds[i].revents) ready++;
        }
        if (ready || past(deadline) || no_wait) {
            result = ready;
            break;
        }
        if (capture) {
            trace_ppoll(ctx->thread, fds, a1);
            capture = false;
        }
        int r = pinguin_poll_check(ctx, a2 != 0, guest_only, &tried, poll_readers, &set);
        if (r > 0) continue;
        if (r) {
            result = r;
            break;
        }
        pinguin_poll_pause(host, nhost, &woke, pinguin_poll_slice_ms(ctx, host_only && nhost, deadline));
    }
    pinguin_family_hold(ctx->thread);
    if (result >= 0)
        for (uint64_t i = 0; i < a1; i++) guest_fds[i].revents = mine[i].revents;
    if (mine != few) free(mine);
    return result;
}

static struct pinguin_fork_reader *select_readers(struct pinguin_proc *p, void *arg, bool parent_only) {
    const uint64_t *want_in = arg;
    struct pinguin_fork_reader *list = NULL;
    for (int i = 0; i < 1024; i++)
        if ((want_in[i / 64] >> (i % 64)) & 1) pinguin_fork_watch(p, i, parent_only, &list);
    return list;
}

SYS(pselect6) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    int n = (int)a0;
    uint64_t *in = G(a1), *out = G(a2), *ex = G(a3);
    uint64_t want_in[16] = {0}, want_out[16] = {0};
    for (int i = 0; i < n && i < 1024; i++) {
        if (in && (in[i / 64] >> (i % 64) & 1)) want_in[i / 64] |= 1ull << (i % 64);
        if (out && (out[i / 64] >> (i % 64) & 1)) want_out[i / 64] |= 1ull << (i % 64);
    }
    int64_t deadline = deadline_ns(G(a4));
    PINGUIN_FORK_WAIT(fork_wait, ctx, NULL);
    fork_wait.readers = select_readers;
    fork_wait.readers_arg = want_in;
    bool guest_only = true;
    for (int i = 0; i < n && i < 1024; i++)
        if (((want_in[i / 64] | want_out[i / 64]) >> (i % 64) & 1) && !pinguin_fd_guest_only(p, i)) guest_only = false;
    // The guest's sets are written only when the call succeeds: on EINTR (or EBADF) Linux leaves them unchanged,
    // and programs retry with the same sets. Clearing not-ready bits before an interrupted return left xdemineur
    // selecting on nothing once a signal had come in before its X server's events.
    size_t bytes = (size_t)(n < 0 ? 0 : n > 1024 ? 1024 : n + 7) / 8;
    struct pollfd host[64];
    int nhost = 0;
    bool host_only = true;
    for (int i = 0; i < n && i < 1024; i++) {
        bool wi = want_in[i / 64] >> (i % 64) & 1, wo = want_out[i / 64] >> (i % 64) & 1;
        if (!wi && !wo) continue;
        int h = nhost < 64 ? pinguin_fd_host_pollable(p, i) : -1;
        if (h >= 0) host[nhost++] = (struct pollfd){h, (short)((wi ? POLLIN : 0) | (wo ? POLLOUT : 0)), 0};
        else host_only = false;
    }
    const struct pinguin_linux_timespec *t = G(a4);
    bool woke = false, tried = false, no_wait = t && !t->tv_sec && !t->tv_nsec;
    for (;;) {
        int ready = 0;
        uint64_t got_in[16] = {0}, got_out[16] = {0};
        for (int i = 0; i < n && i < 1024; i++) {
            bool bad;
            bool wi = want_in[i / 64] >> (i % 64) & 1, wo = want_out[i / 64] >> (i % 64) & 1;
            if (!wi && !wo) continue;
            int ev = pinguin_poll_file(p, i, (short)((wi ? 1 : 0) | (wo ? 4 : 0)), &bad);
            if (bad) return -PINGUIN_EBADF;
            if (wi && in && (ev & (1 | 0x10))) { got_in[i / 64] |= 1ull << (i % 64); ready++; }
            if (wo && out && (ev & 4)) { got_out[i / 64] |= 1ull << (i % 64); ready++; }
        }
        if (ready || past(deadline) || no_wait) {
            pinguin_family_hold(ctx->thread);
            if (in) memcpy(in, got_in, bytes);
            if (out) memcpy(out, got_out, bytes);
            if (ex) memset(ex, 0, bytes);
            return ready;
        }
        int r = pinguin_poll_check(ctx, a4 != 0, guest_only, &tried, select_readers, want_in);
        if (r > 0) continue;
        if (r) return r;
        pinguin_poll_pause(host, nhost, &woke, pinguin_poll_slice_ms(ctx, host_only && nhost, deadline));
    }
}

SYS(fsync) { UNUSED_ARGS; return 0; }
SYS(sync) { UNUSED_ARGS; return 0; }

SYS(fadvise64) { UNUSED_ARGS; return 0; }

SYS(fallocate) {
    UNUSED_ARGS;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)a0);
    if (!f) return -PINGUIN_EBADF;
    long r = 0;
    if (f->kind == PINGUIN_FILE_HOST && !a1) {
        struct stat st;
        if (!fstat(f->host_fd, &st) && st.st_size < (off_t)(a2 + a3)) r = ftruncate(f->host_fd, (off_t)(a2 + a3)) ? HOSTERR() : 0;
        pinguin_vfs_forget_path(f->guest_path);
    }
    pinguin_file_unref(f);
    return r;
}

SYS(sendfile) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    struct pinguin_file *in = pinguin_fd_get(p, (int)a1);
    struct pinguin_file *out = pinguin_fd_get(p, (int)a0);
    long total = 0;
    if (!in || !out) total = -PINGUIN_EBADF;
    char buf[65536];
    int64_t *offset = G(a2);
    while (total >= 0 && (uint64_t)total < a3) {
        size_t want = a3 - (uint64_t)total < sizeof(buf) ? a3 - (uint64_t)total : sizeof(buf);
        ssize_t n = offset && in->kind == PINGUIN_FILE_HOST ? pread(in->host_fd, buf, want, (off_t)*offset) : file_read(ctx, in, buf, want);
        if (n <= 0) { if (n < 0 && !total) total = n < 0 && offset ? HOSTERR() : n; break; }
        if (offset) *offset += n;
        ssize_t w = file_write(ctx, out, buf, (size_t)n);
        if (w < 0) { if (!total) total = w; break; }
        total += w;
    }
    if (in) pinguin_file_unref(in);
    if (out) pinguin_file_unref(out);
    return total;
}

SYS(copy_file_range) { UNUSED_ARGS; return -PINGUIN_EXDEV; }

// ---- extended attributes ----

// Where a call acts: a host path inside the guest root (symlinks already resolved within it) or a descriptor's host
// fd. The /proc and /dev files the layer makes up have no attributes.
struct xattr_target {
    char path[2 * PINGUIN_PATH_MAX];
    struct pinguin_file *file;
    bool virtual_file, by_fd;
};

static long xattr_open(pinguin_ctx *ctx, uint64_t where, bool by_fd, bool follow, struct xattr_target *t) {
    struct pinguin_proc *p = PROC(ctx);
    t->file = NULL;
    t->by_fd = by_fd;
    t->virtual_file = false;
    if (by_fd) {
        t->file = pinguin_fd_get(p, (int)where);
        if (!t->file) return -PINGUIN_EBADF;
        t->virtual_file = t->file->kind != PINGUIN_FILE_HOST || t->file->host_fd < 0 || t->file->object;
        return 0;
    }
    char abs[PINGUIN_PATH_MAX];
    int r = resolve(ctx, (uint64_t)PINGUIN_AT_FDCWD, where, follow ? PINGUIN_FOLLOW_LAST : 0, abs);
    if (r) return r;
    t->virtual_file = pinguin_vfs_is_special(abs);
    snprintf(t->path, sizeof(t->path), "%s/%s", p->root_path, pinguin_vfs_host_rel(abs));
    return 0;
}

static const char *xattr_path(const struct xattr_target *t) { return t->by_fd ? NULL : t->path; }
static int xattr_fd(const struct xattr_target *t) { return t->by_fd ? t->file->host_fd : -1; }

static long xattr_done(struct xattr_target *t, long r) {
    if (t->file) pinguin_file_unref(t->file);
    return r;
}

// The namespaces Linux knows; the host's own attributes (com.apple.*) stay out of the guest's sight.
static bool linux_xattr_name(const char *name) {
    return !strncmp(name, "user.", 5) || !strncmp(name, "trusted.", 8) || !strncmp(name, "security.", 9) ||
           !strncmp(name, "system.", 7);
}

static long xattr_get(pinguin_ctx *ctx, uint64_t where, bool by_fd, bool follow, const char *name, void *value, size_t size) {
    struct xattr_target t;
    long r = xattr_open(ctx, where, by_fd, follow, &t);
    if (r) return r;
    if (!linux_xattr_name(name)) return xattr_done(&t, -PINGUIN_EOPNOTSUPP);
    if (t.virtual_file) return xattr_done(&t, -PINGUIN_ENODATA);
    ssize_t n = pinguin_host_getxattr(xattr_path(&t), xattr_fd(&t), name, size ? value : NULL, size);
    return xattr_done(&t, n < 0 ? HOSTERR() : n);
}

static long xattr_set(pinguin_ctx *ctx, uint64_t where, bool by_fd, bool follow, const char *name, const void *value,
                      size_t size, int flags) {
    struct xattr_target t;
    long r = xattr_open(ctx, where, by_fd, follow, &t);
    if (r) return r;
    if (!linux_xattr_name(name) || t.virtual_file) return xattr_done(&t, -PINGUIN_EOPNOTSUPP);
    r = pinguin_host_setxattr(xattr_path(&t), xattr_fd(&t), name, value, size, flags) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return xattr_done(&t, r);
}

static long xattr_list(pinguin_ctx *ctx, uint64_t where, bool by_fd, bool follow, char *out, size_t size) {
    struct xattr_target t;
    long r = xattr_open(ctx, where, by_fd, follow, &t);
    if (r) return r;
    if (t.virtual_file) return xattr_done(&t, 0);
    char all[4096];
    ssize_t n = pinguin_host_listxattr(xattr_path(&t), xattr_fd(&t), all, sizeof(all));
    if (n < 0) return xattr_done(&t, HOSTERR());
    size_t len = 0;
    for (ssize_t at = 0; at < n; at += (ssize_t)strlen(all + at) + 1) {
        if (!linux_xattr_name(all + at)) continue;
        size_t k = strlen(all + at) + 1;
        if (size) {
            if (len + k > size) return xattr_done(&t, -PINGUIN_ERANGE);
            memcpy(out + len, all + at, k);
        }
        len += k;
    }
    return xattr_done(&t, (long)len);
}

static long xattr_remove(pinguin_ctx *ctx, uint64_t where, bool by_fd, bool follow, const char *name) {
    struct xattr_target t;
    long r = xattr_open(ctx, where, by_fd, follow, &t);
    if (r) return r;
    if (!linux_xattr_name(name) || t.virtual_file) return xattr_done(&t, -PINGUIN_EOPNOTSUPP);
    r = pinguin_host_removexattr(xattr_path(&t), xattr_fd(&t), name) ? HOSTERR() : 0;
    pinguin_vfs_forget();
    return xattr_done(&t, r);
}

SYS(setxattr) { UNUSED_ARGS; return xattr_set(ctx, a0, false, true, G(a1), G(a2), (size_t)a3, (int)a4); }
SYS(lsetxattr) { UNUSED_ARGS; return xattr_set(ctx, a0, false, false, G(a1), G(a2), (size_t)a3, (int)a4); }
SYS(fsetxattr) { UNUSED_ARGS; return xattr_set(ctx, a0, true, true, G(a1), G(a2), (size_t)a3, (int)a4); }
SYS(getxattr) { UNUSED_ARGS; return xattr_get(ctx, a0, false, true, G(a1), G(a2), (size_t)a3); }
SYS(lgetxattr) { UNUSED_ARGS; return xattr_get(ctx, a0, false, false, G(a1), G(a2), (size_t)a3); }
SYS(fgetxattr) { UNUSED_ARGS; return xattr_get(ctx, a0, true, true, G(a1), G(a2), (size_t)a3); }
SYS(listxattr) { UNUSED_ARGS; return xattr_list(ctx, a0, false, true, G(a1), (size_t)a2); }
SYS(llistxattr) { UNUSED_ARGS; return xattr_list(ctx, a0, false, false, G(a1), (size_t)a2); }
SYS(flistxattr) { UNUSED_ARGS; return xattr_list(ctx, a0, true, true, G(a1), (size_t)a2); }
SYS(removexattr) { UNUSED_ARGS; return xattr_remove(ctx, a0, false, true, G(a1)); }
SYS(lremovexattr) { UNUSED_ARGS; return xattr_remove(ctx, a0, false, false, G(a1)); }
SYS(fremovexattr) { UNUSED_ARGS; return xattr_remove(ctx, a0, true, true, G(a1)); }

void pinguin_sys_init_fs(void) {
    REG(5, setxattr); REG(6, lsetxattr); REG(7, fsetxattr); REG(8, getxattr); REG(9, lgetxattr);
    REG(10, fgetxattr); REG(11, listxattr); REG(12, llistxattr); REG(13, flistxattr); REG(14, removexattr);
    REG(15, lremovexattr); REG(16, fremovexattr);
    REG(56, openat); REG(437, openat2); REG(57, close); REG(63, read); REG(64, write); REG(65, readv); REG(66, writev);
    REG(67, pread64); REG(68, pwrite64); REG(69, preadv); REG(70, pwritev); REG(286, preadv2); REG(287, pwritev2); REG(62, lseek); REG(79, newfstatat); REG(80, fstat); REG(291, statx);
    REG(43, statfs); REG(44, fstatfs); REG(48, faccessat); REG(439, faccessat2); REG(78, readlinkat);
    REG(17, getcwd); REG(49, chdir); REG(50, fchdir); REG(61, getdents64); REG(34, mkdirat); REG(33, mknodat); REG(35, unlinkat);
    REG(276, renameat2); REG(38, renameat); REG(36, symlinkat); REG(37, linkat); REG(46, ftruncate);
    REG(45, truncate); REG(52, fchmod); REG(53, fchmodat); REG(54, fchownat); REG(55, fchown);
    REG(88, utimensat); REG(166, umask); REG(23, dup); REG(24, dup3); REG(25, fcntl); REG(29, ioctl);
    REG(59, pipe2); REG(73, ppoll); REG(72, pselect6); REG(82, fsync); REG(83, fsync); REG(81, sync);
    REG(223, fadvise64); REG(47, fallocate); REG(71, sendfile); REG(285, copy_file_range); REG(279, memfd_create); REG(32, flock);
}
