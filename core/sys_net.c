#define _GNU_SOURCE
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "md_signal.h"
#include "syscall.h"
#include "vfs.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))
#define HOSTERR() (-md_host_errno_to_linux(errno))

long md_wait_readable(struct md_file *f);
long md_wait_writable(struct md_file *f);

enum { L_AF_UNIX = 1, L_AF_INET = 2, L_AF_INET6 = 10, L_AF_NETLINK = 16 };
enum { L_SOCK_CLOEXEC = 0x80000, L_SOCK_NONBLOCK = 0x800 };

// ---- Unix socket paths: inside the guest root when short enough, else a hashed name in a short directory ----

static uint64_t fnv1a(const void *data, size_t len) {
    const uint8_t *p = data;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

static void hashed(const char *kind, const void *name, size_t len, char out[104]) {
    const char *dir = md_host_socket_dir();
    mkdir(dir, 0700);
    snprintf(out, 104, "%s/%s%016llx", dir, kind, (unsigned long long)fnv1a(name, len));
}

void md_net_root_path(const char *root_path, const char *abs, char out[104]);

int md_net_host_path(struct md_proc *p, const char *sun_path, size_t len, char out[104]) {
    if (len == 0) return -MD_EINVAL;
    if (sun_path[0] == '\0') { hashed("a", sun_path + 1, len - 1, out); return 0; }
    char path[MD_PATH_MAX];
    size_t n = strnlen(sun_path, len);
    memcpy(path, sun_path, n);
    path[n] = '\0';
    char abs[MD_PATH_MAX];
    int r = md_vfs_resolve(p, MD_AT_FDCWD, path, 0, abs);
    if (r) return r;
    md_net_root_path(p->root_path, abs, out);
    return 0;
}

void md_net_root_path(const char *root_path, const char *abs, char out[104]) {
    int written = snprintf(out, 104, "%s%s", root_path, abs);
    if (written < 0 || written >= 104) hashed("p", abs, strlen(abs), out);
}

// ---- address conversion ----

static int to_host(struct md_proc *p, const void *addr, uint32_t len, struct sockaddr_storage *out, socklen_t *out_len) {
    if (len < 2) return -MD_EINVAL;
    uint16_t family = *(const uint16_t *)addr;
    memset(out, 0, sizeof(*out));
    switch (family) {
    case L_AF_UNIX: {
        struct sockaddr_un *un = (struct sockaddr_un *)out;
        un->sun_family = AF_UNIX;
        int r = md_net_host_path(p, (const char *)addr + 2, len - 2, un->sun_path);
        if (r) return r;
        *out_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(un->sun_path) + 1);
        break;
    }
    case L_AF_INET: {
        if (len < 16) return -MD_EINVAL;
        struct sockaddr_in *in = (struct sockaddr_in *)out;
        in->sin_family = AF_INET;
        memcpy(&in->sin_port, (const char *)addr + 2, 2);
        memcpy(&in->sin_addr, (const char *)addr + 4, 4);
        *out_len = sizeof(*in);
        break;
    }
    case L_AF_INET6: {
        if (len < 28) return -MD_EINVAL;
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
        return -MD_EAFNOSUPPORT;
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

static void set_linux_addr(struct md_file *f, const struct sockaddr *host, socklen_t len, uint64_t addr, uint64_t lenp) {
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

static long install_socket(md_ctx *ctx, int fd, uint64_t flags) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    bool nonblock = flags & L_SOCK_NONBLOCK;
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct md_file *f = md_file_host(fd, 2 | (nonblock ? MD_O_NONBLOCK : 0), NULL);
    if (!f) { close(fd); return -MD_ENOMEM; }
    f->host_mode = S_IFSOCK;
    return md_fd_install(PROC(ctx), f, 0, flags & L_SOCK_CLOEXEC);
}

static int host_family(uint64_t family) {
    return family == L_AF_UNIX ? AF_UNIX : family == L_AF_INET ? AF_INET : family == L_AF_INET6 ? AF_INET6 : -1;
}

SYS(socket) {
    UNUSED_ARGS;
    int family = host_family(a0);
    if (family < 0) return -MD_EAFNOSUPPORT;
    int fd = socket(family, (int)a1 & 0xf, (int)a2);
    if (fd < 0) return HOSTERR();
    return install_socket(ctx, fd, a1);
}

SYS(socketpair) {
    UNUSED_ARGS;
    if (a0 != L_AF_UNIX) return -MD_EOPNOTSUPP;
    int fds[2];
    if (socketpair(AF_UNIX, (int)a1 & 0xf, 0, fds)) return HOSTERR();
    long r0 = install_socket(ctx, fds[0], a1);
    if (r0 < 0) { close(fds[1]); return r0; }
    long r1 = install_socket(ctx, fds[1], a1);
    if (r1 < 0) { md_fd_close(PROC(ctx), (int)r0); return r1; }
    int *out = G(a3);
    out[0] = (int)r0;
    out[1] = (int)r1;
    return 0;
}

static struct md_file *sock(md_ctx *ctx, uint64_t fd, long *err) {
    struct md_file *f = md_fd_get(PROC(ctx), (int)fd);
    *err = !f ? -MD_EBADF : f->kind != MD_FILE_HOST ? -MD_ENOTSOCK : 0;
    if (*err && f) { md_file_unref(f); f = NULL; }
    return f;
}

SYS(bind) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len;
    r = to_host(PROC(ctx), G(a1), (uint32_t)a2, &addr, &len);
    bool abstract = !r && *(const uint16_t *)G(a1) == L_AF_UNIX && a2 > 2 && ((const char *)G(a1))[2] == '\0';
    // Abstract names have no file on Linux: the host file standing for one goes away with the socket.
    if (abstract) unlink(((struct sockaddr_un *)&addr)->sun_path);
    if (!r && bind(f->host_fd, (struct sockaddr *)&addr, len)) r = HOSTERR();
    if (!r && abstract) f->abstract_path = strdup(((struct sockaddr_un *)&addr)->sun_path);
    if (!r && *(const uint16_t *)G(a1) == L_AF_UNIX && a2 <= sizeof(f->sockname)) {
        memcpy(f->sockname, G(a1), a2);
        f->sockname_len = (uint32_t)a2;
    }
    md_file_unref(f);
    return r;
}

SYS(listen) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    r = listen(f->host_fd, (int)a1) ? HOSTERR() : 0;
    md_file_unref(f);
    return r;
}

SYS(accept4) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    r = md_wait_readable(f);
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
    md_file_unref(f);
    return r;
}

