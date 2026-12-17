#define _GNU_SOURCE
#include "ipc_trace.h"
#include "x11_trace.h"
#include "x11_modes.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "pinguin_signal.h"
#include "syscall.h"
#include "vfs.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))
#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

long pinguin_wait_readable(struct pinguin_file *f);
long pinguin_wait_writable(struct pinguin_file *f);

enum { L_AF_UNIX = 1, L_AF_INET = 2, L_AF_INET6 = 10, L_AF_NETLINK = 16 };
enum { L_SOCK_CLOEXEC = 0x80000, L_SOCK_NONBLOCK = 0x800 };

// ---- AF_UNIX names ----
// Every guest process runs in this host process, so guest AF_UNIX names live in this table instead of in host
// socket files: iOS container paths do not fit in sun_path. A bound stream socket's host fd is the read end of a
// notifier pair holding one byte per connection that waits for accept. Each connection is a host socketpair.

struct unix_cmsg_batch {
    struct unix_cmsg_batch *next;
    atomic_uint refs;
    int count, pid;
    struct {
        void *event;
        uint64_t peer_id;
        int side;
    } rights[];
};

bool pinguin_ipc_trace;
struct ipc_stats {
    struct {
        atomic_uint_fast64_t received, sent;
        atomic_int reader, writer;
        atomic_bool fault, closed, shutdown;
    } side[2];
    struct x11_trace x11;
};

struct pinguin_unix_peer {
    struct ipc_stats *stats;
    struct x11_modes *modes;  // a guest's connection to the X server (x11_modes.c), under lock
    int refs;
    uint64_t id;
    struct pinguin_unix_peer *next;
    pthread_mutex_t lock;
    bool packet;
    atomic_bool passcred[2];
    struct unix_cmsg_batch *head[2], *tail[2];
    // Under names_lock: the name whose accept queue holds side 1, from connect until the accepting process's file
    // holds it. Meanwhile no file anywhere has that end (pinguin_net_pending_at).
    struct pinguin_unix_name *queued_at;
};

// SCM_RIGHTS can send a socket through itself. Keep only a weak ID in queued messages so
// circular transfers cannot keep peers and their queues alive after both ends close.
static pthread_mutex_t peers_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pinguin_unix_peer *peers;
static uint64_t next_peer;

static struct pinguin_unix_peer *unix_peer_new(void) {
    struct pinguin_unix_peer *peer = calloc(1, sizeof(*peer));
    if (!peer) return NULL;
    if (pinguin_ipc_trace) peer->stats = calloc(1, sizeof(*peer->stats));
    peer->refs = 2;
    pthread_mutex_init(&peer->lock, NULL);
    pthread_mutex_lock(&peers_lock);
    peer->id = ++next_peer;
    peer->next = peers;
    peers = peer;
    pthread_mutex_unlock(&peers_lock);
    return peer;
}

static struct pinguin_unix_peer *peer_from_id(uint64_t id) {
    pthread_mutex_lock(&peers_lock);
    struct pinguin_unix_peer *peer = peers;
    while (peer && peer->id != id) peer = peer->next;
    if (peer) peer->refs++;
    pthread_mutex_unlock(&peers_lock);
    return peer;
}

static void cmsg_batch_free(struct unix_cmsg_batch *b) {
    if (!b || atomic_fetch_sub(&b->refs, 1) != 1) return;
    for (int i = 0; i < b->count; i++) pinguin_eventfd_unref(b->rights[i].event);
    free(b);
}

void pinguin_net_peer_release(struct pinguin_unix_peer *peer) {
    if (!peer) return;
    pthread_mutex_lock(&peers_lock);
    if (--peer->refs) { pthread_mutex_unlock(&peers_lock); return; }
    struct pinguin_unix_peer **link = &peers;
    while (*link != peer) link = &(*link)->next;
    *link = peer->next;
    pthread_mutex_unlock(&peers_lock);
    for (int s = 0; s < 2; s++) {
        for (struct unix_cmsg_batch *b = peer->head[s]; b;) {
            struct unix_cmsg_batch *next = b->next;
            cmsg_batch_free(b);
            b = next;
        }
    }
    pthread_mutex_destroy(&peer->lock);
    free(peer->stats);
    pinguin_x11_modes_free(peer->modes);
    free(peer);
}

static void unix_peer_push_locked(struct pinguin_unix_peer *peer, int side, struct unix_cmsg_batch *b) {
    b->next = NULL;
    if (peer->tail[side]) peer->tail[side]->next = b;
    else peer->head[side] = b;
    peer->tail[side] = b;
}

static void unix_peer_cancel(struct pinguin_unix_peer *peer, int side, struct unix_cmsg_batch *b) {
    pthread_mutex_lock(&peer->lock);
    struct unix_cmsg_batch *prev = NULL, *cur = peer->head[side];
    while (cur && cur != b) { prev = cur; cur = cur->next; }
    if (cur == b) {
        if (prev) prev->next = cur->next;
        else peer->head[side] = cur->next;
        if (peer->tail[side] == cur) peer->tail[side] = prev;
        pthread_mutex_unlock(&peer->lock);
        cmsg_batch_free(b);
        return;
    }
    pthread_mutex_unlock(&peer->lock);
}

static struct unix_cmsg_batch *unix_peer_pop_locked(struct pinguin_unix_peer *peer, int side, bool peek) {
    struct unix_cmsg_batch *b = peer->head[side];
    if (b && peek) atomic_fetch_add(&b->refs, 1);
    else if (b) {
        peer->head[side] = b->next;
        if (!peer->head[side]) peer->tail[side] = NULL;
        b->next = NULL;
    }
    return b;
}

struct unix_queued { int fd; struct pinguin_unix_peer *peer; };

// A name the host serves (pinguin_native_serve_unix): each guest connect gets a socketpair, and accept the other end.
struct unix_host_listener {
    void (*accept)(int fd, void *arg);
    void *arg;
    int calls;  // accept calls under way, which pinguin_native_stop_unix waits for
};

struct pinguin_unix_name {
    struct pinguin_unix_name *next;
    char key[PINGUIN_PATH_MAX + 1];  // '\0' + bytes for an abstract name, else the resolved guest path
    size_t key_len;             // 0 once the path was unlinked
    int type;                   // host SOCK_STREAM or SOCK_DGRAM
    int notify;                 // stream: write end of the notifier
    int dgram;                  // dgram: an end that sends to the bound socket
    struct unix_queued *queue;  // stream: host ends of connections waiting for accept
    size_t count, cap;
    uint8_t name[112];          // guest address, for getsockname on accepted sockets
    uint32_t name_len;
    struct unix_host_listener *host;  // served by the host: no guest socket, no file at the path
};

static pthread_mutex_t names_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t host_calls_done = PTHREAD_COND_INITIALIZER;
static struct pinguin_unix_name *names;

static struct pinguin_unix_name *find_name_locked(const char *key, size_t len) {
    for (struct pinguin_unix_name *n = names; n; n = n->next)
        if (n->key_len == len && !memcmp(n->key, key, len)) return n;
    return NULL;
}

static int unix_key(struct pinguin_proc *p, const void *addr, uint32_t len, char key[PINGUIN_PATH_MAX + 1], size_t *key_len) {
    if (len <= 2) return -PINGUIN_EINVAL;
    const char *sun_path = (const char *)addr + 2;
    size_t n = len - 2 > 108 ? 108 : len - 2;
    if (sun_path[0] == '\0') {
        memcpy(key, sun_path, n);
        *key_len = n;
        return 0;
    }
    char path[109];
    size_t plen = strnlen(sun_path, n);
    memcpy(path, sun_path, plen);
    path[plen] = '\0';
    int r = pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, path, 0, key);
    if (r) return r;
    *key_len = strlen(key);
    return 0;
}

static void socket_host_flags(int fd, bool nonblock) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, nonblock ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
}

// Puts `fd` in place of f's host socket, keeping the guest's flags.
static void replace_host_fd(struct pinguin_file *f, int fd) {
    dup2(fd, f->host_fd);
    close(fd);
    socket_host_flags(f->host_fd, f->status_flags & PINGUIN_O_NONBLOCK);
}

static int host_type(int fd) {
    int type = SOCK_STREAM;
    socklen_t len = sizeof(type);
    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len);
    return type;
}

