#define _GNU_SOURCE
#include "vfs.h"
#include "devices.h"
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "pinguin.h"
#include "procs.h"
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define HOSTERR() (-pinguin_host_errno_to_linux(errno))

const char *pinguin_vfs_host_rel(const char *guest_abs) {
    while (*guest_abs == '/') guest_abs++;
    return *guest_abs ? guest_abs : ".";
}

typedef struct { char *part[512]; int n; } path_stack;

static int split_into(const char *path, char *storage, char **parts, int max) {
    int n = 0;
    strcpy(storage, path);
    for (char *save = NULL, *tok = strtok_r(storage, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (n == max) return -PINGUIN_ENAMETOOLONG;
        parts[n++] = tok;
    }
    return n;
}

static void join(const path_stack *st, int count, char out[PINGUIN_PATH_MAX]) {
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; i < count; i++) {
        size_t k = strlen(st->part[i]);
        if (len + k + 2 >= PINGUIN_PATH_MAX) break;
        out[len++] = '/';
        memcpy(out + len, st->part[i], k);
        len += k;
        out[len] = '\0';
    }
    if (!len) strcpy(out, "/");
}

#define SYS_CPU "/sys/devices/system/cpu"

static bool is_sys_cpu(const char *abs) {
    size_t n = strlen(SYS_CPU);
    return !strncmp(abs, SYS_CPU, n) && (abs[n] == '\0' || abs[n] == '/');
}

// /sys/devices and /sys/devices/system, which lead to it whether the root has them or not.
static bool leads_to_sys_cpu(const char *abs) {
    size_t n = strlen(abs);
    return n > 1 && !strncmp(SYS_CPU, abs, n) && SYS_CPU[n] == '/';
}

static bool is_virtual_dir(const char *abs) {
    return (!strncmp(abs, "/proc", 5) && (abs[5] == '\0' || abs[5] == '/')) || is_sys_cpu(abs);
}

static char *sys_cpu(const char *abs, bool listing, size_t *len);

// `base` and `path` joined, without "." and empty components. A ".." in `path` takes away the component before it when
// that one is base's and pop_base says so: base is a resolved directory (the cwd, a directory's descriptor), with no
// link in it, so its parent is the one Linux finds. A component of `path` itself is taken away when plain_dir says the
// path up to it is a directory with no link on the way. -1 for any other "..", whose result depends on whether the
// component before it is a link, or for a result too long. Unreal Engine 3 games open thousands of files as
// "../../Game/Cooked/x.upk" from their binary's directory, or as that directory's absolute path followed by
// "../../Game/...", and each walked one name at a time (Rocket League: 13 host lookups and 1.5 ms a path, with no
// cache, ~40 s of its start).
static int join_lexically(const char *base, const char *path, bool pop_base, bool (*plain_dir)(void *, const char *),
                          void *arg, char out[PINGUIN_PATH_MAX]) {
    size_t len = 0, starts[512];
    int n = 0, from_base = 0;
    const char *sources[2] = {base, path};
    for (int s = 0; s < 2; s++) {
        for (const char *c = sources[s]; *c;) {
            while (*c == '/') c++;
            const char *end = c;
            while (*end && *end != '/') end++;
            size_t k = (size_t)(end - c);
            if (!k) break;
            if (k == 2 && c[0] == '.' && c[1] == '.') {
                if (s == 0) return -1;
                if (n > from_base) {
                    out[len] = '\0';
                    if (!plain_dir || !plain_dir(arg, out)) return -1;
                } else if (!pop_base) {
                    return -1;
                }
                if (n) len = starts[--n];  // ".." at the root stays there
                if (from_base > n) from_base = n;
            } else if (k != 1 || c[0] != '.') {
                if (len + k + 2 >= PINGUIN_PATH_MAX || n == 512) return -1;
                starts[n++] = len;
                out[len++] = '/';
                memcpy(out + len, c, k);
                len += k;
            }
            c = end;
        }
        if (s == 0) from_base = n;
    }
    out[len] = '\0';
    if (!len) strcpy(out, "/");
    return 0;
}

static bool under(const char *abs, const char *dir) {
    size_t n = strlen(dir);
    return !strncmp(abs, dir, n) && (abs[n] == '\0' || abs[n] == '/');
}

static __thread struct {
    bool valid;
    int root_fd, err;
    struct stat st;
    char abs[PINGUIN_PATH_MAX];
} last_lookup;

bool pinguin_vfs_take_lookup(const struct pinguin_proc *p, const char *abs, struct stat *st, int *err) {
    if (!last_lookup.valid || last_lookup.root_fd != p->root_fd || strcmp(last_lookup.abs, abs)) return false;
    last_lookup.valid = false;
    *err = last_lookup.err;
    if (!*err) *st = last_lookup.st;
    return true;
}

// How the last resolve on this thread went, for pinguin_vfs_lookup_report: answered from an earlier lookup, one host
// lookup, or a walk one name at a time (with its host lookups and the links it followed).
static __thread struct { bool cached, quick, walked; unsigned lookups, links; } resolve_seen;
static struct { _Atomic uint64_t cached, cached_ns, quick, quick_ns, walks, walk_ns, walk_lookups, walks_through_links; } resolves;

static uint64_t resolve_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// What one host lookup found for a path without links, kept so the same path asked again costs nothing: Mono stats
// every directory of a path and some files thousands of times while a game loads, at 50-120 us a lookup on iOS.
// The guest's own changes drop what they may have made wrong (pinguin_vfs_forget, pinguin_vfs_forget_path). Changes
// the guest's calls do not show (the host app writing into the root, writes through shared mappings, another name for
// the same file) are seen once an entry is LOOKUP_TTL_NS old.
enum { LOOKUP_SLOTS = 1024, LOOKUP_PATH = 232 };
#define LOOKUP_TTL_NS 1000000000ull
static struct cached_lookup {
    uint64_t gen, born;
    uint32_t hash;
    int root_fd, err;
    struct stat st;
    char abs[LOOKUP_PATH];
} lookup_cache[LOOKUP_SLOTS];
static pthread_mutex_t lookup_lock = PTHREAD_MUTEX_INITIALIZER;
// gen: entries from an older one are gone. changes: counts every forget, so a lookup that raced one is not kept.
static uint64_t lookup_gen = 1, lookup_changes;

