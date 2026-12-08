#define _GNU_SOURCE
#include "filemem.h"
#include "host.h"
#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/mount.h>
#else
#include <linux/falloc.h>
#include <sys/vfs.h>
#endif

// Mappings from 128 KiB (glibc's first mmap threshold) to 4 GiB. Smaller ones would fill the table with little
// memory; reservations larger than that (a runtime's address space cage) only take file offsets.
#define MIN_SIZE (128ull << 10)
#define MAX_SIZE (4ull << 30)
#define GROW (64ull << 30)       // the file's length grows by this much at a time; never written, it takes no space
#define DISK_LOW (1ull << 30)    // below this much free space on its disk, no more mappings go to the file
#define DISK_CHECK (1ull << 30)  // how many bytes of new mappings between checks of the free space

struct extent { uint64_t start, end, off; };  // host addresses [start, end) map the file from off

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int state;  // 0 not tried yet, 1 in use, -1 off
static _Atomic bool disk_short;
static int fd = -1;
static uint64_t next_off, length, unchecked;
static struct extent *extents;
static size_t count, capacity;
static _Atomic uint64_t mapped, punched, refused;
static _Atomic uint64_t punch_failures, punch_ns, found_on_disk;  // pages present only because the file holds them
static char where[512];

static uint64_t free_disk(void) {
    struct statfs s;
    if (fstatfs(fd, &s)) return UINT64_MAX;
    return (uint64_t)s.f_bavail * (uint64_t)s.f_bsize;
}

static bool open_file(void) {
    const char *setting = getenv("PINGUIN_NATIVE_FILE_MEMORY");
    if (setting && !strcmp(setting, "0")) {
        snprintf(where, sizeof(where), "off");
        return false;
    }
    const char *dir = getenv("PINGUIN_NATIVE_FILE_MEMORY_DIR");
    if (!dir || !*dir) dir = getenv("TMPDIR");
#ifdef __APPLE__
    static char temporary[512];  // the app's own temporary folder: /tmp is not the app's on iOS
    if ((!dir || !*dir) && confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof(temporary)) > 0) dir = temporary;
#endif
    if (!dir || !*dir) dir = "/tmp";
    char path[1024];
    snprintf(path, sizeof(path), "%s%sPinguin-memory-XXXXXX", dir, dir[strlen(dir) - 1] == '/' ? "" : "/");
    fd = mkstemp(path);
    if (fd < 0) {
        pinguin_log(NULL, "guest memory: no file in %s for it (%s): it stays anonymous memory", dir, strerror(errno));
        snprintf(where, sizeof(where), "off");
        return false;
    }
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    uint64_t space = free_disk();
    if (space < 2 * DISK_LOW || ftruncate(fd, (off_t)GROW)) {
        pinguin_log(NULL, "guest memory: not kept in a file in %s (%llu MB free there%s): it stays anonymous memory", dir,
                    (unsigned long long)(space >> 20), space < 2 * DISK_LOW ? "" : ", and the file cannot grow");
        close(fd);
        fd = -1;
        snprintf(where, sizeof(where), "off");
        return false;
    }
    length = GROW;
    snprintf(where, sizeof(where), "%s", dir);
    pinguin_log(NULL, "guest memory: anonymous mappings of 128 KiB to 4 GiB are kept in a file in %s (%llu MB free "
                "there), which the system does not count as the app's memory", dir, (unsigned long long)(space >> 20));
    return true;
}

static bool started(void) {
    if (state == 0) state = open_file() ? 1 : -1;
    return state > 0;
}

// The first extent that ends after `at` (extents are sorted and never overlap).
static size_t first_after(uint64_t at) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (extents[mid].end <= at) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static bool make_room(void) {
    if (count < capacity) return true;
    size_t cap = capacity ? capacity * 2 : 256;
    struct extent *grown = realloc(extents, cap * sizeof(*grown));
    if (!grown) return false;
    extents = grown;
    capacity = cap;
    return true;
}

// Offsets are never used again, so a hole left unpunched only costs disk space; it is counted, and the first failure
// logged, since the file would then keep everything ever written.
static void punch(uint64_t off, uint64_t len) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int failed = 0;
#if defined(F_PUNCHHOLE)
    fpunchhole_t hole = {0};
    hole.fp_offset = (off_t)off;
    hole.fp_length = (off_t)len;
    failed = fcntl(fd, F_PUNCHHOLE, &hole) == -1;
#elif defined(FALLOC_FL_PUNCH_HOLE)
    failed = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)len) == -1;
#else
    (void)off;
    (void)len;
    errno = ENOTSUP;
    failed = 1;
#endif
    if (failed && atomic_fetch_add(&punch_failures, 1) == 0)
        pinguin_log(NULL, "guest memory: punching %llu KB out of its file failed (%s): what the guest gives back stays "
                    "on the disk", (unsigned long long)(len >> 10), strerror(errno));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    atomic_fetch_add(&punch_ns, (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec);
}

