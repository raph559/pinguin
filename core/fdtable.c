#include "ipc_trace.h"
#include "linux_abi.h"
#include "pipe.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct pinguin_fdtable *pinguin_fdtable_new(void) {
    struct pinguin_fdtable *t = calloc(1, sizeof(*t));
    if (t) pthread_mutex_init(&t->lock, NULL);
    return t;
}

struct pinguin_fdtable *pinguin_fdtable_copy(struct pinguin_fdtable *src) {
    struct pinguin_fdtable *t = pinguin_fdtable_new();
    if (!t) return NULL;
    pthread_mutex_lock(&src->lock);
    for (int i = 0; i < PINGUIN_MAX_FDS; i++) {
        if (src->files[i]) {
            pinguin_file_ref(src->files[i]);
            t->files[i] = src->files[i];
            t->cloexec[i] = src->cloexec[i];
        }
    }
    pthread_mutex_unlock(&src->lock);
    return t;
}

void pinguin_fdtable_release(struct pinguin_fdtable *t) {
    if (!t) return;
    for (int i = 0; i < PINGUIN_MAX_FDS; i++)
        if (t->files[i]) pinguin_file_unref(t->files[i]);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

static void close_files(struct pinguin_fdtable *t, bool all) {
    pthread_mutex_lock(&t->lock);
    for (int i = 0; i < PINGUIN_MAX_FDS; i++) {
        if (t->files[i] && (all || t->cloexec[i])) {
            pinguin_file_unref(t->files[i]);
            t->files[i] = NULL;
            t->cloexec[i] = 0;
        }
    }
    pthread_mutex_unlock(&t->lock);
}

void pinguin_fdtable_close_on_exec(struct pinguin_fdtable *t) { close_files(t, false); }
void pinguin_fdtable_close_all(struct pinguin_fdtable *t) { close_files(t, true); }

struct pinguin_file *pinguin_file_host(int host_fd, int status_flags, const char *guest_path) {
    struct pinguin_file *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    static _Atomic uint64_t next_serial = 1;
    atomic_init(&f->refs, 1);
    atomic_init(&f->read_gen, 0);
    atomic_init(&f->write_gen, 0);
    f->serial = atomic_fetch_add(&next_serial, 1);
    f->kind = PINGUIN_FILE_HOST;
    f->host_fd = host_fd;
    f->status_flags = status_flags;
    f->guest_path = guest_path ? strdup(guest_path) : NULL;
    return f;
}

void pinguin_file_ref(struct pinguin_file *f) {
    atomic_fetch_add(&f->refs, 1);
}

void pinguin_file_unref(struct pinguin_file *f) {
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    if (pinguin_ipc_trace && f->unix_peer) pinguin_ipc_close(f);
    if (f->kind == PINGUIN_FILE_HOST && f->host_fd >= 0) close(f->host_fd);
    if (f->kind == PINGUIN_FILE_PIPE_READ || f->kind == PINGUIN_FILE_PIPE_WRITE) pinguin_pipe_close_end(f->pipe, f->kind == PINGUIN_FILE_PIPE_WRITE);
    if (f->dir) closedir(f->dir);
    if (f->object && f->object_free) f->object_free(f->object);
    if (f->unix_name) pinguin_net_release(f->unix_name);
    if (f->unix_peer) pinguin_net_peer_release(f->unix_peer);
    if (f->fifo_end) pinguin_fifo_release(f->fifo_dev, f->fifo_ino, f->fifo_end);
    if (f->unlink_path) { unlink(f->unlink_path); free(f->unlink_path); }
    free(f->guest_path);
    free(f->synthetic);
    free(f);
}

int pinguin_fd_install(struct pinguin_proc *p, struct pinguin_file *f, int min, bool cloexec) {
    struct pinguin_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    for (int i = min < 0 ? 0 : min; i < PINGUIN_MAX_FDS; i++) {
        if (!t->files[i]) {
            t->files[i] = f;
            t->cloexec[i] = cloexec;
            pthread_mutex_unlock(&t->lock);
            return i;
        }
    }
    pthread_mutex_unlock(&t->lock);
    pinguin_file_unref(f);
    return -PINGUIN_EMFILE;
}

int pinguin_fd_install_at(struct pinguin_proc *p, struct pinguin_file *f, int fd, bool cloexec) {
    if (fd < 0 || fd >= PINGUIN_MAX_FDS) {
        pinguin_file_unref(f);
        return -PINGUIN_EBADF;
    }
    struct pinguin_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct pinguin_file *old = t->files[fd];
    t->files[fd] = f;
    t->cloexec[fd] = cloexec;
    pthread_mutex_unlock(&t->lock);
    if (old) pinguin_file_unref(old);
    return fd;
}

struct pinguin_file *pinguin_fd_get(struct pinguin_proc *p, int fd) {
    if (fd < 0 || fd >= PINGUIN_MAX_FDS) return NULL;
    struct pinguin_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct pinguin_file *f = t->files[fd];
    if (f) pinguin_file_ref(f);
    pthread_mutex_unlock(&t->lock);
    return f;
}

int pinguin_fd_close(struct pinguin_proc *p, int fd) {
    if (fd < 0 || fd >= PINGUIN_MAX_FDS) return -PINGUIN_EBADF;
    struct pinguin_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct pinguin_file *f = t->files[fd];
    t->files[fd] = NULL;
    t->cloexec[fd] = 0;
    pthread_mutex_unlock(&t->lock);
    if (!f) return -PINGUIN_EBADF;
    pinguin_file_unref(f);
    return 0;
}