void pinguin_net_release(struct pinguin_unix_name *n) {
    pthread_mutex_lock(&names_lock);
    for (struct pinguin_unix_name **link = &names; *link; link = &(*link)->next)
        if (*link == n) { *link = n->next; break; }
    for (size_t i = 0; i < n->count; i++)
        if (n->queue[i].peer) n->queue[i].peer->queued_at = NULL;
    pthread_mutex_unlock(&names_lock);
    if (n->notify >= 0) close(n->notify);
    if (n->dgram >= 0) close(n->dgram);
    for (size_t i = 0; i < n->count; i++) {
        close(n->queue[i].fd);
        pinguin_net_peer_release(n->queue[i].peer);
    }
    free(n->queue);
    free(n);
}

const struct pinguin_unix_name *pinguin_net_pending_at(const struct pinguin_file *f) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    if (!peer || f->unix_side != 0) return NULL;
    pthread_mutex_lock(&names_lock);
    const struct pinguin_unix_name *n = peer->queued_at;
    pthread_mutex_unlock(&names_lock);
    return n;
}

void pinguin_net_unlinked(const char *abs) {
    pthread_mutex_lock(&names_lock);
    struct pinguin_unix_name *n = find_name_locked(abs, strlen(abs));
    if (n && !n->host) n->key_len = 0;  // a name the host serves has no file to unlink
    pthread_mutex_unlock(&names_lock);
}