SYS(accept) { return sys_accept4(ctx, a0, a1, a2, 0, a4, a5); }

SYS(connect) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len;
    r = to_host(PROC(ctx), G(a1), (uint32_t)a2, &addr, &len);
    if (!r && connect(f->host_fd, (struct sockaddr *)&addr, len)) r = HOSTERR();
    md_file_unref(f);
    return r;
}

SYS(getsockname) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (getsockname(f->host_fd, (struct sockaddr *)&addr, &len)) r = HOSTERR();
    else set_linux_addr(f, (struct sockaddr *)&addr, len, a1, a2);
    md_file_unref(f);
    return r;
}

SYS(getpeername) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (getpeername(f->host_fd, (struct sockaddr *)&addr, &len)) r = HOSTERR();
    else set_linux_addr(NULL, (struct sockaddr *)&addr, len, a1, a2);
    md_file_unref(f);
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
        case 20: *hn = SO_RCVTIMEO; return true;
        case 21: *hn = SO_SNDTIMEO; return true;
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
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    int hl, hn;
    if (host_option((int)a1, (int)a2, &hl, &hn)) {
        if (setsockopt(f->host_fd, hl, hn, G(a3), (socklen_t)a4)) r = HOSTERR();
    }
    md_file_unref(f);  // unknown options (SO_PASSCRED, SO_PRIORITY, ...) are accepted without effect
    return r;
}