static void forget_locked(uint64_t at, uint64_t size) {
    uint64_t end = at + size;
    size_t i = first_after(at);
    while (i < count && extents[i].start < end) {
        struct extent *x = &extents[i];
        uint64_t s = x->start > at ? x->start : at, e = x->end < end ? x->end : end;
        punch(x->off + (s - x->start), e - s);
        atomic_fetch_add(&punched, e - s);
        atomic_fetch_sub(&mapped, e - s);
        if (s > x->start && e < x->end) {  // the middle goes: two extents remain
            // Without room the extent stays whole: its middle then counts as file memory, which only costs copies.
            if (!make_room()) return;
            x = &extents[i];
            memmove(&extents[i + 2], &extents[i + 1], (count - i - 1) * sizeof(*extents));
            extents[i + 1] = (struct extent){e, x->end, x->off + (e - x->start)};
            x->end = s;
            count++;
            return;
        }
        if (s > x->start) { x->end = s; i++; continue; }
        if (e < x->end) { x->off += e - x->start; x->start = e; return; }
        memmove(&extents[i], &extents[i + 1], (count - i - 1) * sizeof(*extents));
        count--;
    }
}

bool pinguin_filemem_wanted(uint64_t size) {
    return size >= MIN_SIZE && size <= MAX_SIZE && state >= 0 && !disk_short;
}

bool pinguin_filemem_map(uint64_t at, uint64_t size, int prot) {
    pthread_mutex_lock(&lock);
    if (!started() || disk_short) { pthread_mutex_unlock(&lock); return false; }
    forget_locked(at, size);
    uint64_t page = pinguin_host_page_size(), off = next_off;
    if (off + size > length) {
        uint64_t want = (off + size + GROW - 1) / GROW * GROW;
        if (!ftruncate(fd, (off_t)want)) length = want;
    }
    bool ok = off + size <= length && make_room() &&
              mmap((void *)(uintptr_t)at, size, prot, MAP_SHARED | MAP_FIXED, fd, (off_t)off) == (void *)(uintptr_t)at;
    if (ok) {
        next_off = (off + size + page - 1) & ~(page - 1);
        size_t i = first_after(at);
        memmove(&extents[i + 1], &extents[i], (count - i) * sizeof(*extents));
        extents[i] = (struct extent){at, at + size, off};
        count++;
        atomic_fetch_add(&mapped, size);
        unchecked += size;
        if (unchecked >= DISK_CHECK) {
            unchecked = 0;
            uint64_t space = free_disk();
            if (space < DISK_LOW) {
                disk_short = true;
                pinguin_log(NULL, "guest memory: %llu MB left on the disk of its file: new mappings stay anonymous memory",
                            (unsigned long long)(space >> 20));
            }
        }
    } else {
        // A failed fixed mapping may have taken the old one away: fresh anonymous memory, as the caller had asked for.
        atomic_fetch_add(&refused, 1);
        mmap((void *)(uintptr_t)at, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void pinguin_filemem_forget(uint64_t at, uint64_t size) {
    if (state <= 0 || !size) return;
    pthread_mutex_lock(&lock);
    forget_locked(at, size);
    pthread_mutex_unlock(&lock);
}

bool pinguin_filemem_backs(uint64_t at, uint64_t size) {
    if (state <= 0 || !size) return false;
    pthread_mutex_lock(&lock);
    size_t i = first_after(at);
    bool backs = i < count && extents[i].start < at + size;
    pthread_mutex_unlock(&lock);
    return backs;
}

int pinguin_mm_presence(const void *addr, size_t len, unsigned char *present) {
    if (pinguin_host_page_presence(addr, len, present)) return -1;
    if (state <= 0) return 0;
    uint64_t page = pinguin_host_page_size(), a = (uint64_t)(uintptr_t)addr, end = a + len;
    pthread_mutex_lock(&lock);
    for (size_t i = first_after(a); i < count && extents[i].start < end; i++) {
        const struct extent *x = &extents[i];
        uint64_t s = x->start > a ? x->start : a, e = x->end < end ? x->end : end;
        uint64_t from = x->off + (s - x->start), to = from + (e - s);
        // A page out of memory now holds what the file holds there: data where the system wrote it back, a hole
        // where nothing was ever written (or it was punched out). A page written since is still in memory.
        for (uint64_t pos = from; pos < to;) {
            uint64_t data = pos, hole = to;
#ifdef SEEK_DATA
            off_t d = lseek(fd, (off_t)pos, SEEK_DATA);
            if (d < 0 && errno == ENXIO) break;
            if (d >= 0) {
                if ((uint64_t)d >= to) break;
                off_t h = lseek(fd, d, SEEK_HOLE);
                data = (uint64_t)d;
                hole = h < 0 || (uint64_t)h > to ? to : (uint64_t)h;
            }  // else the host cannot tell: the rest counts as written
#endif
            for (uint64_t at = (s + (data - from)) & ~(page - 1); at < s + (hole - from); at += page)
                if (at >= a && !present[(at - a) / page]) {
                    present[(at - a) / page] = 1;
                    atomic_fetch_add(&found_on_disk, 1);
                }
            pos = hole;
        }
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

void pinguin_filemem_stats(struct pinguin_filemem_stats *s) {
    struct stat st;
    s->mapped = atomic_load(&mapped);
    s->on_disk = state > 0 && !fstat(fd, &st) ? (uint64_t)st.st_blocks * 512 : 0;
    s->punched = atomic_load(&punched);
    s->punch_failures = atomic_load(&punch_failures);
    s->punch_ms = atomic_load(&punch_ns) / 1000000;
    s->found_on_disk = atomic_load(&found_on_disk);
    s->refused = atomic_load(&refused);
    s->where = where[0] ? where : "unused";
}