// Queues one end of a new connection for accept; the other end goes to *out.
static long queue_connection_locked(struct pinguin_unix_name *n, int *out, struct pinguin_unix_peer **peer_out) {
    if (n->count == n->cap) {
        size_t cap = n->cap ? 2 * n->cap : 16;
        struct unix_queued *queue = realloc(n->queue, cap * sizeof(*queue));
        if (!queue) return -PINGUIN_ENOMEM;
        n->queue = queue;
        n->cap = cap;
    }
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return HOSTERR();
    // Darwin's AF_UNIX stream buffers are a few KiB: a frame from an X client or the X server's RFB output (most of
    // a megabyte) then needs dozens of waits for the reader. Larger buffers let each side move a frame in a few
    // writes; Linux caps the request at its own maximum.
    for (int i = 0; i < 2; i++) {
        int size = 1 << 20;
        setsockopt(pair[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        setsockopt(pair[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    struct pinguin_unix_peer *peer = peer_out ? unix_peer_new() : NULL;
    // A guest's connection to the X server: the RandR modes it reads are those of the screen's size (x11_modes.c).
    // Set before the listener can accept the socket; the app's own connections never come here.
    if (peer) {
        size_t off = n->key[0] == 0;
        const char path[] = "/tmp/.X11-unix/X0";
        if (n->key_len == off + sizeof(path) - 1 && !memcmp(n->key + off, path, sizeof(path) - 1))
            peer->modes = pinguin_x11_modes_new();
    }
    // Publish the trace identity before the listener can accept the socket.
    if (peer && peer->stats) {
        size_t off = n->key[0] == 0;
        const char path[] = "/tmp/.X11-unix/X0";
        if (n->key_len == off + sizeof(path) - 1 && !memcmp(n->key + off, path, sizeof(path) - 1)) {
            pinguin_ctx *ctx = pinguin_current_ctx();
            // The guest name table serializes connects. Host observers never enter this path.
            if (ctx && PROC(ctx)->x11_connections < 8) {
                PROC(ctx)->x11_connections++;
                peer->stats->x11 = (struct x11_trace){.client = PROC(ctx)->pid, .need = 12};
            }
        }
    }
    // The notifier is non-blocking: a full backlog refuses the connection.
    if (write(n->notify, "c", 1) != 1) {
        close(pair[0]);
        close(pair[1]);
        if (peer) { pinguin_net_peer_release(peer); pinguin_net_peer_release(peer); }
        return -PINGUIN_ECONNREFUSED;
    }
    socket_host_flags(pair[1], false);
    n->queue[n->count++] = (struct unix_queued){pair[1], peer};
    if (peer) peer->queued_at = n;
    *out = pair[0];
    if (peer_out) *peer_out = peer;
    return 0;
}

// A connection to a name the host serves: the guest's end in *out, the host's in *host_end for host->accept, which
// the caller makes after dropping names_lock (calls counted, for pinguin_native_stop_unix).
static long host_connection_locked(struct pinguin_unix_name *n, int *out, int *host_end, struct unix_host_listener **host) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return HOSTERR();
    for (int i = 0; i < 2; i++) {
        int size = 1 << 20;  // as for guest names (queue_connection_locked)
        setsockopt(pair[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        setsockopt(pair[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    socket_host_flags(pair[1], false);
    *out = pair[0];
    *host_end = pair[1];
    *host = n->host;
    n->host->calls++;
    return 0;
}

static long unix_bind(pinguin_ctx *ctx, struct pinguin_file *f, const void *addr, uint32_t len) {
    if (f->unix_name) return -PINGUIN_EINVAL;
    struct pinguin_unix_name *n = calloc(1, sizeof(*n));
    if (!n) return -PINGUIN_ENOMEM;
    long r = unix_key(PROC(ctx), addr, len, n->key, &n->key_len);
    if (r) { free(n); return r; }
    n->notify = n->dgram = -1;
    n->type = host_type(f->host_fd) == SOCK_DGRAM ? SOCK_DGRAM : SOCK_STREAM;
    n->name_len = len < sizeof(n->name) ? len : (uint32_t)sizeof(n->name);
    memcpy(n->name, addr, n->name_len);
    int pair[2];
    pthread_mutex_lock(&names_lock);
    if (find_name_locked(n->key, n->key_len)) r = -PINGUIN_EADDRINUSE;
    else if (n->key[0] != '\0') {
        // Linux leaves a file at a bound path, and bind fails while one exists.
        int fd = openat(PROC(ctx)->root_fd, pinguin_vfs_host_rel(n->key), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                        0777 & ~PROC(ctx)->umask);
        if (fd < 0) r = errno == EEXIST ? -PINGUIN_EADDRINUSE : HOSTERR();
        else { close(fd); pinguin_vfs_forget(); }
    }
    if (!r && socketpair(AF_UNIX, n->type, 0, pair)) r = HOSTERR();
    if (!r) {
        if (n->type == SOCK_DGRAM) n->dgram = pair[1];
        else n->notify = pair[1];
        socket_host_flags(pair[1], true);
        replace_host_fd(f, pair[0]);
        n->next = names;
        names = n;
        f->unix_name = n;
    }
    pthread_mutex_unlock(&names_lock);
    if (r) free(n);
    return r;
}

static long unix_connect(pinguin_ctx *ctx, struct pinguin_file *f, const void *addr, uint32_t len) {
    char key[PINGUIN_PATH_MAX + 1];
    size_t key_len;
    long r = unix_key(PROC(ctx), addr, len, key, &key_len);
    if (r) return r;
    bool dgram = host_type(f->host_fd) == SOCK_DGRAM;
    int fd = -1;
    struct pinguin_unix_peer *peer = NULL;
    pthread_mutex_lock(&names_lock);
    struct pinguin_unix_name *n = find_name_locked(key, key_len);
    struct unix_host_listener *host = NULL;
    int host_end = -1;
    if (!n) r = key[0] && faccessat(PROC(ctx)->root_fd, pinguin_vfs_host_rel(key), F_OK, 0) ? -PINGUIN_ENOENT : -PINGUIN_ECONNREFUSED;
    else if ((n->type == SOCK_DGRAM) != dgram) r = -91;  // EPROTOTYPE
    else if (dgram) r = (fd = dup(n->dgram)) < 0 ? HOSTERR() : 0;
    else if (n->host) r = host_connection_locked(n, &fd, &host_end, &host);
    else r = queue_connection_locked(n, &fd, &peer);
    pthread_mutex_unlock(&names_lock);
    if (host) {
        host->accept(host_end, host->arg);
        pthread_mutex_lock(&names_lock);
        if (--host->calls == 0) pthread_cond_broadcast(&host_calls_done);
        pthread_mutex_unlock(&names_lock);
    }
    if (!r) {
        replace_host_fd(f, fd);
        if (f->unix_peer) pinguin_net_peer_release(f->unix_peer);
        f->unix_peer = peer;
        f->unix_side = 0;
    }
    return r;
}

// A host fd that sends to the datagram socket bound at a guest address, or -1 with *r set.
static int unix_dgram_target(pinguin_ctx *ctx, const void *addr, uint32_t len, long *r) {
    char key[PINGUIN_PATH_MAX + 1];
    size_t key_len;
    *r = unix_key(PROC(ctx), addr, len, key, &key_len);
    if (*r) return -1;
    pthread_mutex_lock(&names_lock);
    struct pinguin_unix_name *n = find_name_locked(key, key_len);
    int fd = n && n->type == SOCK_DGRAM ? dup(n->dgram) : -1;
    pthread_mutex_unlock(&names_lock);
    if (fd < 0) *r = n ? -91 : -PINGUIN_ECONNREFUSED;
    return fd;
}

static long install_socket(pinguin_ctx *ctx, int fd, uint64_t flags);

static long unix_accept(pinguin_ctx *ctx, struct pinguin_file *f, uint64_t addr, uint64_t lenp, uint64_t flags) {
    struct pinguin_unix_name *n = f->unix_name;
    if (n->type == SOCK_DGRAM) return -PINGUIN_EOPNOTSUPP;
    for (;;) {
        long r = pinguin_wait_readable(f);
        if (r) return r;
        char byte;
        ssize_t got = recv(f->host_fd, &byte, 1, MSG_DONTWAIT);
        if (got == 1) break;
        if (got < 0 && errno != EAGAIN && errno != EINTR) return HOSTERR();
        if (f->status_flags & PINGUIN_O_NONBLOCK) return -PINGUIN_EAGAIN;
    }
    pthread_mutex_lock(&names_lock);
    struct unix_queued qc = n->count ? n->queue[0] : (struct unix_queued){-1, NULL};
    if (n->count) memmove(n->queue, n->queue + 1, --n->count * sizeof(*n->queue));
    pthread_mutex_unlock(&names_lock);
    if (qc.fd < 0) return -PINGUIN_EAGAIN;
    long r = install_socket(ctx, qc.fd, flags);
    struct pinguin_file *accepted = r < 0 ? NULL : pinguin_fd_get(PROC(ctx), (int)r);
    if (accepted) {
        memcpy(accepted->sockname, n->name, n->name_len);
        accepted->sockname_len = n->name_len;
        accepted->unix_peer = qc.peer;
        accepted->unix_side = 1;
        pinguin_file_unref(accepted);
    }
    // A file of this process holds the end now (or none will): the connection is no longer pending at the name.
    pthread_mutex_lock(&names_lock);
    if (qc.peer) qc.peer->queued_at = NULL;
    pthread_mutex_unlock(&names_lock);
    if (!accepted) pinguin_net_peer_release(qc.peer);
    if (r < 0) return r;
    if (addr && lenp) {
        uint32_t *plen = G(lenp);
        if (*plen >= 2) *(uint16_t *)G(addr) = L_AF_UNIX;
        *plen = 2;
    }
    return r;
}

int pinguin_native_connect_unix(const char *guest_path) {
    int fd = -1;
    pthread_mutex_lock(&names_lock);
    struct pinguin_unix_name *n = find_name_locked(guest_path, strlen(guest_path));
    long r = !n || n->type == SOCK_DGRAM || n->host ? -PINGUIN_ECONNREFUSED : queue_connection_locked(n, &fd, NULL);
    pthread_mutex_unlock(&names_lock);
    if (r) { errno = ECONNREFUSED; return -1; }
    socket_host_flags(fd, false);
    return fd;
}

int pinguin_native_serve_unix(const char *guest_path, void (*accept)(int fd, void *arg), void *arg) {
    size_t len = guest_path ? strlen(guest_path) : 0;
    if (!accept || !len || guest_path[0] != '/' || len > PINGUIN_PATH_MAX) { errno = EINVAL; return -1; }
    struct pinguin_unix_name *n = calloc(1, sizeof(*n));
    struct unix_host_listener *host = calloc(1, sizeof(*host));
    if (!n || !host) { free(n); free(host); errno = ENOMEM; return -1; }
    memcpy(n->key, guest_path, len);
    n->key_len = len;
    n->type = SOCK_STREAM;
    n->notify = n->dgram = -1;
    *(uint16_t *)n->name = L_AF_UNIX;
    size_t shown = len < sizeof(n->name) - 3 ? len : sizeof(n->name) - 3;
    memcpy(n->name + 2, guest_path, shown);
    n->name_len = (uint32_t)(2 + shown + 1);
    host->accept = accept;
    host->arg = arg;
    n->host = host;
    pthread_mutex_lock(&names_lock);
    bool taken = find_name_locked(n->key, n->key_len) != NULL;
    if (!taken) {
        n->next = names;
        names = n;
    }
    pthread_mutex_unlock(&names_lock);
    if (taken) { free(n); free(host); errno = EADDRINUSE; return -1; }
    return 0;
}

void pinguin_native_stop_unix(const char *guest_path) {
    size_t len = guest_path ? strlen(guest_path) : 0;
    struct pinguin_unix_name *found = NULL;
    pthread_mutex_lock(&names_lock);
    for (struct pinguin_unix_name **link = &names; *link; link = &(*link)->next) {
        struct pinguin_unix_name *n = *link;
        if (!n->host || n->key_len != len || memcmp(n->key, guest_path, len)) continue;
        *link = n->next;
        found = n;
        break;
    }
    while (found && found->host->calls) pthread_cond_wait(&host_calls_done, &names_lock);
    pthread_mutex_unlock(&names_lock);
    if (found) { free(found->host); free(found); }
}

// ---- address conversion ----

static int to_host(struct pinguin_proc *p, const void *addr, uint32_t len, struct sockaddr_storage *out, socklen_t *out_len) {
    if (len < 2) return -PINGUIN_EINVAL;
    uint16_t family = *(const uint16_t *)addr;
    memset(out, 0, sizeof(*out));
    switch (family) {
    case L_AF_INET: {
        if (len < 16) return -PINGUIN_EINVAL;
        struct sockaddr_in *in = (struct sockaddr_in *)out;
        in->sin_family = AF_INET;
        memcpy(&in->sin_port, (const char *)addr + 2, 2);
        memcpy(&in->sin_addr, (const char *)addr + 4, 4);
        *out_len = sizeof(*in);
        break;
    }
    case L_AF_INET6: {
        if (len < 28) return -PINGUIN_EINVAL;
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)out;
        in6->sin6_family = AF_INET6;
        memcpy(&in6->sin6_port, (const char *)addr + 2, 2);
        memcpy(&in6->sin6_flowinfo, (const char *)addr + 4, 4);
        memcpy(&in6->sin6_addr, (const char *)addr + 8, 16);
        memcpy(&in6->sin6_scope_id, (const char *)addr + 24, 4);
        *out_len = sizeof(*in6);
        break;
    }
    default:
        return -PINGUIN_EAFNOSUPPORT;
    }
#ifdef __APPLE__
    ((struct sockaddr *)out)->sa_len = (uint8_t)*out_len;
#endif
    return 0;
}

static uint32_t to_linux(const struct sockaddr *host, socklen_t len, void *out, uint32_t cap) {
    uint8_t buf[128] = {0};
    uint32_t n = 2;
    switch (host->sa_family) {
    case AF_INET: {
        const struct sockaddr_in *in = (const void *)host;
        *(uint16_t *)buf = L_AF_INET;
        memcpy(buf + 2, &in->sin_port, 2);
        memcpy(buf + 4, &in->sin_addr, 4);
        n = 16;
        break;
    }
    case AF_INET6: {
        const struct sockaddr_in6 *in6 = (const void *)host;
        *(uint16_t *)buf = L_AF_INET6;
        memcpy(buf + 2, &in6->sin6_port, 2);
        memcpy(buf + 4, &in6->sin6_flowinfo, 4);
        memcpy(buf + 8, &in6->sin6_addr, 16);
        memcpy(buf + 24, &in6->sin6_scope_id, 4);
        n = 28;
        break;
    }
    default:
        *(uint16_t *)buf = L_AF_UNIX;  // the guest name of a peer is not tracked
        (void)len;
    }
    memcpy(out, buf, n < cap ? n : cap);
    return n;
}

static void set_linux_addr(struct pinguin_file *f, const struct sockaddr *host, socklen_t len, uint64_t addr, uint64_t lenp) {
    if (!addr || !lenp) return;
    uint32_t *plen = G(lenp);
    uint32_t n;
    if (host->sa_family == AF_UNIX && f && f->sockname_len) {
        n = f->sockname_len;
        memcpy(G(addr), f->sockname, n < *plen ? n : *plen);
    } else {
        n = to_linux(host, len, G(addr), *plen);
    }
    *plen = n;
}

// ---- sockets ----

static long install_socket(pinguin_ctx *ctx, int fd, uint64_t flags) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    bool nonblock = flags & L_SOCK_NONBLOCK;
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct pinguin_file *f = pinguin_file_host(fd, 2 | (nonblock ? PINGUIN_O_NONBLOCK : 0), NULL);
    if (!f) { close(fd); return -PINGUIN_ENOMEM; }
    f->host_mode = S_IFSOCK;
    return pinguin_fd_install(PROC(ctx), f, 0, flags & L_SOCK_CLOEXEC);
}

static int host_family(uint64_t family) {
    return family == L_AF_UNIX ? AF_UNIX : family == L_AF_INET ? AF_INET : family == L_AF_INET6 ? AF_INET6 : -1;
}

// Darwin has no AF_UNIX SOCK_SEQPACKET: a datagram socket keeps message boundaries, though not the end-of-file a
// closed peer gives. PINGUIN_EMULATE_SEQPACKET=1 selects the same on a Linux host, for tests.
static int host_type_of(int family, uint64_t guest_type) {
    int type = (int)guest_type & 0xf;
#ifdef __APPLE__
    bool emulate = true;
#else
    static int env = -1;
    if (env < 0) env = getenv("PINGUIN_EMULATE_SEQPACKET") != NULL;
    bool emulate = env;
#endif
    return family == AF_UNIX && type == 5 && emulate ? SOCK_DGRAM : type;
}

// Netlink's kernel device events (NETLINK_KOBJECT_UEVENT), which udev monitors read. Nothing is ever plugged in here,
// so the socket never has an event: an unbound host datagram socket, never readable, that answers bind and
// getsockname with a netlink address. Without it libudev made no monitor, and SDL's HIDAPI and libusb, which need one,
// failed to start and were started again many times a second (Steam's controller thread: 14% of a core).
static long uevent_socket(pinguin_ctx *ctx, uint64_t type) {
    if ((type & 0xf) != 2 && (type & 0xf) != 3) return -94;  // ESOCKTNOSUPPORT: only SOCK_DGRAM and SOCK_RAW
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return HOSTERR();
    long r = install_socket(ctx, fd, type);
    if (r < 0) return r;
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)r);
    if (f) {
        memset(f->sockname, 0, 12);  // struct sockaddr_nl: family, pad, port id, groups
        *(uint16_t *)f->sockname = L_AF_NETLINK;
        f->sockname_len = 12;
        pinguin_file_unref(f);
    }
    return r;
}

static bool is_uevent_socket(const struct pinguin_file *f) {
    return f->sockname_len == 12 && *(const uint16_t *)f->sockname == L_AF_NETLINK;
}

SYS(socket) {
    UNUSED_ARGS;
    if (a0 == L_AF_NETLINK && a2 == 15) return uevent_socket(ctx, a1);
    int family = host_family(a0);
    if (family < 0) return -PINGUIN_EAFNOSUPPORT;
    int fd = socket(family, host_type_of(family, a1), (int)a2);
    if (fd < 0) return HOSTERR();
    return install_socket(ctx, fd, a1);
}

SYS(socketpair) {
    UNUSED_ARGS;
    if (a0 != L_AF_UNIX) return -PINGUIN_EOPNOTSUPP;
    int fds[2];
    if (socketpair(AF_UNIX, host_type_of(AF_UNIX, a1), 0, fds)) return HOSTERR();
    long r0 = install_socket(ctx, fds[0], a1);
    if (r0 < 0) { close(fds[1]); return r0; }
    long r1 = install_socket(ctx, fds[1], a1);
    if (r1 < 0) { pinguin_fd_close(PROC(ctx), (int)r0); return r1; }
    struct pinguin_unix_peer *peer = unix_peer_new();
    if (peer) {
        peer->packet = (a1 & 15) == 2 || (a1 & 15) == 5;
        struct pinguin_file *f0 = pinguin_fd_get(PROC(ctx), (int)r0), *f1 = pinguin_fd_get(PROC(ctx), (int)r1);
        if (f0 && f1) {
            f0->unix_peer = peer; f0->unix_side = 0;
            f1->unix_peer = peer; f1->unix_side = 1;
            f0->unix_packet = f1->unix_packet = peer->packet;
        } else {
            pinguin_net_peer_release(peer);
            pinguin_net_peer_release(peer);
        }
        if (f0) pinguin_file_unref(f0);
        if (f1) pinguin_file_unref(f1);
    }
    int *out = G(a3);
    out[0] = (int)r0;
    out[1] = (int)r1;
    return 0;
}

static struct pinguin_file *sock(pinguin_ctx *ctx, uint64_t fd, long *err) {
    struct pinguin_file *f = pinguin_fd_get(PROC(ctx), (int)fd);
    *err = !f ? -PINGUIN_EBADF : f->kind != PINGUIN_FILE_HOST ? -PINGUIN_ENOTSOCK : 0;
    if (*err && f) { pinguin_file_unref(f); f = NULL; }
    return f;
}

SYS(bind) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    if (is_uevent_socket(f)) {
        const uint8_t *nl = G(a1);
        if (a2 < 12 || *(const uint16_t *)nl != L_AF_NETLINK) {
            r = -PINGUIN_EINVAL;
        } else {
            memcpy(f->sockname + 4, nl + 4, 8);
            uint32_t port = PROC(ctx)->pid;  // port id 0: the kernel gives the process id
            if (!*(const uint32_t *)(nl + 4)) memcpy(f->sockname + 4, &port, 4);
        }
    } else if (a2 >= 2 && *(const uint16_t *)G(a1) == L_AF_UNIX) {
        r = unix_bind(ctx, f, G(a1), (uint32_t)a2);
        if (!r && a2 <= sizeof(f->sockname)) {
            memcpy(f->sockname, G(a1), a2);
            f->sockname_len = (uint32_t)a2;
        }
    } else {
        struct sockaddr_storage addr;
        socklen_t len;
        r = to_host(PROC(ctx), G(a1), (uint32_t)a2, &addr, &len);
        if (!r && bind(f->host_fd, (struct sockaddr *)&addr, len)) r = HOSTERR();
    }
    pinguin_file_unref(f);
    return r;
}

SYS(listen) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage self;
    socklen_t self_len = sizeof(self);
    bool unix_socket = f->unix_name || (!getsockname(f->host_fd, (struct sockaddr *)&self, &self_len) &&
                                        self.ss_family == AF_UNIX);
    r = unix_socket ? 0 : listen(f->host_fd, (int)a1) ? HOSTERR() : 0;
    pinguin_file_unref(f);
    return r;
}

SYS(accept4) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    atomic_fetch_add_explicit(&f->read_gen, 1, memory_order_release);
    if (f->unix_name) {
        r = unix_accept(ctx, f, a1, a2, a3);
        pinguin_file_unref(f);
        return r;
    }
    r = pinguin_wait_readable(f);
    if (!r) {
        struct sockaddr_storage peer;
        socklen_t len = sizeof(peer);
        int fd = accept(f->host_fd, (struct sockaddr *)&peer, &len);
        if (fd < 0) r = HOSTERR();
        else {
            r = install_socket(ctx, fd, a3);
            if (r >= 0) set_linux_addr(NULL, (struct sockaddr *)&peer, len, a1, a2);
        }
    }
    pinguin_file_unref(f);
    return r;
}

SYS(accept) { return sys_accept4(ctx, a0, a1, a2, 0, a4, a5); }

SYS(connect) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    if (a2 >= 2 && *(const uint16_t *)G(a1) == L_AF_UNIX) {
        r = unix_connect(ctx, f, G(a1), (uint32_t)a2);
    } else {
        struct sockaddr_storage addr;
        socklen_t len;
        r = to_host(PROC(ctx), G(a1), (uint32_t)a2, &addr, &len);
        if (!r && connect(f->host_fd, (struct sockaddr *)&addr, len)) r = HOSTERR();
    }
    if (!r && f->unix_peer && f->unix_peer->stats && f->unix_peer->stats->x11.client)
        pinguin_log(PROC(ctx), "x11 connect: pid %d fd %d socket %llu", PROC(ctx)->pid, (int)a0,
                    (unsigned long long)f->unix_peer->id);
    if (r == 0 || r == -PINGUIN_EINPROGRESS || r == -PINGUIN_EALREADY)
        atomic_fetch_add_explicit(&f->write_gen, 1, memory_order_release);
    pinguin_file_unref(f);
    return r;
}

SYS(getsockname) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (is_uevent_socket(f)) {
        uint32_t *plen = G(a2);
        memcpy(G(a1), f->sockname, *plen < 12 ? *plen : 12);
        *plen = 12;
    } else if (getsockname(f->host_fd, (struct sockaddr *)&addr, &len)) r = HOSTERR();
    else set_linux_addr(f, (struct sockaddr *)&addr, len, a1, a2);
    pinguin_file_unref(f);
    return r;
}

