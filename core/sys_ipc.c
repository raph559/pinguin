// SysV semaphores and shared memory. Each attachment maps the same backing
// file at its own address. An i386 client needs a low address even when
// the server reading its pixels lives above 4 GiB.
#define _GNU_SOURCE
#include "host.h"
#include "family.h"
#include "linux_abi.h"
#include "pinguin_signal.h"
#include "mm.h"
#include "pipe.h"
#include "syscall.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define G(p) ((void *)(uintptr_t)(p))

enum { IPC_PRIVATE = 0, IPC_CREAT = 01000, IPC_EXCL = 02000, IPC_NOWAIT = 04000 };
enum { IPC_RMID = 0, IPC_SET = 1, IPC_STAT = 2, IPC_INFO = 3 };
enum { GETPID = 11, GETVAL = 12, GETALL = 13, GETNCNT = 14, GETZCNT = 15, SETVAL = 16, SETALL = 17 };
#define MAX_SETS 256

struct linux_ipc64_perm { int32_t key; uint32_t uid, gid, cuid, cgid, mode; uint16_t seq, pad; uint64_t unused[2]; };
struct linux_semid64_ds { struct linux_ipc64_perm perm; int64_t otime, ctime; uint64_t nsems, unused[2]; };
struct linux_shmid64_ds {
    struct linux_ipc64_perm perm;
    uint64_t segsz;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    uint64_t nattch, unused[2];
};
struct linux_sembuf { uint16_t num; int16_t op; int16_t flg; };
_Static_assert(sizeof(struct linux_ipc64_perm) == 48, "ipc64_perm");
_Static_assert(sizeof(struct linux_shmid64_ds) == 112, "shmid64_ds");

struct sem_set { bool used, removed; int32_t key; uint32_t mode; int nsems; uint16_t *values; int32_t *pids; int64_t ctime, otime; };
struct shm_seg {
    bool used, removed;
    int32_t key;
    uint32_t mode;
    uint64_t size, mapped;
    int fd;
    uint64_t nattch;
    int32_t cpid, lpid;
    int64_t ctime, atime, dtime;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct sem_set sems[MAX_SETS];
static struct shm_seg shms[MAX_SETS];

static int64_t now(void) { return (int64_t)time(NULL); }

static void fill_perm(struct linux_ipc64_perm *perm, int32_t key, uint32_t mode) {
    memset(perm, 0, sizeof(*perm));
    perm->key = key;
    perm->uid = perm->gid = perm->cuid = perm->cgid = 1000;
    perm->mode = mode & 0777;
}

// ---- semaphores ----

static struct sem_set *sem_get(uint64_t id) {
    return id < MAX_SETS && sems[id].used && !sems[id].removed ? &sems[id] : NULL;
}

SYS(semget) {
    UNUSED_ARGS;
    int32_t key = (int32_t)a0;
    int nsems = (int)a1, flags = (int)a2;
    long r = -PINGUIN_ENOSPC;
    pthread_mutex_lock(&lock);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MAX_SETS; i++) {
            if (!sems[i].used || sems[i].removed || sems[i].key != key) continue;
            r = (flags & IPC_CREAT) && (flags & IPC_EXCL) ? -PINGUIN_EEXIST : nsems > sems[i].nsems ? -PINGUIN_EINVAL : i;
            goto out;
        }
        if (!(flags & IPC_CREAT)) { r = -PINGUIN_ENOENT; goto out; }
    }
    if (nsems <= 0 || nsems > 32000) { r = -PINGUIN_EINVAL; goto out; }
    for (int i = 0; i < MAX_SETS; i++) {
        if (sems[i].used) continue;
        uint16_t *values = calloc((size_t)nsems, sizeof(*values));
        int32_t *pids = calloc((size_t)nsems, sizeof(*pids));
        if (!values || !pids) { free(values); free(pids); r = -PINGUIN_ENOMEM; goto out; }
        sems[i] = (struct sem_set){true, false, key, (uint32_t)flags, nsems, values, pids, now(), 0};
        r = i;
        goto out;
    }
out:
    pthread_mutex_unlock(&lock);
    return r;
}