SYS(getsockopt) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    uint32_t *plen = G(a4);
    int hl, hn;
    if (a1 == 1 && a2 == 17) {  // SO_PEERCRED
        int32_t cred[3] = {PROC(ctx)->pid, 1000, 1000};
        memcpy(G(a3), cred, *plen < 12 ? *plen : 12);
        *plen = 12;
    } else if (host_option((int)a1, (int)a2, &hl, &hn)) {
        socklen_t len = *plen;
        if (getsockopt(f->host_fd, hl, hn, G(a3), &len)) r = HOSTERR();
        else {
            if (hn == SO_ERROR && hl == SOL_SOCKET) *(int *)G(a3) = md_host_errno_to_linux(*(int *)G(a3));
            *plen = len;
        }
    } else {
        r = -MD_ENOPROTOOPT;
    }
    md_file_unref(f);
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

SYS(sendto) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    if (!(a3 & 0x40)) r = md_wait_writable(f);
    if (!r) {
        struct sockaddr_storage addr;
        socklen_t len = 0;
        if (a4) r = to_host(PROC(ctx), G(a4), (uint32_t)a5, &addr, &len);
        if (!r) {
            r = sendto(f->host_fd, G(a1), (size_t)a2, host_msg_flags(a3), a4 ? (struct sockaddr *)&addr : NULL, len);
            if (r < 0) r = errno == EPIPE ? (md_signal_raise_thread(ctx, 13), -MD_EPIPE) : HOSTERR();
        }
    }
    md_file_unref(f);
    return r;
}

SYS(recvfrom) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    if (!(a3 & 0x40)) r = md_wait_readable(f);
    if (!r) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        r = recvfrom(f->host_fd, G(a1), (size_t)a2, host_msg_flags(a3), (struct sockaddr *)&addr, &len);
        if (r < 0) r = HOSTERR();
        else if (a4 && a5) {
            if (len) set_linux_addr(NULL, (struct sockaddr *)&addr, len, a4, a5);
            else *(uint32_t *)G(a5) = 0;
        }
    }
    md_file_unref(f);
    return r;
}

// Linux AArch64 msghdr and cmsghdr: size_t lengths, no padding beyond natural alignment.
struct linux_msghdr { uint64_t name; uint32_t namelen, pad; uint64_t iov; uint64_t iovlen; uint64_t control; uint64_t controllen; int32_t flags, pad2; };
struct linux_cmsghdr { uint64_t len; int32_t level, type; };

SYS(sendmsg) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    const struct linux_msghdr *m = G(a1);
    struct iovec iov[64];
    size_t n = m->iovlen < 64 ? (size_t)m->iovlen : 64;
    const uint64_t *src = G(m->iov);
    for (size_t i = 0; i < n; i++) { iov[i].iov_base = G(src[2 * i]); iov[i].iov_len = (size_t)src[2 * i + 1]; }
    struct sockaddr_storage addr;
    socklen_t alen = 0;
    if (m->name && m->namelen) r = to_host(PROC(ctx), G(m->name), m->namelen, &addr, &alen);
    char control[CMSG_SPACE(sizeof(int) * 64)];
    size_t clen = 0;
    struct md_file *passed[64];
    int npassed = 0;
    for (uint64_t off = 0; !r && m->control && off + sizeof(struct linux_cmsghdr) <= m->controllen;) {
        const struct linux_cmsghdr *c = (const void *)((const char *)G(m->control) + off);
        if (c->len < sizeof(*c)) break;
        if (c->level == 1 && c->type == 1) {  // SCM_RIGHTS
            size_t count = (c->len - sizeof(*c)) / sizeof(int);
            const int *fds = (const int *)(c + 1);
            struct cmsghdr *h = (struct cmsghdr *)(control + clen);
            h->cmsg_level = SOL_SOCKET;
            h->cmsg_type = SCM_RIGHTS;
            h->cmsg_len = CMSG_LEN(count * sizeof(int));
            for (size_t i = 0; i < count && npassed < 64; i++) {
                struct md_file *pf = md_fd_get(PROC(ctx), fds[i]);
                if (!pf || pf->kind != MD_FILE_HOST) { if (pf) md_file_unref(pf); r = -MD_EOPNOTSUPP; break; }
                ((int *)CMSG_DATA(h))[i] = pf->host_fd;
                passed[npassed++] = pf;
            }
            clen += CMSG_SPACE(count * sizeof(int));
        }
        off += (c->len + 7) & ~7ull;
    }
    if (!r && !(a2 & 0x40)) r = md_wait_writable(f);
    if (!r) {
        struct msghdr hm = {alen ? &addr : NULL, alen, iov, (int)n, clen ? control : NULL, (socklen_t)clen, 0};
        r = sendmsg(f->host_fd, &hm, host_msg_flags(a2));
        if (r < 0) r = errno == EPIPE ? (md_signal_raise_thread(ctx, 13), -MD_EPIPE) : HOSTERR();
    }
    for (int i = 0; i < npassed; i++) md_file_unref(passed[i]);
    md_file_unref(f);
    return r;
}