SYS(getpeername) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (getpeername(f->host_fd, (struct sockaddr *)&addr, &len)) r = HOSTERR();
    else set_linux_addr(NULL, (struct sockaddr *)&addr, len, a1, a2);
    pinguin_file_unref(f);
    return r;
}

// Linux option (level, name) to the host's; -1 when unknown.
static bool host_option(int level, int name, int *hl, int *hn) {
    if (level == 1) {  // SOL_SOCKET
        *hl = SOL_SOCKET;
        switch (name) {
        case 2: *hn = SO_REUSEADDR; return true;
        case 3: *hn = SO_TYPE; return true;
        case 4: *hn = SO_ERROR; return true;
        case 6: *hn = SO_BROADCAST; return true;
        case 7: *hn = SO_SNDBUF; return true;
        case 8: *hn = SO_RCVBUF; return true;
        case 9: *hn = SO_KEEPALIVE; return true;
        case 13: *hn = SO_LINGER; return true;
        case 15: *hn = SO_REUSEPORT; return true;
        case 20:
        case 66: *hn = SO_RCVTIMEO; return true;  // SO_RCVTIMEO_OLD / SO_RCVTIMEO_NEW
        case 21:
        case 67: *hn = SO_SNDTIMEO; return true;  // SO_SNDTIMEO_OLD / SO_SNDTIMEO_NEW
        default: return false;
        }
    }
    if (level == 6 && name == 1) { *hl = IPPROTO_TCP; *hn = TCP_NODELAY; return true; }
    if (level == 41 && name == 26) { *hl = IPPROTO_IPV6; *hn = IPV6_V6ONLY; return true; }
    return false;
}

