#pragma once
#include "proc.h"
#include <dirent.h>
#include <stdatomic.h>

enum pinguin_file_kind { PINGUIN_FILE_HOST, PINGUIN_FILE_PIPE_READ, PINGUIN_FILE_PIPE_WRITE, PINGUIN_FILE_PROC, PINGUIN_FILE_OBJECT };

struct pinguin_pipe;
struct pinguin_unix_name;
struct pinguin_unix_peer;

void pinguin_net_release(struct pinguin_unix_name *n);
void pinguin_net_peer_release(struct pinguin_unix_peer *peer);
void pinguin_net_unlinked(const char *guest_abs);
void *pinguin_eventfd_ref(const struct pinguin_file *f);
void pinguin_eventfd_unref(void *ev);
void pinguin_eventfd_attach(struct pinguin_file *f, void *ev);

struct pinguin_file {
    atomic_int refs;
    enum pinguin_file_kind kind;
    int host_fd;           // PINGUIN_FILE_HOST
    int status_flags;      // Linux O_* status flags (O_APPEND, O_NONBLOCK, access mode)
    struct pinguin_pipe *pipe;  // pipe ends
    char *guest_path;      // path it was opened with, for /proc/self/fd and fchdir
    char *unlink_path;     // host file removed when this file closes (memfd on Darwin, which reopens by path)
    char *synthetic;       // PINGUIN_FILE_PROC content
    size_t synthetic_len;
    bool synthetic_dir;    // synthetic holds directory entry names, one per line
    uint64_t offset;       // PINGUIN_FILE_PROC read position
    DIR *dir;              // directory stream for getdents64, opened on first use
    uint64_t fifo_dev, fifo_ino;
    int fifo_end;          // 1 read, 2 write, 3 both, for FIFOs opened by the guest
    int host_mode;         // S_IFMT of the host fd once known, 0 before
    void *object;          // PINGUIN_FILE_OBJECT state (epoll, eventfd, ...)
    uint8_t sockname[112]; // guest AF_UNIX address a socket was bound to
    uint32_t sockname_len;
    struct pinguin_unix_name *unix_name;  // the guest AF_UNIX name this socket bound
    struct pinguin_unix_peer *unix_peer;  // shared peer sideband for in-layer SCM_RIGHTS objects (e.g. eventfd)
    int unix_side;
    bool unix_packet;
    void (*object_free)(void *object);
    uint64_t serial;       // unique per open file, so an fd number reused for another file can be told apart
    atomic_uint_fast64_t read_gen, write_gen;  // bumped on guest read/write activity to re-arm EPOLLET
    int device;            // PINGUIN_DEVICE_ (devices.h) for the layer's own devices, else 0
};

// Keep sender metadata aligned with packet boundaries even across plain read and write.
long pinguin_unix_packet_io(struct pinguin_file *f, int pid, void *data, size_t len, bool send, int flags);
// For a connected socket whose server has not accepted it yet: the name it connected to, whose listening socket's
// holder answers it (until the accepting process's file holds the other end). NULL otherwise. Only compared.
const struct pinguin_unix_name *pinguin_net_pending_at(const struct pinguin_file *f);

struct pinguin_fdtable {
    pthread_mutex_t lock;
    struct pinguin_file *files[PINGUIN_MAX_FDS];
    uint8_t cloexec[PINGUIN_MAX_FDS];
};

struct pinguin_fdtable *pinguin_fdtable_new(void);
struct pinguin_fdtable *pinguin_fdtable_copy(struct pinguin_fdtable *t);
void pinguin_fdtable_release(struct pinguin_fdtable *t);
void pinguin_fdtable_close_on_exec(struct pinguin_fdtable *t);
void pinguin_fdtable_close_all(struct pinguin_fdtable *t);

struct pinguin_file *pinguin_file_host(int host_fd, int status_flags, const char *guest_path);
void pinguin_file_ref(struct pinguin_file *f);
void pinguin_file_unref(struct pinguin_file *f);

// Installs f at the lowest free fd >= min; takes over the caller's reference. Returns fd or -PINGUIN_EMFILE.
int pinguin_fd_install(struct pinguin_proc *p, struct pinguin_file *f, int min, bool cloexec);
// Installs f at exactly fd, closing what was there. Takes over the reference.
int pinguin_fd_install_at(struct pinguin_proc *p, struct pinguin_file *f, int fd, bool cloexec);
// Returns a new reference, or NULL.
struct pinguin_file *pinguin_fd_get(struct pinguin_proc *p, int fd);
int pinguin_fd_close(struct pinguin_proc *p, int fd);
void pinguin_fifo_release(uint64_t dev, uint64_t ino, int end);