static void sem_free_locked(struct sem_set *s) {
    free(s->values);
    free(s->pids);
    memset(s, 0, sizeof(*s));
}

SYS(semctl) {
    UNUSED_ARGS;
    int num = (int)a1, cmd = (int)a2 & ~0x100;  // IPC_64
    long r = 0;
    pthread_mutex_lock(&lock);
    struct sem_set *s = sem_get(a0);
    if (!s) { pthread_mutex_unlock(&lock); return -PINGUIN_EINVAL; }
    bool one = cmd == GETVAL || cmd == SETVAL || cmd == GETPID || cmd == GETNCNT || cmd == GETZCNT;
    if (one && (num < 0 || num >= s->nsems)) { pthread_mutex_unlock(&lock); return -PINGUIN_EINVAL; }
    switch (cmd) {
    case IPC_RMID:
        sem_free_locked(s);
        pthread_cond_broadcast(&changed);
        break;
    case IPC_SET:
        break;
    case IPC_STAT: {
        if (!a3) { r = -PINGUIN_EFAULT; break; }
        struct linux_semid64_ds *ds = G(pinguin_mm_low_to_host(PROC(ctx), a3));
        memset(ds, 0, sizeof(*ds));
        fill_perm(&ds->perm, s->key, s->mode);
        ds->otime = s->otime;
        ds->ctime = s->ctime;
        ds->nsems = (uint64_t)s->nsems;
        break;
    }
    case GETVAL: r = s->values[num]; break;
    case GETPID: r = s->pids[num]; break;
    case GETNCNT: case GETZCNT: r = 0; break;
    case GETALL:
        if (!a3) { r = -PINGUIN_EFAULT; break; }
        memcpy(G(pinguin_mm_low_to_host(PROC(ctx), a3)), s->values, (size_t)s->nsems * sizeof(uint16_t));
        break;
    case SETVAL:
        if ((int)a3 < 0 || (int)a3 > 32767) { r = -PINGUIN_ERANGE; break; }
        s->values[num] = (uint16_t)a3;
        s->ctime = now();
        pthread_cond_broadcast(&changed);
        break;
    case SETALL:
        if (!a3) { r = -PINGUIN_EFAULT; break; }
        memcpy(s->values, G(pinguin_mm_low_to_host(PROC(ctx), a3)), (size_t)s->nsems * sizeof(uint16_t));
        s->ctime = now();
        pthread_cond_broadcast(&changed);
        break;
    default:
        r = -PINGUIN_EINVAL;
    }
    pthread_mutex_unlock(&lock);
    return r;
}

static long semop_until(pinguin_ctx *ctx, uint64_t id, const struct linux_sembuf *ops, size_t n, int64_t timeout_ns) {
    if (n == 0 || n > 500) return -PINGUIN_EINVAL;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pthread_mutex_lock(&lock);
    for (;;) {
        struct sem_set *s = sem_get(id);
        if (!s) { pthread_mutex_unlock(&lock); return -PINGUIN_EIDRM; }
        bool ready = true, nowait = false;
        for (size_t i = 0; i < n; i++) {
            if (ops[i].num >= s->nsems) { pthread_mutex_unlock(&lock); return -PINGUIN_EFBIG; }
            int value = s->values[ops[i].num];
            if ((ops[i].op < 0 && value < -ops[i].op) || (ops[i].op == 0 && value != 0)) {
                ready = false;
                nowait |= ops[i].flg & IPC_NOWAIT;
            }
        }
        if (ready) {
            for (size_t i = 0; i < n; i++) {
                s->values[ops[i].num] = (uint16_t)(s->values[ops[i].num] + ops[i].op);
                s->pids[ops[i].num] = PROC(ctx)->pid;
            }
            s->otime = now();
            pthread_cond_broadcast(&changed);
            pthread_mutex_unlock(&lock);
            return 0;
        }
        if (nowait) { pthread_mutex_unlock(&lock); return -PINGUIN_EAGAIN; }
        struct timespec current, until;
        clock_gettime(CLOCK_MONOTONIC, &current);
        int64_t waited = (current.tv_sec - start.tv_sec) * 1000000000ll + (current.tv_nsec - start.tv_nsec);
        if (timeout_ns >= 0 && waited >= timeout_ns) { pthread_mutex_unlock(&lock); return -PINGUIN_EAGAIN; }
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 50 * 1000 * 1000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pinguin_ctx *self = pinguin_current_ctx();
        if (self) pinguin_family_release(self->thread);
        pthread_cond_timedwait(&changed, &lock, &until);
        pthread_mutex_unlock(&lock);
        int r = timeout_ns < 0 && pinguin_wait_interrupted ? pinguin_wait_interrupted() : pinguin_signal_interrupt_check();
        if (r) return r;
        pthread_mutex_lock(&lock);
    }
}