SYS(setsockopt) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    int hl, hn;
    if (a1 == 1 && a2 == 16 && f->unix_packet) {  // SO_PASSCRED
        if (a4 < sizeof(int)) r = -PINGUIN_EINVAL;
        else atomic_store(&f->unix_peer->passcred[f->unix_side], *(int *)G(a3) != 0);
    } else if (host_option((int)a1, (int)a2, &hl, &hn)) {
        if (setsockopt(f->host_fd, hl, hn, G(a3), (socklen_t)a4)) r = HOSTERR();
    }
    pinguin_file_unref(f);  // unknown options are accepted without effect
    return r;
}

// Linux struct tcp_info up to tcpi_total_retrans; later fields stay zero. Times are in microseconds.
struct linux_tcp_info {
    uint8_t state, ca_state, retransmits, probes, backoff, options, wscale, app_limited;
    uint32_t rto, ato, snd_mss, rcv_mss, unacked, sacked, lost, retrans, fackets;
    uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss, reordering, rcv_rtt, rcv_space;
    uint32_t total_retrans;
    uint8_t rest[128];
};
_Static_assert(offsetof(struct linux_tcp_info, total_retrans) == 100, "tcp_info layout");

// TCP_INFO: Steam measures its servers' round trip with it before connecting (PingWebSocketCM), and treated every
// server as unreachable when the option was refused.
static long tcp_info(int host_fd, void *out, uint32_t *plen) {
#ifdef __linux__
    socklen_t len = *plen;
    if (getsockopt(host_fd, IPPROTO_TCP, TCP_INFO, out, &len)) return HOSTERR();
    *plen = len;
    return 0;
#else
    struct tcp_connection_info c;
    socklen_t len = sizeof(c);
    if (getsockopt(host_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &c, &len)) return HOSTERR();
    // Darwin's TCPS_* states, in order, as Linux numbers them.
    static const uint8_t states[] = {7, 10, 2, 3, 1, 8, 4, 11, 9, 5, 6};
    struct linux_tcp_info t;
    memset(&t, 0, sizeof(t));
    t.state = c.tcpi_state < sizeof(states) ? states[c.tcpi_state] : 7;
    t.options = (uint8_t)c.tcpi_options;
    t.wscale = (uint8_t)((c.tcpi_snd_wscale & 15) | (c.tcpi_rcv_wscale & 15) << 4);
    t.rto = c.tcpi_rto * 1000;
    t.snd_mss = t.rcv_mss = t.advmss = c.tcpi_maxseg;
    t.snd_ssthresh = c.tcpi_snd_ssthresh;
    t.snd_cwnd = c.tcpi_maxseg ? c.tcpi_snd_cwnd / c.tcpi_maxseg : c.tcpi_snd_cwnd;  // Linux counts segments
    t.rtt = c.tcpi_srtt * 1000;
    t.rttvar = c.tcpi_rttvar * 1000;
    t.rcv_space = c.tcpi_rcv_wnd;
    t.total_retrans = (uint32_t)c.tcpi_txretransmitpackets;
    t.pmtu = 1500;
    uint32_t n = *plen < sizeof(t) ? *plen : (uint32_t)sizeof(t);
    memcpy(out, &t, n);
    *plen = n;
    return 0;
#endif
}

SYS(getsockopt) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    uint32_t *plen = G(a4);
    int hl, hn;
    if (a1 == 6 && a2 == 11) {  // TCP_INFO
        r = tcp_info(f->host_fd, G(a3), plen);
    } else if (a1 == 1 && a2 == 16 && f->unix_packet) {
        int enabled = atomic_load(&f->unix_peer->passcred[f->unix_side]);
        if (*plen > sizeof(enabled)) *plen = sizeof(enabled);
        memcpy(G(a3), &enabled, *plen);
    } else if (a1 == 1 && a2 == 17) {  // SO_PEERCRED
        int32_t cred[3] = {PROC(ctx)->pid, 1000, 1000};
        memcpy(G(a3), cred, *plen < 12 ? *plen : 12);
        *plen = 12;
    } else if (host_option((int)a1, (int)a2, &hl, &hn)) {
        socklen_t len = *plen;
        if (getsockopt(f->host_fd, hl, hn, G(a3), &len)) r = HOSTERR();
        else {
            if (hn == SO_ERROR && hl == SOL_SOCKET) *(int *)G(a3) = pinguin_host_errno_to_linux(*(int *)G(a3));
            *plen = len;
        }
    } else {
        r = -PINGUIN_ENOPROTOOPT;
    }
    pinguin_file_unref(f);
    return r;
}

static int host_msg_flags(uint64_t l) {
    int h = 0;
    if (l & 0x2) h |= MSG_PEEK;
    if (l & 0x40) h |= MSG_DONTWAIT;
    if (l & 0x100) h |= MSG_WAITALL;
    if (l & 0x1) h |= MSG_OOB;
    return h;
}

static struct unix_cmsg_batch *new_batch(int pid, struct pinguin_file **passed, int count) {
    struct unix_cmsg_batch *b = calloc(1, sizeof(*b) + count * sizeof(*b->rights));
    if (!b) return NULL;
    atomic_init(&b->refs, 1);
    b->pid = pid;
    b->count = count;
    for (int i = 0; i < count; i++) {
        b->rights[i].event = pinguin_eventfd_ref(passed[i]);
        if (passed[i]->unix_peer) {
            b->rights[i].peer_id = passed[i]->unix_peer->id;
            b->rights[i].side = passed[i]->unix_side;
        }
    }
    return b;
}