static uint32_t lookup_hash(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static bool lookup_matches(const struct cached_lookup *c, int root_fd, const char *abs, size_t len, uint32_t h) {
    return c->gen == lookup_gen && c->hash == h && c->root_fd == root_fd && !memcmp(c->abs, abs, len + 1);
}

// Fills *st and *err and answers true when the path's status is known; otherwise answers false with the count of
// changes so far in *changes, for lookup_keep.
static bool lookup_find(int root_fd, const char *abs, size_t len, uint32_t h, uint64_t now, struct stat *st, int *err,
                        uint64_t *changes) {
    if (len >= LOOKUP_PATH) return false;
    struct cached_lookup *c = &lookup_cache[h % LOOKUP_SLOTS];
    pthread_mutex_lock(&lookup_lock);
    bool hit = lookup_matches(c, root_fd, abs, len, h) && now - c->born < LOOKUP_TTL_NS;
    if (hit) {
        *err = c->err;
        if (!c->err) *st = c->st;
    }
    *changes = lookup_changes;
    pthread_mutex_unlock(&lookup_lock);
    return hit;
}

static void lookup_keep(int root_fd, const char *abs, size_t len, uint32_t h, uint64_t now, uint64_t changes,
                        const struct stat *st, int err) {
    if (len >= LOOKUP_PATH) return;
    struct cached_lookup *c = &lookup_cache[h % LOOKUP_SLOTS];
    pthread_mutex_lock(&lookup_lock);
    if (changes == lookup_changes) {
        c->gen = lookup_gen;
        c->born = now;
        c->hash = h;
        c->root_fd = root_fd;
        c->err = err;
        if (!err) c->st = *st;
        memcpy(c->abs, abs, len + 1);
    }
    pthread_mutex_unlock(&lookup_lock);
}

void pinguin_vfs_forget(void) {
    pthread_mutex_lock(&lookup_lock);
    lookup_gen++;
    lookup_changes++;
    pthread_mutex_unlock(&lookup_lock);
}

void pinguin_vfs_forget_path(const char *abs) {
    if (!abs) return;
    size_t len = strlen(abs);
    if (len >= LOOKUP_PATH) return;
    uint32_t h = lookup_hash(abs, len);
    struct cached_lookup *c = &lookup_cache[h % LOOKUP_SLOTS];
    pthread_mutex_lock(&lookup_lock);
    if (c->hash == h && !memcmp(c->abs, abs, len + 1)) c->gen = 0;
    lookup_changes++;
    pthread_mutex_unlock(&lookup_lock);
}

static int resolve(struct pinguin_proc *p, int dirfd, const char *path, int flags, char out[PINGUIN_PATH_MAX]);

int pinguin_vfs_resolve(struct pinguin_proc *p, int dirfd, const char *path, int flags, char out[PINGUIN_PATH_MAX]) {
    resolve_seen.cached = resolve_seen.quick = resolve_seen.walked = false;
    resolve_seen.lookups = resolve_seen.links = 0;
    uint64_t began = resolve_now_ns();
    int r = resolve(p, dirfd, path, flags, out);
    uint64_t ns = resolve_now_ns() - began;
    if (resolve_seen.cached) {
        atomic_fetch_add_explicit(&resolves.cached, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&resolves.cached_ns, ns, memory_order_relaxed);
    } else if (resolve_seen.quick) {
        atomic_fetch_add_explicit(&resolves.quick, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&resolves.quick_ns, ns, memory_order_relaxed);
    } else if (resolve_seen.walked) {
        atomic_fetch_add_explicit(&resolves.walks, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&resolves.walk_ns, ns, memory_order_relaxed);
        atomic_fetch_add_explicit(&resolves.walk_lookups, resolve_seen.lookups, memory_order_relaxed);
        if (resolve_seen.links) atomic_fetch_add_explicit(&resolves.walks_through_links, 1, memory_order_relaxed);
    }
    return r;
}

void pinguin_vfs_lookup_report(char *out, size_t cap) {
    uint64_t cached = atomic_exchange(&resolves.cached, 0), cached_ns = atomic_exchange(&resolves.cached_ns, 0);
    uint64_t quick = atomic_exchange(&resolves.quick, 0), quick_ns = atomic_exchange(&resolves.quick_ns, 0);
    uint64_t walks = atomic_exchange(&resolves.walks, 0), walk_ns = atomic_exchange(&resolves.walk_ns, 0);
    uint64_t lookups = atomic_exchange(&resolves.walk_lookups, 0), links = atomic_exchange(&resolves.walks_through_links, 0);
    out[0] = 0;
    if (!cached && !quick && !walks) return;
    snprintf(out, cap, "%llu known from an earlier lookup (%.1f us each), %llu in one host lookup (%.0f us each), %llu "
                       "walked one name at a time (%.1f host lookups and %.0f us each; %llu through links)",
             (unsigned long long)cached, cached ? (double)cached_ns / 1e3 / (double)cached : 0.0, (unsigned long long)quick, quick ? (double)quick_ns / 1e3 / (double)quick : 0.0, (unsigned long long)walks,
             walks ? (double)lookups / (double)walks : 0.0, walks ? (double)walk_ns / 1e3 / (double)walks : 0.0,
             (unsigned long long)links);
}

// For join_lexically: whether `abs` is a directory reached without a link, from the lookup cache, whose entries come
// from host lookups that met no link, or from one such lookup, kept there. "/a/b/Linux/../.." then costs one lookup of
// the directory now and then instead of a walk of every path that goes through it.
static bool plain_dir(void *arg, const char *abs) {
    struct pinguin_proc *p = arg;
    if (is_virtual_dir(abs) || under(abs, "/dev")) return false;
    size_t len = strlen(abs);
    uint32_t h = lookup_hash(abs, len);
    uint64_t now = resolve_now_ns(), changes;
    struct stat st;
    int err;
    if (!lookup_find(p->root_fd, abs, len, h, now, &st, &err, &changes)) {
        int missing = pinguin_host_lookup_without_links(p->root_fd, pinguin_vfs_host_rel(abs), &st);
        if (missing && errno != ENOENT) return false;  // a link on the way: the walk follows it
        err = missing ? ENOENT : 0;
        lookup_keep(p->root_fd, abs, len, h, now, changes, &st, err);
    }
    return !err && S_ISDIR(st.st_mode);
}

static int resolve(struct pinguin_proc *p, int dirfd, const char *path, int flags, char out[PINGUIN_PATH_MAX]) {
    last_lookup.valid = false;
    if (!path) return -PINGUIN_EFAULT;
    if (strlen(path) >= PINGUIN_PATH_MAX) return -PINGUIN_ENAMETOOLONG;
    char base[PINGUIN_PATH_MAX];
    bool in_root = flags & PINGUIN_IN_ROOT;
    if (path[0] == '/' && !in_root) {
        strcpy(base, "/");
    } else if (dirfd == PINGUIN_AT_FDCWD) {
        snprintf(base, sizeof(base), "%s", p->cwd);
    } else {
        struct pinguin_file *f = pinguin_fd_get(p, dirfd);
        if (!f) return -PINGUIN_EBADF;
        if (!f->guest_path) { pinguin_file_unref(f); return -PINGUIN_ENOTDIR; }
        snprintf(base, sizeof(base), "%s", f->guest_path);
        pinguin_file_unref(f);
    }
    // Most paths have no symbolic link in them. When the host finds the joined path without meeting one, or finds a
    // component missing before meeting one, that path is the walk's result, for one host lookup instead of one per
    // component (iOS checks its sandbox at every lookup). /proc and /dev have entries the root lacks.
    // A ".." may take away base's components, except under in_root (which ".." does not leave) and in /proc and /dev,
    // whose entries the walk makes up.
    bool pop_base = !in_root && !is_virtual_dir(base) && !under(base, "/dev");
    if (!join_lexically(base, path, pop_base, plain_dir, p, out) && !is_virtual_dir(out) && !under(out, "/dev")) {
        size_t len = strlen(out);
        uint32_t h = lookup_hash(out, len);
        uint64_t now = resolve_now_ns(), changes;
        bool known = lookup_find(p->root_fd, out, len, h, now, &last_lookup.st, &last_lookup.err, &changes);
        if (!known) {
            int found = pinguin_host_lookup_without_links(p->root_fd, pinguin_vfs_host_rel(out), &last_lookup.st);
            if (found && errno != ENOENT) goto walk;
            last_lookup.err = found ? ENOENT : 0;
            lookup_keep(p->root_fd, out, len, h, now, changes, &last_lookup.st, last_lookup.err);
        }
        // Kept for the stat or access check that asked: on iOS each lookup costs tens of microseconds.
        last_lookup.root_fd = p->root_fd;
        memcpy(last_lookup.abs, out, len + 1);
        last_lookup.valid = true;
        if (known) resolve_seen.cached = true;
        else resolve_seen.quick = true;
        return 0;
    }
walk:
    resolve_seen.walked = true;
    static __thread char work[PINGUIN_PATH_MAX * 2], link_buf[PINGUIN_PATH_MAX];
    char base_store[PINGUIN_PATH_MAX], rel_store[PINGUIN_PATH_MAX];
    path_stack st = {0};
    char *queue[1024];
    int qn = 0;
    // Queue holds remaining components; st holds resolved components (pointers into stable storage).
    char *names_storage = malloc((size_t)PINGUIN_PATH_MAX * 48);
    if (!names_storage) return -PINGUIN_ENOMEM;
    size_t names_used = 0;
#define KEEP(s) ({ size_t _l = strlen(s) + 1; char *_d = names_storage + names_used; \
                   if (names_used + _l > (size_t)PINGUIN_PATH_MAX * 48) { free(names_storage); return -PINGUIN_ENAMETOOLONG; } \
                   memcpy(_d, s, _l); names_used += _l; _d; })
    char *bparts[512];
    int bn = split_into(base, base_store, bparts, 512);
    if (bn < 0) { free(names_storage); return bn; }
    for (int i = 0; i < bn; i++) st.part[st.n++] = KEEP(bparts[i]);
    int floor = in_root ? bn : 0;  // components that ".." and absolute links do not leave
    char *rparts[512];
    int rn = split_into(path, rel_store, rparts, 512);
    if (rn < 0) { free(names_storage); return rn; }
    for (int i = 0; i < rn; i++) queue[qn++] = KEEP(rparts[i]);
    int head = 0, links = 0;
    bool trailing_slash = path[0] && path[strlen(path) - 1] == '/';
    while (head < qn) {
        char *c = queue[head++];
        if (!strcmp(c, ".")) continue;
        if (!strcmp(c, "..")) { if (st.n > floor) st.n--; continue; }
        bool last = head == qn;
        st.part[st.n++] = c;
        if (st.n >= 511) { free(names_storage); return -PINGUIN_ENAMETOOLONG; }
        if (last && !(flags & PINGUIN_FOLLOW_LAST) && !trailing_slash) break;
        join(&st, st.n, work);
        if (is_virtual_dir(work)) continue;
        struct stat s;
        resolve_seen.lookups++;
        if (fstatat(p->root_fd, pinguin_vfs_host_rel(work), &s, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT && (last || !strcmp(work, "/dev") || pinguin_device_at(work) < 0 || leads_to_sys_cpu(work))) {
                if (last) break;
                continue;  // the device and CPU files are synthesized even when the root has no /dev or /sys
            }
            int err = HOSTERR();
            free(names_storage);
            return err;
        }
        if (S_ISLNK(s.st_mode)) {
            if (++links > 40) { free(names_storage); return -PINGUIN_ELOOP; }
            resolve_seen.links++;
            ssize_t n = readlinkat(p->root_fd, pinguin_vfs_host_rel(work), link_buf, sizeof(link_buf) - 1);
            if (n < 0) { int err = HOSTERR(); free(names_storage); return err; }
            link_buf[n] = '\0';
            st.n--;
            if (link_buf[0] == '/') st.n = floor;
            char tmp[PINGUIN_PATH_MAX];
            char *lparts[512];
            int ln = split_into(link_buf, tmp, lparts, 512);
            if (ln < 0 || qn - head + ln > 1000) { free(names_storage); return -PINGUIN_ENAMETOOLONG; }
            // Replace the consumed prefix with the link's components.
            char *rest[1024];
            int rcount = 0;
            for (int i = head; i < qn; i++) rest[rcount++] = queue[i];
            qn = 0;
            for (int i = 0; i < ln; i++) queue[qn++] = KEEP(lparts[i]);
            for (int i = 0; i < rcount; i++) queue[qn++] = rest[i];
            head = 0;
            continue;
        }
        if (!last && !S_ISDIR(s.st_mode)) { free(names_storage); return -PINGUIN_ENOTDIR; }
    }
    join(&st, st.n, out);
    free(names_storage);
