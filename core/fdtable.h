#pragma once
#include "proc.h"
#include <dirent.h>
#include <stdatomic.h>

enum md_file_kind { MD_FILE_HOST, MD_FILE_PIPE_READ, MD_FILE_PIPE_WRITE, MD_FILE_PROC, MD_FILE_OBJECT };

struct md_pipe;
struct md_unix_name;
struct md_unix_peer;

void md_net_release(struct md_unix_name *n);
void md_net_peer_release(struct md_unix_peer *peer);
void md_net_unlinked(const char *guest_abs);
void *md_eventfd_ref(const struct md_file *f);
void md_eventfd_unref(void *ev);
void md_eventfd_attach(struct md_file *f, void *ev);

struct md_file {
    atomic_int refs;
    enum md_file_kind kind;
    int host_fd;           // MD_FILE_HOST
    int status_flags;      // Linux O_* status flags (O_APPEND, O_NONBLOCK, access mode)
    struct md_pipe *pipe;  // pipe ends
    char *guest_path;      // path it was opened with, for /proc/self/fd and fchdir
    char *unlink_path;     // host file removed when this file closes (memfd on Darwin, which reopens by path)
    char *synthetic;       // MD_FILE_PROC content
    size_t synthetic_len;
    bool synthetic_dir;    // synthetic holds directory entry names, one per line
    uint64_t offset;       // MD_FILE_PROC read position
    DIR *dir;              // directory stream for getdents64, opened on first use
    uint64_t fifo_dev, fifo_ino;
    int fifo_end;          // 1 read, 2 write, 3 both, for FIFOs opened by the guest
    int host_mode;         // S_IFMT of the host fd once known, 0 before
    void *object;          // MD_FILE_OBJECT state (epoll, eventfd, ...)
    uint8_t sockname[112]; // guest AF_UNIX address a socket was bound to
    uint32_t sockname_len;
    struct md_unix_name *unix_name;  // the guest AF_UNIX name this socket bound
    struct md_unix_peer *unix_peer;  // shared peer sideband for in-layer SCM_RIGHTS objects (e.g. eventfd)
    int unix_side;
    void (*object_free)(void *object);
    uint64_t serial;       // unique per open file, so an fd number reused for another file can be told apart
    int device;            // MD_DEVICE_ (devices.h) for the layer's own devices, else 0
};

struct md_fdtable {
    pthread_mutex_t lock;
    struct md_file *files[MD_MAX_FDS];
    uint8_t cloexec[MD_MAX_FDS];
};

struct md_fdtable *md_fdtable_new(void);
struct md_fdtable *md_fdtable_copy(struct md_fdtable *t);
void md_fdtable_release(struct md_fdtable *t);
void md_fdtable_close_on_exec(struct md_fdtable *t);
void md_fdtable_close_all(struct md_fdtable *t);

struct md_file *md_file_host(int host_fd, int status_flags, const char *guest_path);
void md_file_ref(struct md_file *f);
void md_file_unref(struct md_file *f);

// Installs f at the lowest free fd >= min; takes over the caller's reference. Returns fd or -MD_EMFILE.
int md_fd_install(struct md_proc *p, struct md_file *f, int min, bool cloexec);
// Installs f at exactly fd, closing what was there. Takes over the reference.
int md_fd_install_at(struct md_proc *p, struct md_file *f, int fd, bool cloexec);
// Returns a new reference, or NULL.
struct md_file *md_fd_get(struct md_proc *p, int fd);
int md_fd_close(struct md_proc *p, int fd);
void md_fifo_release(uint64_t dev, uint64_t ino, int end);