// Each datagram carries one sender, even when the guest sent no ancillary data. Serialize the
// actual packet and its metadata together, never sleeping for the other end with its lock held.
static long packet_message(struct pinguin_file *f, struct msghdr *msg, int flags, bool send,
                           struct unix_cmsg_batch **batch) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    for (;;) {
        pthread_mutex_lock(&peer->lock);
        ssize_t n = send ? sendmsg(f->host_fd, msg, flags | MSG_DONTWAIT) : recvmsg(f->host_fd, msg, flags | MSG_DONTWAIT);
        int err = n < 0 ? HOSTERR() : 0;
        if (!err && send) {
            unix_peer_push_locked(peer, f->unix_side, *batch);
            *batch = NULL;
        } else if (!err) *batch = unix_peer_pop_locked(peer, 1 - f->unix_side, flags & MSG_PEEK);
        pthread_mutex_unlock(&peer->lock);
        if (!err) return n;
        if (err != -PINGUIN_EAGAIN || (flags & MSG_DONTWAIT) || (f->status_flags & PINGUIN_O_NONBLOCK)) return err;
        long wait = send ? pinguin_wait_writable(f) : pinguin_wait_readable(f);
        if (wait) return wait;
    }
}

long pinguin_unix_packet_io(struct pinguin_file *f, int pid, void *data, size_t len, bool send, int flags) {
    struct iovec vec = {data, len};
    struct msghdr msg = {.msg_iov = &vec, .msg_iovlen = 1};
    struct unix_cmsg_batch *batch = send ? new_batch(pid, NULL, 0) : NULL;
    if (send && !batch) return -PINGUIN_ENOMEM;
    long r = packet_message(f, &msg, flags, send, &batch);
    cmsg_batch_free(batch);
    return r;
}

SYS(sendto) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    if (!(a3 & 0x40)) r = pinguin_wait_writable(f);
    if (!r && f->unix_packet && !a4) {
        r = pinguin_unix_packet_io(f, PROC(ctx)->pid, G(a1), a2, true, host_msg_flags(a3));
        if (r == -PINGUIN_EPIPE) pinguin_signal_raise_thread(ctx, 13);
    } else if (!r) {
        struct sockaddr_storage addr;
        socklen_t len = 0;
        int target = f->host_fd;
        if (a4 && a5 >= 2 && *(const uint16_t *)G(a4) == L_AF_UNIX) target = unix_dgram_target(ctx, G(a4), (uint32_t)a5, &r);
        else if (a4) r = to_host(PROC(ctx), G(a4), (uint32_t)a5, &addr, &len);
        if (!r) {
            r = sendto(target, G(a1), (size_t)a2, host_msg_flags(a3), len ? (struct sockaddr *)&addr : NULL, len);
            if (r < 0) r = errno == EPIPE ? (pinguin_signal_raise_thread(ctx, 13), -PINGUIN_EPIPE) : HOSTERR();
        }
        if (target != f->host_fd && target >= 0) close(target);
    }
    if (r == -PINGUIN_EAGAIN || (r >= 0 && (size_t)r < (size_t)a2))
        atomic_fetch_add_explicit(&f->write_gen, 1, memory_order_release);
    if (pinguin_ipc_trace && f->unix_peer) pinguin_ipc_io(ctx, f, true, r, NULL);
    pinguin_file_unref(f);
    return r;
}

SYS(recvfrom) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    atomic_fetch_add_explicit(&f->read_gen, 1, memory_order_release);
    if (!(a3 & 0x40)) r = pinguin_wait_readable(f);
    if (!r && f->unix_packet) {
        r = pinguin_unix_packet_io(f, PROC(ctx)->pid, G(a1), a2, false, host_msg_flags(a3));
        if (r >= 0 && a4 && a5) *(uint32_t *)G(a5) = 0;
    } else if (!r) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        r = recvfrom(f->host_fd, G(a1), (size_t)a2, host_msg_flags(a3), (struct sockaddr *)&addr, &len);
        if (r < 0) r = HOSTERR();
        else if (a4 && a5) {
            if (len) set_linux_addr(NULL, (struct sockaddr *)&addr, len, a4, a5);
            else *(uint32_t *)G(a5) = 0;
        }
    }
    if (pinguin_ipc_trace && f->unix_peer && !(a3 & 2) && a2)
        pinguin_ipc_io(ctx, f, false, r, G(a1));
    if (r > 0 && f->unix_peer && !(a3 & 2)) pinguin_x11_read(ctx, f, G(a1), r);
    pinguin_file_unref(f);
    return r;
}

// Linux AArch64 msghdr and cmsghdr: size_t lengths, no padding beyond natural alignment.
struct linux_msghdr { uint64_t name; uint32_t namelen, pad; uint64_t iov; uint64_t iovlen; uint64_t control; uint64_t controllen; int32_t flags, pad2; };
struct linux_cmsghdr { uint64_t len; int32_t level, type; };

// A file sent over a Unix socket arrives as a bare host descriptor, while Linux passes the file itself, path and all.
// The paths of files sent lately are kept by their host identity (device and inode), so the receiver's
// /proc/self/fd/N names the file again: FEX passes a program's file to its server, which names its code maps and
// caches after that path (they all came out as "pipe:[N]").
enum { SENT_NAMES = 256 };
static struct { dev_t dev; ino_t ino; char *path; } sent_names[SENT_NAMES];
static unsigned sent_next;
static pthread_mutex_t sent_lock = PTHREAD_MUTEX_INITIALIZER;

static void remember_sent(const struct pinguin_file *f) {
    struct stat st;
    if (!f->guest_path || f->device || f->host_fd < 0 || fstat(f->host_fd, &st)) return;
    pthread_mutex_lock(&sent_lock);
    unsigned at = SENT_NAMES;
    for (unsigned i = 0; i < SENT_NAMES && at == SENT_NAMES; i++)
        if (sent_names[i].path && sent_names[i].dev == st.st_dev && sent_names[i].ino == st.st_ino) at = i;
    if (at == SENT_NAMES) at = sent_next++ % SENT_NAMES;
    char *path = strdup(f->guest_path);
    if (path) {
        free(sent_names[at].path);
        sent_names[at].dev = st.st_dev;
        sent_names[at].ino = st.st_ino;
        sent_names[at].path = path;
    }
    pthread_mutex_unlock(&sent_lock);
}

// The file for a host descriptor just received: named as it was sent, when it was.
static struct pinguin_file *received_file(int hfd) {
    struct stat st;
    char path[PINGUIN_PATH_MAX];
    path[0] = 0;
    if (!fstat(hfd, &st)) {
        pthread_mutex_lock(&sent_lock);
        for (unsigned i = 0; i < SENT_NAMES; i++) {
            if (!sent_names[i].path || sent_names[i].dev != st.st_dev || sent_names[i].ino != st.st_ino) continue;
            snprintf(path, sizeof(path), "%s", sent_names[i].path);
            break;
        }
        pthread_mutex_unlock(&sent_lock);
    }
    // wait_host_fd consults guest flags before polling. A transferred nonblocking control
    // socket must still return EAGAIN immediately, including before a child calls exec.
    int host = fcntl(hfd, F_GETFL);
    int flags = host & O_ACCMODE;
    if (host & O_NONBLOCK) flags |= PINGUIN_O_NONBLOCK;
    if (host & O_APPEND) flags |= PINGUIN_O_APPEND;
    struct pinguin_file *f = host < 0 ? NULL : pinguin_file_host(hfd, flags, path[0] ? path : NULL);
    if (!f) close(hfd);
    return f;
}