#undef KEEP
    return 0;
}

// ---- /proc and /dev ----

static long self_pid(const char *abs, const char **rest, struct pinguin_proc *p) {
    if (strncmp(abs, "/proc/", 6)) return -1;  // "/proc" itself, or /sys
    if (!strncmp(abs, "/proc/self", 10) && (abs[10] == '/' || !abs[10])) { *rest = abs + 10; return p->pid; }
    if (!strncmp(abs, "/proc/thread-self", 17) && (abs[17] == '/' || !abs[17])) { *rest = abs + 17; return p->pid; }
    char *end;
    long pid = strtol(abs + 6, &end, 10);
    if (end != abs + 6 && (*end == '/' || !*end)) { *rest = end; return pid; }
    return -1;
}

// The process a /proc/<pid> path names: the caller, another live guest process, or NULL.
static struct pinguin_proc *proc_of(struct pinguin_proc *p, long pid) {
    if (pid < 0) return NULL;
    if (pid == p->pid) return pinguin_proc_ref(p);
    struct pinguin_proc *q = pinguin_procs_find((int)pid);
    if (q && q->state == PINGUIN_PROC_ZOMBIE) { pinguin_proc_unref(q); return NULL; }
    return q;
}

static bool is_socket(struct pinguin_file *f) {
    struct stat s;
    return f->kind == PINGUIN_FILE_HOST && f->host_fd >= 0 && !fstat(f->host_fd, &s) && S_ISSOCK(s.st_mode);
}