SYS(semop) {
    UNUSED_ARGS;
    return semop_until(ctx, a0, G(a1), (size_t)a2, -1);
}

SYS(semtimedop) {
    UNUSED_ARGS;
    const struct pinguin_linux_timespec *t = G(a3);
    return semop_until(ctx, a0, G(a1), (size_t)a2, t ? t->tv_sec * 1000000000ll + t->tv_nsec : -1);
}

// ---- shared memory ----

static struct shm_seg *shm_get(uint64_t id) {
    return id < MAX_SETS && shms[id].used ? &shms[id] : NULL;
}

static void shm_free_locked(struct shm_seg *s) {
    close(s->fd);
    memset(s, 0, sizeof(*s));
}

// An unlinked file keeps the views coherent, including after IPC_RMID.
static int shm_file(uint64_t size) {
    const char *dir = getenv("TMPDIR");
    char path[1024];
#ifdef __APPLE__
    char tmp[1024];
    if ((!dir || !*dir) && confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp)) > 0) dir = tmp;
#endif
    if (snprintf(path, sizeof(path), "%s/pinguin-shm-XXXXXX", dir && *dir ? dir : "/tmp") >= (int)sizeof(path))
        return -PINGUIN_ENAMETOOLONG;
    int fd = mkstemp(path);
    if (fd < 0) return -pinguin_host_errno_to_linux(errno);
    if (unlink(path) || fcntl(fd, F_SETFD, FD_CLOEXEC) || ftruncate(fd, (off_t)size)) {
        int error = -pinguin_host_errno_to_linux(errno);
        close(fd);
        return error;
    }
    return fd;
}

void pinguin_shm_ref(uint16_t slot) {
    pthread_mutex_lock(&lock);
    shms[slot - 1].nattch++;
    pthread_mutex_unlock(&lock);
}

void pinguin_shm_unref(uint16_t slot, int pid) {
    pthread_mutex_lock(&lock);
    struct shm_seg *s = &shms[slot - 1];
    s->lpid = pid;
    s->dtime = now();
    if (!--s->nattch && s->removed) shm_free_locked(s);
    pthread_mutex_unlock(&lock);
}

SYS(shmget) {
    UNUSED_ARGS;
    int32_t key = (int32_t)a0;
    uint64_t size = a1;
    int flags = (int)a2;
    long r = -PINGUIN_ENOSPC;
    pthread_mutex_lock(&lock);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MAX_SETS; i++) {
            if (!shms[i].used || shms[i].removed || shms[i].key != key) continue;
            r = (flags & IPC_CREAT) && (flags & IPC_EXCL) ? -PINGUIN_EEXIST : size > shms[i].size ? -PINGUIN_EINVAL : i;
            goto out;
        }
        if (!(flags & IPC_CREAT)) { r = -PINGUIN_ENOENT; goto out; }
    }
    if (size == 0 || size > ((uint64_t)1 << 32)) { r = -PINGUIN_EINVAL; goto out; }
    for (int i = 0; i < MAX_SETS; i++) {
        if (shms[i].used) continue;
        uint64_t page = pinguin_mm_page(), mapped = (size + page - 1) & ~(page - 1);
        int fd = shm_file(mapped);
        if (fd < 0) { r = fd; goto out; }
        shms[i] = (struct shm_seg){true, false, key, (uint32_t)flags, size, mapped, fd, 0, PROC(ctx)->pid, 0,
                                   now(), 0, 0};
        r = i;
        goto out;
    }
out:
    pthread_mutex_unlock(&lock);
    return r;
}