SYS(sendmsg) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    const struct linux_msghdr *m = G(a1);
    struct pinguin_proc *p = PROC(ctx);
    struct iovec iov[64];
    size_t n = m->iovlen < 64 ? (size_t)m->iovlen : 64;
    const uint64_t *src = G(pinguin_mm_low_to_host(p, m->iov));
    size_t total_len = 0;
    for (size_t i = 0; i < n; i++) {
        iov[i].iov_base = G(pinguin_mm_low_to_host(p, src[2 * i]));
        iov[i].iov_len = (size_t)src[2 * i + 1];
        total_len += iov[i].iov_len;
    }
    struct sockaddr_storage addr;
    socklen_t alen = 0;
    int target = f->host_fd;
    void *mname = G(pinguin_mm_low_to_host(p, m->name));
    void *mctrl = G(pinguin_mm_low_to_host(p, m->control));
    if (mname && m->namelen >= 2 && *(const uint16_t *)mname == L_AF_UNIX)
        target = unix_dgram_target(ctx, mname, m->namelen, &r);
    else if (mname && m->namelen) r = to_host(p, mname, m->namelen, &addr, &alen);
    char control[CMSG_SPACE(sizeof(int) * 64)];
    size_t clen = 0;
    struct pinguin_file *passed[64];
    int npassed = 0;
    for (uint64_t off = 0; !r && mctrl && off + sizeof(struct linux_cmsghdr) <= m->controllen;) {
        const struct linux_cmsghdr *c = (const void *)((const char *)mctrl + off);
        if (c->len < sizeof(*c) || c->len > m->controllen - off) { r = -PINGUIN_EINVAL; break; }
        if (c->level == 1 && c->type == 1) {  // SCM_RIGHTS
            size_t count = (c->len - sizeof(*c)) / sizeof(int);
            if (count > 64 - (size_t)npassed || CMSG_SPACE(count * sizeof(int)) > sizeof(control) - clen) {
                r = -PINGUIN_EINVAL;
                break;
            }
            const int *fds = (const int *)(c + 1);
            struct cmsghdr *h = (struct cmsghdr *)(control + clen);
            h->cmsg_level = SOL_SOCKET;
            h->cmsg_type = SCM_RIGHTS;
            h->cmsg_len = CMSG_LEN(count * sizeof(int));
            for (size_t i = 0; i < count && npassed < 64; i++) {
                struct pinguin_file *pf = pinguin_fd_get(PROC(ctx), fds[i]);
                if (!pf || pf->kind != PINGUIN_FILE_HOST) { if (pf) pinguin_file_unref(pf); r = -PINGUIN_EOPNOTSUPP; break; }
                ((int *)CMSG_DATA(h))[i] = pf->host_fd;
                remember_sent(pf);
                passed[npassed++] = pf;
            }
            clen += CMSG_SPACE(count * sizeof(int));
        }
        off += (c->len + 7) & ~7ull;
    }
    if (!r && !(a2 & 0x40)) r = pinguin_wait_writable(f);
    struct unix_cmsg_batch *batch = NULL;
    if (!r && (npassed || f->unix_packet) && f->unix_peer && target == f->host_fd) {
        batch = new_batch(p->pid, passed, npassed);
        if (!batch) r = -PINGUIN_ENOMEM;
        else if (!f->unix_packet) {
            pthread_mutex_lock(&f->unix_peer->lock);
            unix_peer_push_locked(f->unix_peer, f->unix_side, batch);
            pthread_mutex_unlock(&f->unix_peer->lock);
        }
    }
    if (!r) {
        struct msghdr hm = {alen ? &addr : NULL, alen, iov, (int)n, clen ? control : NULL, (socklen_t)clen, 0};
        if (f->unix_packet && batch) {
            r = packet_message(f, &hm, host_msg_flags(a2), true, &batch);
            cmsg_batch_free(batch);
        } else {
            r = sendmsg(target, &hm, host_msg_flags(a2));
            if (r < 0) {
                r = HOSTERR();
                if (batch) unix_peer_cancel(f->unix_peer, f->unix_side, batch);
            }
        }
        if (r == -PINGUIN_EPIPE) pinguin_signal_raise_thread(ctx, 13);
    }
    if (target != f->host_fd && target >= 0) close(target);
    if (r == -PINGUIN_EAGAIN || (r >= 0 && (size_t)r < total_len))
        atomic_fetch_add_explicit(&f->write_gen, 1, memory_order_release);
    for (int i = 0; i < npassed; i++) pinguin_file_unref(passed[i]);
    if (pinguin_ipc_trace && f->unix_peer) pinguin_ipc_io(ctx, f, true, r, NULL);
    pinguin_file_unref(f);
    return r;
}

SYS(recvmsg) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    atomic_fetch_add_explicit(&f->read_gen, 1, memory_order_release);
    struct linux_msghdr *m = G(a1);
    struct pinguin_proc *p = PROC(ctx);
    struct iovec iov[64];
    size_t n = m->iovlen < 64 ? (size_t)m->iovlen : 64;
    const uint64_t *src = G(pinguin_mm_low_to_host(p, m->iov));
    for (size_t i = 0; i < n; i++) {
        iov[i].iov_base = G(pinguin_mm_low_to_host(p, src[2 * i]));
        iov[i].iov_len = (size_t)src[2 * i + 1];
    }
    if (!(a2 & 0x40)) r = pinguin_wait_readable(f);
    if (r) { pinguin_file_unref(f); return r; }
    struct sockaddr_storage addr;
    char control[CMSG_SPACE(sizeof(int) * 64)];
    void *mname = G(pinguin_mm_low_to_host(p, m->name));
    void *mctrl = G(pinguin_mm_low_to_host(p, m->control));
    struct msghdr hm = {&addr, sizeof(addr), iov, (int)n, mctrl ? control : NULL,
                        mctrl ? (socklen_t)sizeof(control) : 0, 0};
    struct unix_cmsg_batch *batch = NULL;
    if (f->unix_packet) r = packet_message(f, &hm, host_msg_flags(a2), false, &batch);
    else if ((r = recvmsg(f->host_fd, &hm, host_msg_flags(a2))) < 0) r = HOSTERR();
    if (r > 0 && f->unix_peer && !(a2 & 2)) {
        long left = r;
        for (size_t i = 0; i < n && left > 0; i++) {
            size_t bytes = iov[i].iov_len < (size_t)left ? iov[i].iov_len : (size_t)left;
            if (bytes) pinguin_x11_read(ctx, f, iov[i].iov_base, (long)bytes);
            left -= (long)bytes;
        }
    }
    if (pinguin_ipc_trace && f->unix_peer && !(a2 & 2)) {
        if (r <= 0 && n && iov[0].iov_len) pinguin_ipc_io(ctx, f, false, r, NULL);
        long left = r;
        for (size_t i = 0; i < n && left > 0; i++) {
            size_t bytes = iov[i].iov_len < (size_t)left ? iov[i].iov_len : (size_t)left;
            if (bytes) pinguin_ipc_io(ctx, f, false, (long)bytes, iov[i].iov_base);
            left -= (long)bytes;
        }
    }
    if (r < 0) { pinguin_file_unref(f); return r; }
    if (mname && m->namelen) {
        uint32_t cap = m->namelen;
        m->namelen = hm.msg_namelen ? to_linux((struct sockaddr *)&addr, hm.msg_namelen, mname, cap) : 0;
    }
    uint64_t out = 0;
    m->flags = (hm.msg_flags & MSG_TRUNC ? 0x20 : 0) | (hm.msg_flags & MSG_CTRUNC ? 0x8 : 0);
    if (batch && atomic_load(&f->unix_peer->passcred[f->unix_side])) {
        // The host sees a single process. Linux SCM_CREDENTIALS carries the sending guest's PID.
        int32_t cred[3] = {batch->pid, 1000, 1000};
        size_t need = sizeof(struct linux_cmsghdr) + sizeof(cred);
        if (!mctrl || m->controllen < need) m->flags |= 0x8;
        else {
            struct linux_cmsghdr *c = mctrl;
            *c = (struct linux_cmsghdr){need, 1, 2};
            memcpy(c + 1, cred, sizeof(cred));
            out = (need + 7) & ~7ull;
        }
    }
    for (struct cmsghdr *h = hm.msg_controllen ? CMSG_FIRSTHDR(&hm) : NULL; h; h = CMSG_NXTHDR(&hm, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        if (f->unix_peer && !f->unix_packet) {
            pthread_mutex_lock(&f->unix_peer->lock);
            batch = unix_peer_pop_locked(f->unix_peer, 1 - f->unix_side, a2 & 2);
            pthread_mutex_unlock(&f->unix_peer->lock);
        }
        size_t need = sizeof(struct linux_cmsghdr) + count * sizeof(int);
        if (out + need > m->controllen) {
            for (size_t i = 0; i < count; i++) close(((int *)CMSG_DATA(h))[i]);
            cmsg_batch_free(batch);
            batch = NULL;
            m->flags |= 0x8;
            continue;
        }
        struct linux_cmsghdr *c = (void *)((char *)mctrl + out);
        c->len = need;
        c->level = 1;
        c->type = 1;
        for (size_t i = 0; i < count; i++) {
            int hfd = ((int *)CMSG_DATA(h))[i];
            fcntl(hfd, F_SETFD, FD_CLOEXEC);
            struct pinguin_file *nf = received_file(hfd);
            if (nf && batch && (int)i < batch->count) {
                if (batch->rights[i].event) pinguin_eventfd_attach(nf, batch->rights[i].event);
                if (batch->rights[i].peer_id) {
                    nf->unix_peer = peer_from_id(batch->rights[i].peer_id);
                    nf->unix_side = batch->rights[i].side;
                    nf->unix_packet = nf->unix_peer && nf->unix_peer->packet;
                }
            }
            ((int *)(c + 1))[i] = nf ? pinguin_fd_install(PROC(ctx), nf, 0, a2 & 0x40000000) : -1;  // MSG_CMSG_CLOEXEC
        }
        cmsg_batch_free(batch);
        batch = NULL;
        out += (need + 7) & ~7ull;
    }
    cmsg_batch_free(batch);
    if (out < m->controllen) m->controllen = out;
    pinguin_file_unref(f);
    return r;
}