// ---- /proc/net/tcp and tcp6: the guest's TCP sockets, with their open file's serial as the inode ----

struct tcp_list { char *buf; size_t len, cap; bool v6; int row; uint64_t *seen; size_t nseen, capseen; };

static void tcp_append(struct tcp_list *l, const char *text) {
    size_t n = strlen(text);
    if (l->len + n + 1 > l->cap) {
        size_t cap = (l->cap + n + 1) * 2;
        char *grown = realloc(l->buf, cap);
        if (!grown) return;
        l->buf = grown;
        l->cap = cap;
    }
    memcpy(l->buf + l->len, text, n + 1);
    l->len += n;
}

static void tcp_address(char *out, size_t cap, const struct sockaddr_storage *a) {
    // Linux prints each 32-bit word of the address as the host reads it, then the port in hex.
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)a;
        snprintf(out, cap, "%08X:%04X", (unsigned)in->sin_addr.s_addr, ntohs(in->sin_port));
    } else {
        const struct sockaddr_in6 *in6 = (const void *)a;
        uint32_t w[4];
        memcpy(w, &in6->sin6_addr, sizeof(w));
        snprintf(out, cap, "%08X%08X%08X%08X:%04X", w[0], w[1], w[2], w[3], ntohs(in6->sin6_port));
    }
}

static void tcp_add_file(struct tcp_list *l, struct pinguin_file *f) {
    if (!is_socket(f)) return;
    for (size_t i = 0; i < l->nseen; i++) if (l->seen[i] == f->serial) return;  // shared after fork or dup
    int type = 0;
    socklen_t tl = sizeof(type);
    if (getsockopt(f->host_fd, SOL_SOCKET, SO_TYPE, &type, &tl) || type != SOCK_STREAM) return;
    struct sockaddr_storage local = {0}, remote = {0};
    socklen_t ll = sizeof(local), rl = sizeof(remote);
    if (getsockname(f->host_fd, (struct sockaddr *)&local, &ll)) return;
    if (local.ss_family != (l->v6 ? AF_INET6 : AF_INET)) return;
    int state = 0x07;  // CLOSE
    if (!getpeername(f->host_fd, (struct sockaddr *)&remote, &rl)) state = 0x01;  // ESTABLISHED
    else {
        int listening = 0;
        socklen_t al = sizeof(listening);
        if (!getsockopt(f->host_fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &al) && listening) state = 0x0A;  // LISTEN
        memset(&remote, 0, sizeof(remote));
        remote.ss_family = local.ss_family;
    }
    if (l->nseen == l->capseen) {
        size_t cap = l->capseen ? l->capseen * 2 : 64;
        uint64_t *grown = realloc(l->seen, cap * sizeof(*grown));
        if (!grown) return;
        l->seen = grown;
        l->capseen = cap;
    }
    l->seen[l->nseen++] = f->serial;
    char la[64], ra[64], row[256];
    tcp_address(la, sizeof(la), &local);
    tcp_address(ra, sizeof(ra), &remote);
    snprintf(row, sizeof(row), "%4d: %s %s %02X 00000000:00000000 00:00000000 00000000  1000        0 %llu 1 "
             "0000000000000000 20 4 30 10 -1\n", l->row++, la, ra, state, (unsigned long long)f->serial);
    tcp_append(l, row);
}

static void tcp_add_proc(struct pinguin_proc *q, void *arg) {
    if (q->state == PINGUIN_PROC_ZOMBIE || !q->fds) return;
    pthread_mutex_lock(&q->fds->lock);
    for (int fd = 0; fd < PINGUIN_MAX_FDS; fd++) if (q->fds->files[fd]) tcp_add_file(arg, q->fds->files[fd]);
    pthread_mutex_unlock(&q->fds->lock);
}

static char *format_tcp(bool v6, size_t *len) {
    struct tcp_list l = {.v6 = v6};
    tcp_append(&l, v6 ? "  sl  local_address                         remote_address                        st tx_queue "
                        "rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
                      : "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout "
                        "inode\n");
    pinguin_procs_for_each(tcp_add_proc, &l);
    free(l.seen);
    *len = l.len;
    return l.buf;
}

bool pinguin_vfs_is_special(const char *abs) {
    return is_virtual_dir(abs) || !strncmp(abs, "/dev/", 5);
}

