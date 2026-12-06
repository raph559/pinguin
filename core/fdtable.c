#include "fdtable.h"
#include "linux_abi.h"
#include "pipe.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct md_fdtable *md_fdtable_new(void) {
    struct md_fdtable *t = calloc(1, sizeof(*t));
    if (t) pthread_mutex_init(&t->lock, NULL);
    return t;
}

struct md_fdtable *md_fdtable_copy(struct md_fdtable *src) {
    struct md_fdtable *t = md_fdtable_new();
    if (!t) return NULL;
    pthread_mutex_lock(&src->lock);
    for (int i = 0; i < MD_MAX_FDS; i++) {
        if (src->files[i]) {
            md_file_ref(src->files[i]);
            t->files[i] = src->files[i];
            t->cloexec[i] = src->cloexec[i];
        }
    }
    pthread_mutex_unlock(&src->lock);
    return t;
}

void md_fdtable_release(struct md_fdtable *t) {
    if (!t) return;
    for (int i = 0; i < MD_MAX_FDS; i++)
        if (t->files[i]) md_file_unref(t->files[i]);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

static void close_files(struct md_fdtable *t, bool all) {
    pthread_mutex_lock(&t->lock);
    for (int i = 0; i < MD_MAX_FDS; i++) {
        if (t->files[i] && (all || t->cloexec[i])) {
            md_file_unref(t->files[i]);
            t->files[i] = NULL;
            t->cloexec[i] = 0;
        }
    }
    pthread_mutex_unlock(&t->lock);
}

void md_fdtable_close_on_exec(struct md_fdtable *t) { close_files(t, false); }
void md_fdtable_close_all(struct md_fdtable *t) { close_files(t, true); }

struct md_file *md_file_host(int host_fd, int status_flags, const char *guest_path) {
    struct md_file *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    static _Atomic uint64_t next_serial = 1;
    atomic_init(&f->refs, 1);
    f->serial = atomic_fetch_add(&next_serial, 1);
    f->kind = MD_FILE_HOST;
    f->host_fd = host_fd;
    f->status_flags = status_flags;
    f->guest_path = guest_path ? strdup(guest_path) : NULL;
    return f;
}

void md_file_ref(struct md_file *f) {
    atomic_fetch_add(&f->refs, 1);
}

void md_file_unref(struct md_file *f) {
    if (atomic_fetch_sub(&f->refs, 1) != 1) return;
    if (f->kind == MD_FILE_HOST && f->host_fd >= 0) close(f->host_fd);
    if (f->kind == MD_FILE_PIPE_READ || f->kind == MD_FILE_PIPE_WRITE) md_pipe_close_end(f->pipe, f->kind == MD_FILE_PIPE_WRITE);
    if (f->dir) closedir(f->dir);
    if (f->object && f->object_free) f->object_free(f->object);
    if (f->unix_name) md_net_release(f->unix_name);
    if (f->unix_peer) md_net_peer_release(f->unix_peer);
    if (f->fifo_end) md_fifo_release(f->fifo_dev, f->fifo_ino, f->fifo_end);
    if (f->unlink_path) { unlink(f->unlink_path); free(f->unlink_path); }
    free(f->guest_path);
    free(f->synthetic);
    free(f);
}

int md_fd_install(struct md_proc *p, struct md_file *f, int min, bool cloexec) {
    struct md_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    for (int i = min < 0 ? 0 : min; i < MD_MAX_FDS; i++) {
        if (!t->files[i]) {
            t->files[i] = f;
            t->cloexec[i] = cloexec;
            pthread_mutex_unlock(&t->lock);
            return i;
        }
    }
    pthread_mutex_unlock(&t->lock);
    md_file_unref(f);
    return -MD_EMFILE;
}

int md_fd_install_at(struct md_proc *p, struct md_file *f, int fd, bool cloexec) {
    if (fd < 0 || fd >= MD_MAX_FDS) {
        md_file_unref(f);
        return -MD_EBADF;
    }
    struct md_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct md_file *old = t->files[fd];
    t->files[fd] = f;
    t->cloexec[fd] = cloexec;
    pthread_mutex_unlock(&t->lock);
    if (old) md_file_unref(old);
    return fd;
}

struct md_file *md_fd_get(struct md_proc *p, int fd) {
    if (fd < 0 || fd >= MD_MAX_FDS) return NULL;
    struct md_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct md_file *f = t->files[fd];
    if (f) md_file_ref(f);
    pthread_mutex_unlock(&t->lock);
    return f;
}

int md_fd_close(struct md_proc *p, int fd) {
    if (fd < 0 || fd >= MD_MAX_FDS) return -MD_EBADF;
    struct md_fdtable *t = p->fds;
    pthread_mutex_lock(&t->lock);
    struct md_file *f = t->files[fd];
    t->files[fd] = NULL;
    t->cloexec[fd] = 0;
    pthread_mutex_unlock(&t->lock);
    if (!f) return -MD_EBADF;
    md_file_unref(f);
    return 0;
}