// Linux struct mmsghdr: a msghdr followed by the byte count, padded to 64 bytes.
struct linux_mmsghdr { struct linux_msghdr hdr; uint32_t len, pad; };
_Static_assert(sizeof(struct linux_mmsghdr) == 64, "mmsghdr");

SYS(sendmmsg) {
    UNUSED_ARGS;
    struct linux_mmsghdr *v = G(a1);
    long sent = 0;
    for (uint64_t i = 0; i < a2 && i < 1024; i++) {
        long r = sys_sendmsg(ctx, a0, (uint64_t)(uintptr_t)&v[i].hdr, a3 | (i ? 0x40 : 0), 0, 0, 0);  // later: MSG_DONTWAIT
        if (r < 0) return sent ? sent : r;
        v[i].len = (uint32_t)r;
        sent++;
    }
    return sent;
}

SYS(recvmmsg) {
    UNUSED_ARGS;
    struct linux_mmsghdr *v = G(a1);
    long received = 0;
    for (uint64_t i = 0; i < a2 && i < 1024; i++) {
        long r = sys_recvmsg(ctx, a0, (uint64_t)(uintptr_t)&v[i].hdr, a3 | (i ? 0x40 : 0), 0, 0, 0);
        if (r < 0) return received ? received : r;
        v[i].len = (uint32_t)r;
        received++;
        if (a3 & 0x10000) break;  // MSG_WAITFORONE: return once one message arrived
    }
    return received;
}

SYS(shutdown) {
    UNUSED_ARGS;
    long r;
    struct pinguin_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    r = shutdown(f->host_fd, (int)a1) ? HOSTERR() : 0;
    if (pinguin_ipc_trace && f->unix_peer && f->unix_peer->stats && f->unix_peer->stats->x11.client &&
        !atomic_exchange(&f->unix_peer->stats->side[f->unix_side].shutdown, true))
        pinguin_log(PROC(ctx), "x11 shutdown: pid %d socket %llu side %d how %d result %ld", PROC(ctx)->pid,
                    (unsigned long long)f->unix_peer->id, f->unix_side, (int)a1, r);
    pinguin_file_unref(f);
    return r;
}

void pinguin_sys_init_net(void) {
    const char *trace = getenv("PINGUIN_NATIVE_IPC_TRACE");
    pinguin_ipc_trace = trace && !strcmp(trace, "1");
    REG(198, socket); REG(199, socketpair); REG(200, bind); REG(201, listen); REG(202, accept); REG(242, accept4);
    REG(203, connect); REG(204, getsockname); REG(205, getpeername); REG(206, sendto); REG(207, recvfrom);
    REG(208, setsockopt); REG(209, getsockopt); REG(210, shutdown); REG(211, sendmsg); REG(212, recvmsg); REG(269, sendmmsg); REG(243, recvmmsg);
}

// Counts belong to the socket, including across dup, fork and SCM_RIGHTS.
// Only the guest X server's reads of a display connection inspect any headers.
void pinguin_ipc_io(pinguin_ctx *ctx, struct pinguin_file *f, bool send, long n, const void *buf) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    struct ipc_stats *s = peer->stats;
    if (!s) return;
    int side = f->unix_side;
    if (n > 0) {
        if (send) {
            atomic_fetch_add_explicit(&s->side[side].sent, n, memory_order_relaxed);
            atomic_store_explicit(&s->side[side].writer, PROC(ctx)->pid, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&s->side[side].received, n, memory_order_relaxed);
            atomic_store_explicit(&s->side[side].reader, PROC(ctx)->pid, memory_order_relaxed);
            if (side && s->x11.client && buf) {
                pthread_mutex_lock(&peer->lock);
                pinguin_x11_requests(&s->x11, PROC(ctx), peer->id, buf, (size_t)n);
                pthread_mutex_unlock(&peer->lock);
            }
        }
    } else if (s->x11.client && n != -PINGUIN_EAGAIN && n != -PINGUIN_EINTR && (!send || n < 0) &&
               !atomic_exchange(&s->side[side].fault, true)) {
        pinguin_log(PROC(ctx), "x11 io: pid %d tid %d socket %llu %s %s result %ld", PROC(ctx)->pid,
                    ctx->thread->tid, (unsigned long long)peer->id, side ? "server" : "client", send ? "tx" : "rx", n);
    }
}

void pinguin_x11_read(pinguin_ctx *ctx, struct pinguin_file *f, void *buf, long n) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    if (!peer->modes || n <= 0) return;
    unsigned hidden = 0;
    pthread_mutex_lock(&peer->lock);
    if (f->unix_side) pinguin_x11_modes_requests(peer->modes, buf, (size_t)n);
    else hidden = pinguin_x11_modes_replies(peer->modes, buf, (size_t)n);
    pthread_mutex_unlock(&peer->lock);
    if (hidden) {
        uint32_t size = pinguin_x11_screen_size();
        pinguin_log(PROC(ctx), "x11: pid %d is offered the X screen's %ux%u alone among RandR's modes (%u others hidden)",
                    PROC(ctx)->pid, size >> 16, size & 0xffff, hidden);
    }
}

void pinguin_ipc_close(struct pinguin_file *f) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    struct ipc_stats *s = peer->stats;
    int side = f->unix_side;
    if (s && s->x11.client && !atomic_exchange(&s->side[side].closed, true))
        pinguin_log(NULL, "x11 release: socket %llu end %s, client pid %d rx %llu tx %llu",
                    (unsigned long long)peer->id, side ? "server" : "client", s->x11.client,
                    (unsigned long long)atomic_load(&s->side[side].received),
                    (unsigned long long)atomic_load(&s->side[side].sent));
}

bool pinguin_ipc_describe(struct pinguin_file *f, char *out, size_t cap) {
    struct pinguin_unix_peer *peer = f->unix_peer;
    if (!peer || !peer->stats) return false;
    struct ipc_stats *s = peer->stats;
    int side = f->unix_side;
    struct pollfd fd = {f->host_fd, POLLIN, 0};
    int ready = poll(&fd, 1, 0) < 0 ? -1 : fd.revents;
    int queued = 0;
    if (ioctl(f->host_fd, FIONREAD, &queued)) queued = -1;
    snprintf(out, cap, "socket %llu/%d %s ready %d queued %d rx %llu tx %llu peer rx %llu@%d tx %llu@%d",
             (unsigned long long)peer->id, side, f->unix_packet ? "packet" : "stream", ready, queued,
             (unsigned long long)atomic_load(&s->side[side].received),
             (unsigned long long)atomic_load(&s->side[side].sent),
             (unsigned long long)atomic_load(&s->side[1 - side].received), atomic_load(&s->side[1 - side].reader),
             (unsigned long long)atomic_load(&s->side[1 - side].sent), atomic_load(&s->side[1 - side].writer));
    return true;
}