// below_4g: only what lies below 4 GiB, for a 32-bit x86 program whichever process it reads.
static char *format_maps(struct pinguin_proc *p, bool below_4g, size_t *len) {
    size_t cap = 4096 + p->nmaps * 80, n = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    pthread_mutex_lock(&p->lock);
    // Mappings in the low 4 GiB aperture are recorded at their host address and listed at the one the program uses,
    // first: the host keeps its own low 4 GiB empty, so everything else lies above them and the list stays in order
    // (without an aperture, the mappings below 4 GiB come first anyway). A 32-bit x86 program sees only those, as
    // under a 32-bit kernel.
    uint64_t base = p->low_base, top = base + (1ull << 32);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < p->nmaps && n + 100 < cap; i++) {
            const struct pinguin_mapping *m = &p->maps[i];
            bool low = base ? m->start >= base && m->end <= top : m->end <= (1ull << 32);
            if (low != (pass == 0) || (pass == 1 && below_4g)) continue;
            uint64_t shift = low ? base : 0;
            // At least 8 hexadecimal digits, as the kernel writes them (seq_put_hex_ll(..., 8)): a 32-bit program only
            // ever sees 8, and a parser may count on it. Wider when the address needs it.
            n += (size_t)snprintf(out + n, cap - n, "%08llx-%08llx %c%c%cp 00000000 00:00 0\n",
                                  (unsigned long long)(m->start - shift), (unsigned long long)(m->end - shift),
                                  m->prot & 1 ? 'r' : '-', m->prot & 2 ? 'w' : '-', m->prot & 4 ? 'x' : '-');
        }
    }
    pthread_mutex_unlock(&p->lock);
    *len = n;
    return out;
}

static char *synthesize(struct pinguin_proc *p, const char *abs, size_t *len) {
    char buf[4096];
    if (is_sys_cpu(abs)) return sys_cpu(abs, false, len);
    const char *rest = "";
    long pid = !strncmp(abs, "/proc/", 6) ? self_pid(abs, &rest, p) : -1;
    if (!strcmp(abs, "/proc/net/tcp") || (pid >= 0 && !strcmp(rest, "/net/tcp"))) return format_tcp(false, len);
    if (!strcmp(abs, "/proc/net/tcp6") || (pid >= 0 && !strcmp(rest, "/net/tcp6"))) return format_tcp(true, len);
    if (pid >= 0) {
        // Files under /proc/<pid> describe that process (lsof reads other processes' stat and fd links).
        struct pinguin_proc *q __attribute__((cleanup(pinguin_proc_drop))) = proc_of(p, pid);
        if (!q) return NULL;
        const char *comm = strrchr(q->exe, '/') ? strrchr(q->exe, '/') + 1 : q->exe;
        if (!strcmp(rest, "/maps")) {
            // A 32-bit x86 program reading another process's maps (its launch script's, a crash reporter's) sees what
            // it would under a 32-bit kernel too. The first few such reads are logged, with whose maps they were.
            static _Atomic int told;
            if (p->x86_32 && atomic_fetch_add(&told, 1) < 8)
                pinguin_log(p, "pid %d (32-bit x86) reads the maps of pid %d%s", p->pid, q->pid,
                            q->x86_32 ? "" : ", a 64-bit process: shown below 4 GiB only");
            return format_maps(q, q->x86_32 || p->x86_32, len);
        }
        if (!strcmp(rest, "/comm")) {
            snprintf(buf, sizeof(buf), "%.15s\n", comm);
        } else if (!strcmp(rest, "/stat")) {
            int nice = __atomic_load_n(&q->nice, __ATOMIC_RELAXED);
            snprintf(buf, sizeof(buf), "%ld (%.15s) R %d %d %d 0 -1 4194304 0 0 0 0 0 0 0 0 %d %d 1 0 0 0 0\n", pid,
                     comm, q->ppid, q->pgid, q->sid, 20 + nice, nice);
        } else if (!strcmp(rest, "/status")) {
            snprintf(buf, sizeof(buf), "Name:\t%.15s\nState:\tR (running)\nTgid:\t%ld\nPid:\t%ld\nPPid:\t%d\n"
                     "Uid:\t1000\t1000\t1000\t1000\nGid:\t1000\t1000\t1000\t1000\nThreads:\t%d\n"
                     "VmRSS:\t65536 kB\nCpus_allowed_list:\t0-%ld\n",
                     comm, pid, pid, q->ppid, q->nthreads, sysconf(_SC_NPROCESSORS_ONLN) - 1);
        } else if (!strcmp(rest, "/cmdline") || !strcmp(rest, "/environ")) {
            buf[0] = '\0';
        } else if (!strcmp(rest, "/limits")) {
            snprintf(buf, sizeof(buf), "Limit                     Soft Limit           Hard Limit           Units\n"
                     "Max open files            1024                 1024                 files\n");
        } else {
            return NULL;
        }
    } else if (!strcmp(abs, "/proc/cpuinfo")) {
        size_t n = 0;
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        for (long i = 0; i < cpus && n + 300 < sizeof(buf); i++)
            n += (size_t)snprintf(buf + n, sizeof(buf) - n,
                                  "processor\t: %ld\nBogoMIPS\t: 48.00\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 "
                                  "atomics fphp asimdhp cpuid asimdrdm jscvt fcma lrcpc dcpop sha3 asimddp sha512 asimdfhm "
                                  "dit uscat ilrcpc flagm ssbs sb paca pacg dcpodp flagm2 frint\nCPU implementer\t: 0x61\n"
                                  "CPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0x000\nCPU revision\t: 0\n\n", i);
    } else if (!strcmp(abs, "/proc/meminfo")) {
        uint64_t total, available;
        pinguin_host_memory_info(&total, &available);
        snprintf(buf, sizeof(buf), "MemTotal:      %9llu kB\nMemFree:       %9llu kB\n"
                 "MemAvailable:  %9llu kB\nBuffers:               0 kB\nCached:                0 kB\n"
                 "SwapTotal:             0 kB\nSwapFree:              0 kB\n",
                 (unsigned long long)(total >> 10), (unsigned long long)(available >> 10),
                 (unsigned long long)(available >> 10));
    } else if (!strcmp(abs, "/proc/version")) {
        // What uname reports (core/sys_misc.c). Steam read it 100 times a second while it was missing.
        snprintf(buf, sizeof(buf), "Linux version 6.6.0-pinguin (pinguin@pinguin) #1 SMP PREEMPT\n");
    } else if (!strcmp(abs, "/proc/sys/kernel/osrelease")) {
        snprintf(buf, sizeof(buf), "6.6.0-pinguin\n");
    } else if (!strcmp(abs, "/proc/sys/kernel/pid_max")) {
        snprintf(buf, sizeof(buf), "4194304\n");
    } else if (!strcmp(abs, "/proc/sys/vm/overcommit_memory")) {
        snprintf(buf, sizeof(buf), "0\n");
    } else if (!strcmp(abs, "/proc/loadavg")) {
        snprintf(buf, sizeof(buf), "0.00 0.00 0.00 1/1 1\n");
    } else if (!strcmp(abs, "/proc/uptime")) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        snprintf(buf, sizeof(buf), "%lld.%02ld 0.00\n", (long long)t.tv_sec, t.tv_nsec / 10000000);
    } else if (!strcmp(abs, "/proc/stat")) {
        size_t n = (size_t)snprintf(buf, sizeof(buf), "cpu  0 0 0 0 0 0 0 0 0 0\n");
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        for (long i = 0; i < cpus && n + 64 < sizeof(buf); i++)
            n += (size_t)snprintf(buf + n, sizeof(buf) - n, "cpu%ld 0 0 0 0 0 0 0 0 0 0\n", i);
        snprintf(buf + n, sizeof(buf) - n, "intr 0\nctxt 0\nbtime 1700000000\nprocesses 1\nprocs_running 1\nprocs_blocked 0\n");
    } else if (!strcmp(abs, "/proc/filesystems")) {
        snprintf(buf, sizeof(buf), "nodev\tproc\n\text4\n");
    } else if (!strcmp(abs, "/proc/self/mountinfo") || !strcmp(abs, "/proc/mounts")) {
        snprintf(buf, sizeof(buf), "1 1 0:1 / / rw - ext4 root rw\n");
    } else {
        return NULL;
    }
    *len = strlen(buf);
    return strdup(buf);
}