SYS(shmat) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    // Never replace another view or copy the edge of a shared host page.
    // FEX probes a guest address, just as it does for an i386 shared mmap.
    if (a1 & (pinguin_mm_page() - 1)) return -PINGUIN_EINVAL;
    int flags = PINGUIN_MAP_SHARED | (a1 ? PINGUIN_MAP_FIXED_NOREPLACE : 0);
    int prot = PINGUIN_PROT_READ | ((a2 & 010000) ? 0 : PINGUIN_PROT_WRITE);  // SHM_RDONLY
    pthread_mutex_lock(&p->lock);
    pthread_mutex_lock(&lock);
    // Linux attaches a segment marked for removal while it still exists; SDL's MIT-SHM setup relies on it.
    struct shm_seg *s = shm_get(a0);
    if (!s || a1 > UINT64_MAX - s->mapped) {
        pthread_mutex_unlock(&lock);
        pthread_mutex_unlock(&p->lock);
        return -PINGUIN_EINVAL;
    }
    s->nattch++;  // pin the segment while the mapping is installed
    pthread_mutex_unlock(&lock);
    long r = p->nmaps >= PINGUIN_MAX_MAPS ? -PINGUIN_ENOMEM : pinguin_mm_map(p, a1, s->mapped, prot, flags, s->fd, 0);
    pthread_mutex_lock(&lock);
    if (r < 0) {
        if (!--s->nattch && s->removed) shm_free_locked(s);
        if (r == -PINGUIN_EEXIST) r = -PINGUIN_EINVAL;
    } else {
        uint64_t start = pinguin_mm_low_to_host(p, r);
        for (size_t i = 0; i < p->nmaps; i++)
            if (p->maps[i].start == start) { p->maps[i].sysv = a0 + 1; break; }
        s->lpid = p->pid;
        s->atime = now();
    }
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&p->lock);
    return r;
}

SYS(shmdt) {
    UNUSED_ARGS;
    struct pinguin_proc *p = PROC(ctx);
    long r = -PINGUIN_EINVAL;
    // mprotect or munmap can split an attachment. Only detach the parts
    // that still belong to it, leaving any replacement mappings alone.
    pthread_mutex_lock(&p->lock);
    uint16_t slot = 0;
    for (size_t i = 0; i < p->nmaps;) {
        struct pinguin_mapping *m = &p->maps[i];
        if (!m->sysv || (slot && slot != m->sysv) || m->start - m->shm_off != a0) {
            i++;
            continue;
        }
        slot = m->sysv;
        r = pinguin_mm_unmap(p, m->start, m->end - m->start);
        if (r) break;
        // Removing the whole entry moves its successor into position i.
    }
    pthread_mutex_unlock(&p->lock);
    return r;
}

SYS(shmctl) {
    UNUSED_ARGS;
    int cmd = (int)a1 & ~0x100;
    long r = 0;
    pthread_mutex_lock(&lock);
    struct shm_seg *s = shm_get(a0);
    if (!s) { pthread_mutex_unlock(&lock); return -PINGUIN_EINVAL; }
    switch (cmd) {
    case IPC_RMID:
        s->removed = true;
        if (!s->nattch) shm_free_locked(s);
        break;
    case IPC_STAT: {
        struct linux_shmid64_ds *ds = G(a2);
        memset(ds, 0, sizeof(*ds));
        fill_perm(&ds->perm, s->key, s->mode | (s->removed ? 01000 : 0));  // SHM_DEST
        ds->segsz = s->size;
        ds->atime = s->atime;
        ds->dtime = s->dtime;
        ds->ctime = s->ctime;
        ds->cpid = s->cpid;
        ds->lpid = s->lpid;
        ds->nattch = s->nattch;
        break;
    }
    case IPC_SET:
    case 11:  // SHM_LOCK
    case 12:  // SHM_UNLOCK
        break;
    default:
        r = -PINGUIN_EINVAL;
    }
    pthread_mutex_unlock(&lock);
    return r;
}

void pinguin_sys_init_ipc(void) {
    REG(190, semget); REG(191, semctl); REG(192, semtimedop); REG(193, semop);
    REG(194, shmget); REG(195, shmctl); REG(196, shmat); REG(197, shmdt);
}