SYS(recvmsg) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    struct linux_msghdr *m = G(a1);
    struct iovec iov[64];
    size_t n = m->iovlen < 64 ? (size_t)m->iovlen : 64;
    const uint64_t *src = G(m->iov);
    for (size_t i = 0; i < n; i++) { iov[i].iov_base = G(src[2 * i]); iov[i].iov_len = (size_t)src[2 * i + 1]; }
    if (!(a2 & 0x40)) r = md_wait_readable(f);
    if (r) { md_file_unref(f); return r; }
    struct sockaddr_storage addr;
    char control[CMSG_SPACE(sizeof(int) * 64)];
    struct msghdr hm = {&addr, sizeof(addr), iov, (int)n, m->control ? control : NULL,
                        m->control ? (socklen_t)sizeof(control) : 0, 0};
    r = recvmsg(f->host_fd, &hm, host_msg_flags(a2));
    if (r < 0) { r = HOSTERR(); md_file_unref(f); return r; }
    if (m->name && m->namelen) {
        uint32_t cap = m->namelen;
        m->namelen = hm.msg_namelen ? to_linux((struct sockaddr *)&addr, hm.msg_namelen, G(m->name), cap) : 0;
    }
    uint64_t out = 0;
    for (struct cmsghdr *h = hm.msg_controllen ? CMSG_FIRSTHDR(&hm) : NULL; h; h = CMSG_NXTHDR(&hm, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        size_t need = sizeof(struct linux_cmsghdr) + count * sizeof(int);
        if (out + need > m->controllen) { m->flags |= 0x8; break; }  // MSG_CTRUNC
        struct linux_cmsghdr *c = (void *)((char *)G(m->control) + out);
        c->len = need;
        c->level = 1;
        c->type = 1;
        for (size_t i = 0; i < count; i++) {
            int hfd = ((int *)CMSG_DATA(h))[i];
            fcntl(hfd, F_SETFD, FD_CLOEXEC);
            struct md_file *nf = md_file_host(hfd, 2, NULL);
            ((int *)(c + 1))[i] = nf ? md_fd_install(PROC(ctx), nf, 0, a2 & 0x40000000) : -1;  // MSG_CMSG_CLOEXEC
        }
        out += (need + 7) & ~7ull;
    }
    m->controllen = out;
    m->flags = (hm.msg_flags & MSG_TRUNC) ? 0x20 : 0;
    md_file_unref(f);
    return r;
}

SYS(shutdown) {
    UNUSED_ARGS;
    long r;
    struct md_file *f = sock(ctx, a0, &r);
    if (!f) return r;
    r = shutdown(f->host_fd, (int)a1) ? HOSTERR() : 0;
    md_file_unref(f);
    return r;
}

void md_sys_init_net(void) {
    REG(198, socket); REG(199, socketpair); REG(200, bind); REG(201, listen); REG(202, accept); REG(242, accept4);
    REG(203, connect); REG(204, getsockname); REG(205, getpeername); REG(206, sendto); REG(207, recvfrom);
    REG(208, setsockopt); REG(209, getsockopt); REG(210, shutdown); REG(211, sendmsg); REG(212, recvmsg);
}