// ---- synthesized directories: names separated by newlines ----

struct name_list { char *buf; size_t len, cap; };

static void add_name(struct name_list *l, const char *name) {
    size_t n = strlen(name) + 1;
    if (l->len + n > l->cap) {
        size_t cap = l->cap ? l->cap * 2 + n : 4096 + n;
        char *grown = realloc(l->buf, cap);
        if (!grown) return;
        l->buf = grown;
        l->cap = cap;
    }
    memcpy(l->buf + l->len, name, n - 1);
    l->buf[l->len + n - 1] = '\n';
    l->len += n;
}

// /sys/devices/system/cpu, as Linux describes one package of cores without SMT: the online and present lists, and
// each core's online flag and topology. FEX counts the cpuN folders for the x86 /proc/cpuinfo and online list it
// gives programs; without them it said one core.
static char *sys_cpu(const char *abs, bool listing, size_t *len) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    if (cpus > 64) cpus = 64;
    char all[32], text[64];
    if (cpus == 1) snprintf(all, sizeof(all), "0");
    else snprintf(all, sizeof(all), "0-%ld", cpus - 1);
    unsigned long long mask = cpus == 64 ? ~0ull : (1ull << cpus) - 1;
    const char *rest = abs + strlen(SYS_CPU);
    struct name_list l = {0};
    if (!*rest) {
        if (!listing) return NULL;
        add_name(&l, "online");
        add_name(&l, "present");
        add_name(&l, "possible");
        for (long i = 0; i < cpus; i++) {
            snprintf(text, sizeof(text), "cpu%ld", i);
            add_name(&l, text);
        }
    } else if (!strcmp(rest, "/online") || !strcmp(rest, "/present") || !strcmp(rest, "/possible")) {
        if (listing) return NULL;
        snprintf(text, sizeof(text), "%s\n", all);
        l.buf = strdup(text);
    } else {
        char *end;
        if (strncmp(rest, "/cpu", 4) || rest[4] < '0' || rest[4] > '9') return NULL;
        long cpu = strtol(rest + 4, &end, 10);
        if (cpu >= cpus || (rest[4] == '0' && end != rest + 5)) return NULL;
        static const char *const topology[] = {"core_id", "physical_package_id", "die_id", "cluster_id",
                                               "thread_siblings_list", "thread_siblings", "core_cpus_list", "core_cpus",
                                               "core_siblings_list", "core_siblings", "package_cpus_list",
                                               "package_cpus", "die_cpus_list", "die_cpus", "cluster_cpus_list",
                                               "cluster_cpus"};
        const size_t count = sizeof(topology) / sizeof(topology[0]);
        if (!*end) {
            if (!listing) return NULL;
            add_name(&l, "online");
            add_name(&l, "topology");
        } else if (!strcmp(end, "/online")) {
            if (listing) return NULL;
            l.buf = strdup("1\n");
        } else if (!strcmp(end, "/topology")) {
            if (!listing) return NULL;
            for (size_t i = 0; i < count; i++) add_name(&l, topology[i]);
        } else if (!strncmp(end, "/topology/", 10)) {
            const char *name = end + 10;
            size_t i = 0;
            while (i < count && strcmp(name, topology[i])) i++;
            if (i == count || listing) return NULL;
            bool own = i < 8;  // the core itself (no SMT) for thread and core; the whole package beyond
            if (i < 4) snprintf(text, sizeof(text), "%ld\n", i == 0 ? cpu : 0);
            else if (!strstr(name, "_list")) snprintf(text, sizeof(text), "%llx\n", own ? 1ull << cpu : mask);
            else if (own) snprintf(text, sizeof(text), "%ld\n", cpu);
            else snprintf(text, sizeof(text), "%s\n", all);
            l.buf = strdup(text);
        } else {
            return NULL;
        }
    }
    if (!l.buf) l.buf = strdup("");
    *len = listing ? l.len : strlen(l.buf);
    return l.buf;
}

static void add_pid(struct pinguin_proc *q, void *arg) {
    char name[16];
    snprintf(name, sizeof(name), "%d", q->pid);
    add_name(arg, name);
}

static char *list_dir(struct pinguin_proc *p, const char *abs, size_t *len) {
    if (is_sys_cpu(abs)) return sys_cpu(abs, true, len);
    struct name_list l = {0};
    const char *rest = "";
    long pid = !strncmp(abs, "/proc/", 6) ? self_pid(abs, &rest, p) : -1;
    char name[16];
    struct pinguin_proc *q __attribute__((cleanup(pinguin_proc_drop))) = proc_of(p, pid);
    if (!strcmp(abs, "/proc")) {
        static const char *const fixed[] = {"self", "thread-self", "cpuinfo", "meminfo", "stat", "uptime", "loadavg",
                                            "mounts", "filesystems", "sys", "net", "version"};
        for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) add_name(&l, fixed[i]);
        pinguin_procs_for_each(add_pid, &l);
    } else if (!strcmp(abs, "/proc/net")) {
        add_name(&l, "tcp");
        add_name(&l, "tcp6");
    } else if (pid >= 0 && !q) {
        return NULL;
    } else if (pid >= 0 && !*rest) {
        static const char *const fixed[] = {"exe", "cwd", "fd", "task", "maps", "comm", "stat", "status", "cmdline",
                                            "environ", "limits", "mountinfo"};
        for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) add_name(&l, fixed[i]);
    } else if (pid >= 0 && !strcmp(rest, "/task")) {
        pthread_mutex_lock(&q->lock);
        for (struct pinguin_thread *t = q->threads; t; t = t->next) {
            snprintf(name, sizeof(name), "%d", t->tid);
            add_name(&l, name);
        }
        pthread_mutex_unlock(&q->lock);
    } else if (pid >= 0 && !strcmp(rest, "/fd")) {
        pthread_mutex_lock(&q->fds->lock);
        for (int fd = 0; fd < PINGUIN_MAX_FDS; fd++) {
            if (!q->fds->files[fd]) continue;
            snprintf(name, sizeof(name), "%d", fd);
            add_name(&l, name);
        }
        pthread_mutex_unlock(&q->fds->lock);
    } else {
        return NULL;
    }
    if (!l.buf) l.buf = strdup("");
    *len = l.len;
    return l.buf;
}

// readlink copies at most len bytes and no terminator.
static int copy_link(char *out, size_t len, const char *target) {
    size_t n = strlen(target);
    if (n > len) n = len;
    memcpy(out, target, n);
    return (int)n;
}

// A /proc link's target, cut to len bytes as readlink does. *is_link is false for any other /proc entry.
static int proc_link(struct pinguin_proc *p, const char *abs, char *out, size_t len, bool *is_link) {
    *is_link = false;
    const char *rest = "";
    long pid = self_pid(abs, &rest, p);
    if (pid < 0) return 0;
    const char *target = NULL;
    char tmp[PINGUIN_PATH_MAX];
    // Linux links thread-self to <pid>/task/<tid>; the layer has no task entries to stat, so it names the process.
    if (!strcmp(abs, "/proc/self") || !strcmp(abs, "/proc/thread-self")) {
        snprintf(tmp, sizeof(tmp), "%d", p->pid);
        *is_link = true;
        return copy_link(out, len, tmp);
    }
    struct pinguin_proc *q __attribute__((cleanup(pinguin_proc_drop))) = proc_of(p, pid);
    if (!q) {
        if (!strcmp(rest, "/exe") || !strcmp(rest, "/cwd") || !strcmp(rest, "/root") || !strncmp(rest, "/fd/", 4)) {
            *is_link = true;
            return -PINGUIN_ENOENT;
        }
        return 0;
    }
    if (!strcmp(rest, "/exe")) target = q->exe;
    else if (!strcmp(rest, "/cwd")) target = q->cwd;
    else if (!strcmp(rest, "/root")) target = "/";
    else if (!strncmp(rest, "/fd/", 4)) {
        struct pinguin_file *f = pinguin_fd_get(q, atoi(rest + 4));
        *is_link = true;
        if (!f) return -PINGUIN_ENOENT;
        // As Linux names them: lsof finds a socket's process by matching socket:[inode] with /proc/net/tcp.
        if (f->guest_path) snprintf(tmp, sizeof(tmp), "%s", f->guest_path);
        else if (is_socket(f)) snprintf(tmp, sizeof(tmp), "socket:[%llu]", (unsigned long long)f->serial);
        else if (f->kind == PINGUIN_FILE_OBJECT) snprintf(tmp, sizeof(tmp), "anon_inode:[%llu]", (unsigned long long)f->serial);
        else snprintf(tmp, sizeof(tmp), "pipe:[%llu]", (unsigned long long)f->serial);
        pinguin_file_unref(f);
        target = tmp;
    }
    if (!target) return 0;
    *is_link = true;
    return copy_link(out, len, target);
}

int pinguin_vfs_readlink_special(struct pinguin_proc *p, const char *abs, char *out, size_t len, bool *handled) {
    *handled = false;
    if (!is_virtual_dir(abs)) return 0;
    *handled = true;
    bool is_link;
    int r = proc_link(p, abs, out, len, &is_link);
    if (is_link) return r;
    // Like Linux: EINVAL for an entry that is not a link, ENOENT for a missing one. glibc's realpath reads each
    // component of /proc/self/exe as a link and fails on any other error.
    struct pinguin_linux_stat st;
    bool stat_handled;
    r = pinguin_vfs_stat_special(p, abs, &st, false, &stat_handled);
    return r ? r : -PINGUIN_EINVAL;
}

int pinguin_vfs_open_special(struct pinguin_proc *p, const char *abs, int flags, struct pinguin_file **out) {
    int device = pinguin_device_at(abs);
    if (device == PINGUIN_DEVICE_INPUT_DIR || device == PINGUIN_DEVICE_SND_DIR) {
        struct pinguin_file *f = pinguin_file_host(-1, flags & ~PINGUIN_O_CLOEXEC, abs);
        if (!f) return -PINGUIN_ENOMEM;
        f->kind = PINGUIN_FILE_PROC;
        f->synthetic_dir = true;
        f->synthetic = strdup(device == PINGUIN_DEVICE_INPUT_DIR ? "event0\n" : "controlC0\npcmC0D0p\n");
        f->synthetic_len = f->synthetic ? strlen(f->synthetic) : 0;
        *out = f;
        return 0;
    }
    if (device) return pinguin_device_open(device, abs, flags, out);
    static const char *const devices[] = {"/dev/null", "/dev/zero", "/dev/urandom", "/dev/random", "/dev/tty"};
    for (unsigned i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        if (strcmp(abs, devices[i])) continue;
        const char *host = i == 3 ? "/dev/urandom" : i == 4 ? "/dev/null" : devices[i];
        int fd = open(host, pinguin_host_open_flags(flags & (PINGUIN_O_ACCMODE | PINGUIN_O_CLOEXEC)) | O_CLOEXEC);
        if (fd < 0) return HOSTERR();
        *out = pinguin_file_host(fd, flags & ~PINGUIN_O_CLOEXEC, abs);
        return *out ? 0 : -PINGUIN_ENOMEM;
    }
    const char *rest = "";
    if (!strncmp(abs, "/dev/fd/", 8) || (!strncmp(abs, "/proc/", 6) && self_pid(abs, &rest, p) >= 0 && !strncmp(rest, "/fd/", 4))) {
        int fd = atoi(!strncmp(abs, "/dev/fd/", 8) ? abs + 8 : rest + 4);
        struct pinguin_proc *q __attribute__((cleanup(pinguin_proc_drop))) =
            !strncmp(abs, "/dev/fd/", 8) ? pinguin_proc_ref(p) : proc_of(p, self_pid(abs, &rest, p));
        if (!q) return -PINGUIN_ENOENT;
        struct pinguin_file *f = pinguin_fd_get(q, fd);
        if (!f) return -PINGUIN_ENOENT;
        // Linux opens the file again, with the access mode asked for; Chromium makes read-only shared memory so.
        if (f->kind == PINGUIN_FILE_HOST && !f->object && f->host_fd >= 0) {
            int host_flags = pinguin_host_open_flags(flags & PINGUIN_O_ACCMODE) | O_CLOEXEC, copy = -1;
            char host_path[PINGUIN_PATH_MAX];
#ifdef __APPLE__
            if (f->unlink_path) copy = open(f->unlink_path, host_flags);
            else if (!fcntl(f->host_fd, F_GETPATH, host_path)) copy = open(host_path, host_flags);
#else
            snprintf(host_path, sizeof(host_path), "/proc/self/fd/%d", f->host_fd);
            copy = open(host_path, host_flags);
#endif
            // Pipes, sockets and the like have no path: a duplicate keeps the original access mode.
            if (copy < 0) copy = fcntl(f->host_fd, F_DUPFD_CLOEXEC, 0);
            struct pinguin_file *reopened = copy >= 0 ? pinguin_file_host(copy, flags & ~PINGUIN_O_CLOEXEC, f->guest_path) : NULL;
            if (reopened) reopened->host_mode = f->host_mode;
            pinguin_file_unref(f);
            if (!reopened) { if (copy >= 0) close(copy); return -PINGUIN_ENOMEM; }
            *out = reopened;
            return 0;
        }
        *out = f;
        return 0;
    }
    if (!strcmp(abs, "/dev/stdin") || !strcmp(abs, "/dev/stdout") || !strcmp(abs, "/dev/stderr")) {
        int fd = abs[5] == 'i' ? 0 : abs[8] == 'o' ? 1 : 2;
        struct pinguin_file *f = pinguin_fd_get(p, fd);
        if (!f) return -PINGUIN_ENOENT;
        *out = f;
        return 0;
    }
    if (!is_virtual_dir(abs)) return 1;
    size_t len = 0;
    bool dir = false;
    char *content = synthesize(p, abs, &len);
    if (!content) { content = list_dir(p, abs, &len); dir = content != NULL; }
    if (!content) return -PINGUIN_ENOENT;
    struct pinguin_file *f = pinguin_file_host(-1, flags & ~PINGUIN_O_CLOEXEC, abs);
    if (!f) { free(content); return -PINGUIN_ENOMEM; }
    f->kind = PINGUIN_FILE_PROC;
    f->synthetic_dir = dir;
    f->synthetic = content;
    f->synthetic_len = len;
    *out = f;
    return 0;
}

int pinguin_vfs_stat_special(struct pinguin_proc *p, const char *abs, struct pinguin_linux_stat *st, bool follow, bool *handled) {
    *handled = false;
    if (pinguin_device_at(abs)) {
        pinguin_device_stat(pinguin_device_at(abs), st);
        *handled = true;
        return 0;
    }
    if (!is_virtual_dir(abs)) return 0;
    *handled = true;
    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;
    st->st_uid = st->st_gid = 1000;
    st->st_blksize = 4096;
    if (is_sys_cpu(abs)) {
        size_t len;
        char *content = sys_cpu(abs, false, &len);
        bool dir = !content && (content = sys_cpu(abs, true, &len));
        if (!content) return -PINGUIN_ENOENT;
        free(content);
        st->st_uid = st->st_gid = 0;
        st->st_mode = dir ? S_IFDIR | 0555 : S_IFREG | 0444;
        st->st_nlink = dir ? 2 : 1;
        return 0;
    }
    const char *rest = "";
    long pid = self_pid(abs, &rest, p);
    struct pinguin_proc *q __attribute__((cleanup(pinguin_proc_drop))) = proc_of(p, pid);
    if (pid >= 0 && !q) return -PINGUIN_ENOENT;
    if (follow && q && !strncmp(rest, "/fd/", 4)) {
        // The file a descriptor link refers to; sockets, pipes and epoll/eventfd files carry their serial as the
        // inode, matching the socket:[inode] link text and /proc/net/tcp.
        struct pinguin_file *f = pinguin_fd_get(q, atoi(rest + 4));
        if (!f) return -PINGUIN_ENOENT;
        struct stat hs;
        bool sockish = is_socket(f) || !f->guest_path;
        if (f->kind == PINGUIN_FILE_HOST && f->host_fd >= 0 && !fstat(f->host_fd, &hs)) pinguin_host_stat_to_linux(&hs, st);
        else st->st_mode = f->kind == PINGUIN_FILE_OBJECT ? S_IFREG | 0600 : S_IFIFO | 0600;
        if (sockish) st->st_ino = f->serial;
        pinguin_file_unref(f);
        return 0;
    }
    char link[PINGUIN_PATH_MAX];
    bool is_link;
    // stat follows /proc/self to the process's directory; lstat sees the link.
    bool self_dir = !*rest && (!strcmp(abs, "/proc/self") || !strcmp(abs, "/proc/thread-self"));
    if (proc_link(p, abs, link, sizeof(link), &is_link) >= 0 && is_link && !(follow && self_dir)) {
        st->st_mode = S_IFLNK | 0777;
        return 0;
    }
    size_t len;
    char *content = synthesize(p, abs, &len);
    if (content) {
        free(content);
        st->st_mode = S_IFREG | 0444;
        return 0;
    }
    if (!strcmp(abs, "/proc") || !strcmp(abs, "/proc/net") ||
        (q && (!*rest || !strcmp(rest, "/fd") || !strcmp(rest, "/task") || !strcmp(rest, "/net")))) {
        st->st_mode = S_IFDIR | 0555;
        // Chromium counts threads by the link count of /proc/self/task: two plus one per thread.
        st->st_nlink = q && !strcmp(rest, "/task") ? 2 + (uint32_t)q->nthreads : 2;
        return 0;
    }
    return -PINGUIN_ENOENT;
}
