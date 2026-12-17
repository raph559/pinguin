#define _GNU_SOURCE
#include "filemem.h"
#include "host.h"
#include "mm.h"
#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <mach/vm_sync.h>
#include <sys/mount.h>
#else
#include <linux/falloc.h>
#include <sys/vfs.h>
#endif

// Mappings from 128 KiB (glibc's first mmap threshold) to 4 GiB. Smaller ones would fill the table with little
// memory; reservations larger than that (a runtime's address space cage) only take file offsets.
#define MIN_SIZE (128ull << 10)
#define MAX_SIZE (4ull << 30)
// By a reading of XNU not checked against its source here: it tracks dirty pages per vnode in a sparse cluster hash
// (vfs_drt, 256 KiB per bucket, a few thousand buckets), and once that is full a write fault pushes dirty pages to the
// disk from inside vm_fault. Capping each unlinked file at 256 MiB (1024 buckets) keeps
// vfs_drt under half full, isolates faults on new allocations from punches and pageouts on older files, and lets a
// whole file be closed (freeing its RAM and disk blocks without F_PUNCHHOLE) as soon as its last extent goes.
#define FILE_CAP (256ull << 20)
#define MAX_FILES 128            // 32 GiB of live 256 MiB files before extending the active file instead
#define GROW (256ull << 20)      // growth step if MAX_FILES is reached and a file must extend past FILE_CAP
#define DISK_LOW (1ull << 30)    // below this much free space on its disk, no more mappings go to the file
#define DISK_CHECK (1ull << 30)  // how many bytes of new mappings between checks of the free space
// File pages are not compressed, and when they do not fit in memory the system writes them out and reads them back:
// anonymous memory is better while the app is far from its limit. New mappings go to the file once less than this
// much is left under it (PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB; PINGUIN_NATIVE_FILE_MEMORY=always for every mapping),
// or sooner if the recent fall in available memory would use up the rest within GROWTH_AHEAD_S seconds.
#define BELOW_MB 2048
#define GROWTH_AHEAD_S 15
#define GROWTH_RECOVERY_S 20
// A burst of texture uploads can spend what is left above the floor in a few seconds.
// Start putting new allocations in the file while the CPU is still loading those resources.
#define FLOOR_AHEAD_S 5
#define FLOOR_RECOVERY_S 10
#define SECOND_NS 1000000000ull
// Anonymous memory given back counts for new mappings this long: a program's allocator frees and maps its buffers
// again within frames. Taking it back never leaves less than a quarter of the floor (pinguin_filemem_reuse).
#define RECYCLE_S 10
// The most punched out at once: the file system holds the file while it punches, and a fault on it waits that long.
#define PUNCH_CHUNK (1ull << 20)
// While total disk use of the backing files is below PUNCH_DEFER_ON_DISK and at least PUNCH_DEFER_FREE_DISK is free,
// invalidated ranges wait for page-ins to settle before calling F_PUNCHHOLE.
#define PUNCH_DEFER_ON_DISK (1ull << 30)
#define PUNCH_DEFER_FREE_DISK (2 * DISK_LOW)
#define PUNCH_DEFER_MS 100
#define PUNCH_QUIET_FAULTS 64    // 1 MiB of 16 KiB page-ins per PUNCH_DEFER_MS

struct backing {
    int fd;
    uint64_t next_off, length;
    uint64_t live_extents;   // protected by `lock`: extents[] currently pointing here
    _Atomic uint32_t refs;   // 1 while on `backings`, plus 1 per queued hole and 1 while puncher holds it
    _Atomic bool dead;       // retired under `lock`; puncher drops remaining work for it
    struct backing *next;    // linked list of live backings, protected by `lock`
};

struct extent { uint64_t start, end, off; struct backing *file; };  // host [start, end) maps file from off
struct hole { struct backing *file; uint64_t off, len; bool invalidated; };

// Lock order: `lock` before `punch_lock`, never the reverse.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int state;  // 0 not tried yet, 1 in use, -1 off
static pthread_once_t settings_once = PTHREAD_ONCE_INIT;
static bool always;
static uint64_t below = (uint64_t)BELOW_MB << 20;
// Sample available memory as mappings come. The budget belongs to the whole process, across all guests.
static pthread_mutex_t growth_lock = PTHREAD_MUTEX_INITIALIZER;
static struct pinguin_memory_trend growth;
static unsigned changes_logged, bulk_logged, reuse_logged;
// Under growth_lock: memory the guest gave back while new mappings went to the file, and when it last did: [0]
// anonymous memory, [1] memory kept in the file. The falls of available memory seen.
static uint64_t given_back[2], given_back_ns[2];
static struct pinguin_memory_falls falls;
// Under growth_lock: memory the file gave back that was taken in RAM in the last RECYCLE_S, and when: it may not be
// written yet, so what is left does not show it (as KosmicKrisp counts GPU memory promised and not yet allocated).
static uint64_t pending, pending_ns;
static _Atomic bool to_file;  // the last decision of pinguin_filemem_wanted, read without the lock
static _Atomic uint64_t reused;  // bytes of new mappings kept in RAM for memory given back
static _Atomic bool disk_short;
static struct backing *active, *backings;
static uint64_t nfiles, unchecked;
static struct extent *extents;
static size_t count, capacity;
static _Atomic uint64_t mapped, punched, punch_skipped, refused;
static _Atomic uint64_t punch_failures, punch_ns, found_on_disk;  // pages present only because the file holds them
static _Atomic uint64_t punch_waiting, punches, punch_longest_ns, rescued;
static char where[512];

// Ranges given back wait here for the puncher thread: a punch can take long, and the guest's munmap, mmap and madvise
// should not wait for it with the process locked. Offsets are never used again, so punching late is safe.
static pthread_mutex_t punch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t punch_wake = PTHREAD_COND_INITIALIZER;
static struct hole *holes;
static size_t nholes, holes_cap;
static bool puncher_running;

static void read_settings(void) {
    const char *setting = getenv("PINGUIN_NATIVE_FILE_MEMORY");
    if (setting && !strcmp(setting, "0")) {
        snprintf(where, sizeof(where), "off");
        state = -1;
    }
    always = setting && !strcmp(setting, "always");
    const char *mb = getenv("PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB");
    if (mb && *mb) below = strtoull(mb, NULL, 10) << 20;
    if (state < 0 || always || pinguin_host_memory_available() == UINT64_MAX) return;
    uint64_t limit, left;
    pinguin_host_memory_info(&limit, &left);
    pinguin_log(NULL, "guest memory: file from %llu MB left, or within %d s of that floor or %d s of the limit "
                "at the current rate, limit %llu MB, %llu MB left",
                (unsigned long long)(below >> 20), FLOOR_AHEAD_S, GROWTH_AHEAD_S,
                (unsigned long long)(limit >> 20), (unsigned long long)(left >> 20));
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t page_ins_now(void) {
    struct rusage usage;
    return getrusage(RUSAGE_SELF, &usage) ? 0 : (uint64_t)usage.ru_majflt;
}

static uint64_t free_disk(int fd) {
    struct statfs s;
    if (fstatfs(fd, &s)) return UINT64_MAX;
    return (uint64_t)s.f_bavail * (uint64_t)s.f_bsize;
}

static uint64_t file_on_disk(int fd) {
    struct stat st;
    return fstat(fd, &st) ? UINT64_MAX : (uint64_t)st.st_blocks * 512;
}

static void backing_ref(struct backing *b) {
    atomic_fetch_add_explicit(&b->refs, 1, memory_order_relaxed);
}

static void backing_unref(struct backing *b) {
    if (atomic_fetch_sub_explicit(&b->refs, 1, memory_order_acq_rel) == 1) {
        close(b->fd);
        free(b);
    }
}

// Total disk space taken by all live backing files (caller must NOT hold `lock` or `punch_lock`).
static uint64_t total_on_disk(void) {
    if (state <= 0) return 0;
    uint64_t total = 0;
    pthread_mutex_lock(&lock);
    for (struct backing *b = backings; b; b = b->next) {
        struct stat st;
        if (!fstat(b->fd, &st)) total += (uint64_t)st.st_blocks * 512;
    }
    pthread_mutex_unlock(&lock);
    return total;
}

static void start_puncher(void);

static struct backing *open_backing(const char *dir, uint64_t min_free, bool initial) {
    char path[1024];
    snprintf(path, sizeof(path), "%s%sPinguin-memory-XXXXXX", dir, dir[strlen(dir) - 1] == '/' ? "" : "/");
    int fd = mkstemp(path);
    if (fd < 0) {
        if (initial) {
            pinguin_log(NULL, "guest memory: no file in %s for it (%s): it stays anonymous memory", dir, strerror(errno));
            snprintf(where, sizeof(where), "off");
        }
        return NULL;
    }
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    uint64_t space = free_disk(fd);
    if (space < min_free || ftruncate(fd, (off_t)FILE_CAP)) {
        if (initial) {
            pinguin_log(NULL, "guest memory: not kept in a file in %s (%llu MB free there%s): it stays anonymous memory",
                        dir, (unsigned long long)(space >> 20), space < min_free ? "" : ", and the file cannot grow");
            snprintf(where, sizeof(where), "off");
        } else if (space < min_free) {
            disk_short = true;
            pinguin_log(NULL, "guest memory: %llu MB left on the disk of its file: new mappings stay anonymous memory",
                        (unsigned long long)(space >> 20));
        }
        close(fd);
        return NULL;
    }
    struct backing *b = calloc(1, sizeof(*b));
    if (!b) { close(fd); return NULL; }
    b->fd = fd;
    b->length = FILE_CAP;
    atomic_init(&b->refs, 1);
    atomic_init(&b->dead, false);
    b->next = backings;
    backings = b;
    nfiles++;
    if (initial) {
        snprintf(where, sizeof(where), "%s", dir);
        start_puncher();
        pinguin_log(NULL, "guest memory: anonymous mappings of 128 KiB to 4 GiB are kept in a file in %s (%llu MB free "
                    "there), which the system does not count as the app's memory%s", dir,
                    (unsigned long long)(space >> 20),
                    puncher_running ? "" : "; no thread for punching out what the guest gives back: it is done at once");
    }
    return b;
}

static bool open_initial(void) {
    const char *dir = getenv("PINGUIN_NATIVE_FILE_MEMORY_DIR");
    if (!dir || !*dir) dir = getenv("TMPDIR");
#ifdef __APPLE__
    static char temporary[512];  // the app's own temporary folder: /tmp is not the app's on iOS
    if ((!dir || !*dir) && confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof(temporary)) > 0) dir = temporary;
#endif
    if (!dir || !*dir) dir = "/tmp";
    active = open_backing(dir, 2 * DISK_LOW, true);
    return active != NULL;
}

static bool started(void) {
    pthread_once(&settings_once, read_settings);
    if (state == 0) state = open_initial() ? 1 : -1;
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

// Discards resident dirty and clean vnode pages in [at, at + len) straight from RAM before unmapping.
// On Darwin, VM_SYNC_INVALIDATE without SYNCHRONOUS or ASYNCHRONOUS calls vm_object_update with
// MEMORY_OBJECT_RETURN_NONE | MEMORY_OBJECT_DATA_FLUSH: resident pages (dirty or clean) are freed without writeback or
// touching APFS, and any page already in pageout completes first. With VM_SYNC_CONTIGUOUS, a hole returns an error so
// we fall back to punching the whole range.
static bool discard_resident(uint64_t at, uint64_t len) {
#ifdef __APPLE__
    const uint64_t step = 16ull << 20;  // keep vm_object_lock hold times short on huge sparse reservations
    for (uint64_t done = 0; done < len;) {
        uint64_t n = len - done < step ? len - done : step;
        if (vm_msync(mach_task_self(), (vm_address_t)(at + done), (vm_size_t)n,
                     VM_SYNC_INVALIDATE | VM_SYNC_CONTIGUOUS) != KERN_SUCCESS)
            return false;
        done += n;
    }
    return true;
#else
    (void)at;
    (void)len;
    return false;
#endif
}

// Finds the first sub-range [data_start, data_end) inside [off, end) that holds allocated blocks on disk.
static bool next_on_disk(int fd, uint64_t off, uint64_t end, uint64_t *data_start, uint64_t *data_end) {
#ifdef SEEK_DATA
    off_t d = lseek(fd, (off_t)off, SEEK_DATA);
    if (d < 0) {
        if (errno == ENXIO) return false;
        *data_start = off;
        *data_end = end;
        return true;
    }
    if ((uint64_t)d >= end) return false;
    off_t h = lseek(fd, d, SEEK_HOLE);
    uint64_t page = pinguin_host_page_size();
    uint64_t ds = (uint64_t)d & ~(page - 1);
    if (ds < off) ds = off;
    uint64_t de = h < 0 || (uint64_t)h >= end ? end : (((uint64_t)h + page - 1) & ~(page - 1));
    if (de > end) de = end;
    if (de <= ds) return false;
    *data_start = ds;
    *data_end = de;
    return true;
#else
    (void)fd;
    *data_start = off;
    *data_end = end;
    return true;
#endif
}

// Offsets are never used again, so a hole left unpunched only costs disk space; it is counted, and the first failure
// logged, since the file would then keep everything ever written.
static void punch(int fd, uint64_t off, uint64_t len) {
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
    (void)fd;
    (void)off;
    (void)len;
    errno = ENOTSUP;
    failed = 1;
#endif
    if (failed && atomic_fetch_add(&punch_failures, 1) == 0)
        pinguin_log(NULL, "guest memory: punching %llu KB out of its file failed (%s): what the guest gives back stays "
                    "on the disk", (unsigned long long)(len >> 10), strerror(errno));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    uint64_t ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
    atomic_fetch_add(&punch_ns, ns);
    atomic_fetch_add(&punches, 1);
    uint64_t longest = atomic_load(&punch_longest_ns);
    while (ns > longest && !atomic_compare_exchange_weak(&punch_longest_ns, &longest, ns)) {}
}

static void punch_sync(int fd, uint64_t off, uint64_t len, bool invalidated) {
    if (!invalidated) { punch(fd, off, len); return; }
    if (file_on_disk(fd) == 0) { atomic_fetch_add(&punch_skipped, len); return; }
    uint64_t end = off + len;
    while (off < end) {
        uint64_t ds = 0, de = 0;
        if (!next_on_disk(fd, off, end, &ds, &de)) {
            atomic_fetch_add(&punch_skipped, end - off);
            return;
        }
        if (ds > off) atomic_fetch_add(&punch_skipped, ds - off);
        uint64_t chunk = de - ds < PUNCH_CHUNK ? de - ds : PUNCH_CHUNK;
        punch(fd, ds, chunk);
        off = ds + chunk;
    }
}

// It runs at the guest's own priority: a slow puncher would hold the file while the game's threads fault on it.
static void *puncher(void *unused) {
    (void)unused;
    uint64_t last_faults = page_ins_now(), last_faults_ns = now_ns();
    bool faults_quiet = false;
    pthread_mutex_lock(&punch_lock);
    for (;;) {
        while (!nholes) {
            faults_quiet = false;
            pthread_cond_wait(&punch_wake, &punch_lock);
        }
        // Punch non-invalidated ranges first (dirty pages still in RAM); otherwise take the newest hole.
        size_t idx = nholes - 1;
        for (size_t k = nholes; k > 0; k--)
            if (!holes[k - 1].invalidated) { idx = k - 1; break; }
        struct hole h = holes[idx];
        holes[idx] = holes[--nholes];
        pthread_mutex_unlock(&punch_lock);

        while (h.len > 0) {
            if (atomic_load_explicit(&h.file->dead, memory_order_acquire)) {
                atomic_fetch_sub(&punch_waiting, h.len);
                atomic_fetch_add(&punch_skipped, h.len);
                break;
            }
            if (!h.invalidated) {
                uint64_t chunk = h.len < PUNCH_CHUNK ? h.len : PUNCH_CHUNK;
                punch(h.file->fd, h.off, chunk);
                atomic_fetch_sub(&punch_waiting, chunk);
                h.off += chunk;
                h.len -= chunk;
                continue;
            }
            if (file_on_disk(h.file->fd) == 0) {
                atomic_fetch_sub(&punch_waiting, h.len);
                atomic_fetch_add(&punch_skipped, h.len);
                break;
            }
            bool urgent = total_on_disk() >= PUNCH_DEFER_ON_DISK || free_disk(h.file->fd) < PUNCH_DEFER_FREE_DISK;
            if (!urgent) {
                uint64_t t = now_ns();
                if (!faults_quiet || t - last_faults_ns >= (uint64_t)PUNCH_DEFER_MS * 1000000u) {
                    uint64_t f = page_ins_now();
                    uint64_t delta = f >= last_faults ? f - last_faults : 0;
                    if (faults_quiet && delta < PUNCH_QUIET_FAULTS) {
                        last_faults = f;
                        last_faults_ns = t;
                    } else {
                        faults_quiet = false;
                        last_faults = f;
                        last_faults_ns = t;
                        struct timespec delay = {0, (long)PUNCH_DEFER_MS * 1000000L};
                        nanosleep(&delay, NULL);
                        uint64_t f2 = page_ins_now();
                        uint64_t delta2 = f2 >= last_faults ? f2 - last_faults : 0;
                        faults_quiet = delta2 < PUNCH_QUIET_FAULTS;
                        last_faults = f2;
                        last_faults_ns = now_ns();
                        if (!faults_quiet) continue;
                    }
                }
            }
            uint64_t ds = 0, de = 0;
            if (!next_on_disk(h.file->fd, h.off, h.off + h.len, &ds, &de)) {
                atomic_fetch_sub(&punch_waiting, h.len);
                atomic_fetch_add(&punch_skipped, h.len);
                break;
            }
            if (ds > h.off) {
                uint64_t skipped = ds - h.off;
                atomic_fetch_sub(&punch_waiting, skipped);
                atomic_fetch_add(&punch_skipped, skipped);
                h.off = ds;
                h.len -= skipped;
            }
            uint64_t chunk = de - ds < PUNCH_CHUNK ? de - ds : PUNCH_CHUNK;
            punch(h.file->fd, ds, chunk);
            atomic_fetch_sub(&punch_waiting, chunk);
            h.off += chunk;
            h.len -= chunk;
        }
        backing_unref(h.file);
        pthread_mutex_lock(&punch_lock);
    }
    return NULL;
}

static void start_puncher(void) {
    // Signals meant for the guest's threads must not land on this one.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t thread;
    if (!pthread_create(&thread, NULL, puncher, NULL)) {
        pthread_detach(thread);
        puncher_running = true;
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void give_back(struct backing *file, uint64_t off, uint64_t len, bool invalidated) {
    if (puncher_running) {
        pthread_mutex_lock(&punch_lock);
        struct hole *last = nholes ? &holes[nholes - 1] : NULL;
        bool queued = true;
        if (last && last->file == file && last->invalidated == invalidated && last->off + last->len == off) {
            last->len += len;
        } else if (nholes < holes_cap) {
            backing_ref(file);
            holes[nholes++] = (struct hole){file, off, len, invalidated};
        } else {
            size_t cap = holes_cap ? holes_cap * 2 : 256;
            struct hole *grown = realloc(holes, cap * sizeof(*grown));
            if (grown) {
                holes = grown;
                holes_cap = cap;
                backing_ref(file);
                holes[nholes++] = (struct hole){file, off, len, invalidated};
            } else {
                queued = false;
            }
        }
        if (queued) {
            atomic_fetch_add(&punch_waiting, len);
            pthread_cond_signal(&punch_wake);
        }
        pthread_mutex_unlock(&punch_lock);
        if (queued) return;
    }
    punch_sync(file->fd, off, len, invalidated);
}

// Retires a backing file that has no live extents left: purges queued punches for it and drops the list ref so its
// unlinked fd closes at once (or as soon as an in-flight punch finishes). Caller holds `lock`.
static void retire_backing_locked(struct backing *b) {
    atomic_store_explicit(&b->dead, true, memory_order_release);
    if (active == b) active = NULL;
    for (struct backing **pp = &backings; *pp; pp = &(*pp)->next)
        if (*pp == b) { *pp = b->next; nfiles--; break; }
    pthread_mutex_lock(&punch_lock);
    size_t out = 0;
    for (size_t k = 0; k < nholes; k++) {
        if (holes[k].file == b) {
            atomic_fetch_sub(&punch_waiting, holes[k].len);
            atomic_fetch_add(&punch_skipped, holes[k].len);
            backing_unref(b);  // list ref still >= 1, so close() never runs under punch_lock
        } else {
            holes[out++] = holes[k];
        }
    }
    nholes = out;
    pthread_mutex_unlock(&punch_lock);
    backing_unref(b);
}

static void forget_locked(uint64_t at, uint64_t size) {
    uint64_t end = at + size;
    size_t i = first_after(at);
    while (i < count && extents[i].start < end) {
        struct extent *x = &extents[i];
        uint64_t s = x->start > at ? x->start : at, e = x->end < end ? x->end : end;
        struct backing *file = x->file;
        uint64_t off = x->off + (s - x->start), len = e - s;
        bool whole = s == x->start && e == x->end;
        bool closing = whole && file->live_extents == 1 && (file != active || file->next_off >= FILE_CAP / 2);
        bool inv = discard_resident(s, len);
        pinguin_mm_note_given(0, s, e, 3);
        atomic_fetch_add(&punched, len);
        atomic_fetch_sub(&mapped, len);
        if (closing) atomic_fetch_add(&punch_skipped, len);
        else give_back(file, off, len, inv);
        if (s > x->start && e < x->end) {  // the middle goes: two extents remain
            // Without room the extent stays whole: its middle then counts as file memory, which only costs copies.
            if (!make_room()) return;
            x = &extents[i];
            memmove(&extents[i + 2], &extents[i + 1], (count - i - 1) * sizeof(*extents));
            extents[i + 1] = (struct extent){e, x->end, x->off + (e - x->start), file};
            file->live_extents++;
            x->end = s;
            count++;
            return;
        }
        if (s > x->start) { x->end = s; i++; continue; }
        if (e < x->end) { x->off += e - x->start; x->start = e; return; }
        memmove(&extents[i], &extents[i + 1], (count - i - 1) * sizeof(*extents));
        count--;
        file->live_extents--;
        if (closing) retire_backing_locked(file);
    }
}

// Aim for two seconds of history so an idle period before a load does not mask the burst. With sparse
// mappings accept an older sample, up to ten seconds. Ignore sub-second noise and expired observations.
bool pinguin_filemem_pressure(struct pinguin_memory_trend *t, uint64_t now, uint64_t left, uint64_t floor,
                              uint64_t *bytes_per_second) {
    const unsigned n = sizeof(t->samples) / sizeof(t->samples[0]);
    unsigned last = (t->next + n - 1) % n;
    if (!t->count || now - t->samples[last].ns >= SECOND_NS / 2) {
        t->samples[t->next].ns = now;
        t->samples[t->next].left = left;
        t->next = (t->next + 1) % n;
        if (t->count < n) t->count++;
    }
    uint64_t dt = 0, before = left;
    for (unsigned i = 1; i <= t->count; i++) {
        unsigned k = (t->next + n - i) % n;
        uint64_t age = now - t->samples[k].ns;
        if (age > 10 * SECOND_NS || (dt && age > 3 * SECOND_NS)) break;
        if (age < SECOND_NS) continue;
        dt = age;
        before = t->samples[k].left;
        if (dt >= 2 * SECOND_NS) break;
    }
    *bytes_per_second = before > left ? (uint64_t)((__uint128_t)(before - left) * SECOND_NS / dt) : 0;
    // Use longer horizons on recovery so consecutive allocations don't alternate backing.
    unsigned horizon = t->using_file ? GROWTH_RECOVERY_S : GROWTH_AHEAD_S;
    unsigned to_floor = t->using_file ? FLOOR_RECOVERY_S : FLOOR_AHEAD_S;
    t->using_file = left < floor || *bytes_per_second > left / horizon || *bytes_per_second > (left - floor) / to_floor;
    return t->using_file;
}

// A heap reserved before an upload burst can be dirtied long after the pressure switch.
// Within one floor's worth of headroom, put a mapping that could consume 1/16 of that
// margin in the file immediately. Ignore small requests and multi-file address reservations.
// This changes only the new mapping. Its virtual size is not evidence of rising memory use.
bool pinguin_filemem_bulk(uint64_t size, uint64_t left, uint64_t floor) {
    return size >= (16ull << 20) && size <= FILE_CAP && left >= floor &&
           left - floor < floor && size * 16 >= left - floor;
}

bool pinguin_filemem_reuse_above(uint64_t size, uint64_t given, uint64_t left, uint64_t margin, uint64_t rate) {
    if (size > given || left < margin || left - margin < size) return false;
    return (__uint128_t)rate * FLOOR_AHEAD_S <= left - margin - size;
}

bool pinguin_filemem_reuse(uint64_t size, uint64_t given, uint64_t left, uint64_t floor, uint64_t rate) {
    return pinguin_filemem_reuse_above(size, given, left, floor / 4, rate);
}

uint64_t pinguin_filemem_fall(struct pinguin_memory_falls *f, uint64_t ns, uint64_t left) {
    const unsigned n = sizeof(f->recent) / sizeof(f->recent[0]);
    uint64_t second = ns / SECOND_NS, most = left;
    unsigned slot = (unsigned)(second % n);
    if (f->recent[slot].second != second || !f->recent[slot].most) {
        f->recent[slot].second = second;
        f->recent[slot].most = left;
    } else if (left > f->recent[slot].most) {
        f->recent[slot].most = left;
    }
    for (unsigned i = 0; i < n; i++)
        if (second - f->recent[i].second < n && f->recent[i].most > most) most = f->recent[i].most;
    if (most - left > f->largest) f->largest = most - left;
    return f->largest;
}

// The memory given back of a kind that still counts, at `now` (caller holds growth_lock).
static uint64_t given_back_now(int kind, uint64_t now) {
    if (given_back[kind] && now - given_back_ns[kind] > (uint64_t)RECYCLE_S * SECOND_NS) given_back[kind] = 0;
    return given_back[kind];
}

static bool decide(uint64_t size, bool in_place, bool from_file) {
    // Memory the file holds stays there unless the margins below let it out.
    bool keep = in_place && from_file;
    if (size < MIN_SIZE || size > MAX_SIZE || disk_short) return keep;
    pthread_once(&settings_once, read_settings);
    if (state < 0) return keep;
    if (always) return true;
    pthread_mutex_lock(&growth_lock);
    uint64_t left = pinguin_host_memory_available();
    if (left == UINT64_MAX) {
        pthread_mutex_unlock(&growth_lock);
        return false;
    }
    uint64_t rate, now = now_ns();
    bool was_using_file = growth.using_file;
    bool wanted = pinguin_filemem_pressure(&growth, now, left, below, &rate);
    uint64_t fall = pinguin_filemem_fall(&falls, now, left);
    atomic_store_explicit(&to_file, wanted, memory_order_relaxed);
    bool bulk = !wanted && !in_place && pinguin_filemem_bulk(size, left, below);
    bool say_bulk = bulk && bulk_logged < 8;
    if (say_bulk) bulk_logged++;
    bool say = wanted != was_using_file && changes_logged < 16;
    if (say) changes_logged++;
    // Anonymous memory given back and taken again leaves the footprint as it was: a quarter of the floor must stay.
    // Memory the file gave back adds to it when taken in RAM: the largest fall the app has shown must stay as well,
    // since a burst of what cannot go to the file (the GPU's) may come again. Memory given back in place is the
    // guest's already; a new mapping must match what was given back.
    // Above the floor, memory given back in place from the file comes back under the same margin.
    uint64_t quarter = below / 4, margin[2] = {quarter, fall > quarter ? fall : quarter};
    if (pending && now - pending_ns > (uint64_t)RECYCLE_S * SECOND_NS) pending = 0;
    bool reuse = false;
    for (int kind = 0; kind < 2 && (wanted || keep) && !reuse; kind++) {
        if (in_place && kind != from_file) continue;
        uint64_t room = kind && left > pending ? left - pending : kind ? 0 : left;
        reuse = pinguin_filemem_reuse_above(size, in_place ? size : given_back_now(kind, now), room, margin[kind], rate);
        if (reuse && !in_place) given_back[kind] -= size;
        if (reuse && kind) {
            pending += size;
            pending_ns = now;
        }
    }
    bool say_reuse = reuse && reuse_logged < 8;
    if (say_reuse) reuse_logged++;
    pthread_mutex_unlock(&growth_lock);
    if (reuse) atomic_fetch_add_explicit(&reused, size, memory_order_relaxed);
    if (say_reuse)
        pinguin_log(NULL, "guest memory: %llu KiB %s stays in RAM: it takes back memory the guest gave back, %llu MB left",
                    (unsigned long long)(size >> 10), in_place ? "given back in place" : "of a new mapping",
                    (unsigned long long)(left >> 20));
    if (say && left < below)
        pinguin_log(NULL, "guest memory: %llu MB left under the app's limit (below %llu MB): new large anonymous "
                    "mappings go to a file while that lasts", (unsigned long long)(left >> 20),
                    (unsigned long long)(below >> 20));
    else if (say)
        pinguin_log(NULL, "guest memory: %llu MB left, growing %llu MB/s: new large anonymous mappings %s",
                    (unsigned long long)(left >> 20), (unsigned long long)(rate >> 20),
                    wanted ? "go to a file" : "stay in RAM again");
    if (say_bulk)
        pinguin_log(NULL, "guest memory: backing %llu KiB early, %llu MB left, %llu MB above the floor",
                    (unsigned long long)(size >> 10), (unsigned long long)(left >> 20),
                    (unsigned long long)((left - below) >> 20));
    if (keep) return !reuse;
    return (wanted && !reuse) || bulk;
}

bool pinguin_filemem_wanted(uint64_t size) { return decide(size, false, false); }

bool pinguin_filemem_wanted_in_place(uint64_t size, bool from_file) { return decide(size, true, from_file); }

bool pinguin_filemem_recycling(void) {
    return state > 0 && !always && atomic_load_explicit(&to_file, memory_order_relaxed);
}

void pinguin_filemem_recycled(uint64_t bytes, bool from_file) {
    if (!bytes || !pinguin_filemem_recycling()) return;
    pthread_mutex_lock(&growth_lock);
    uint64_t now = now_ns();
    given_back[from_file] = given_back_now(from_file, now) + bytes;
    if (given_back[from_file] > below) given_back[from_file] = below;
    given_back_ns[from_file] = now;
    pthread_mutex_unlock(&growth_lock);
}

static struct backing *pick_backing_locked(uint64_t slice) {
    if (active && active->next_off + slice <= FILE_CAP) return active;
    if (!active || nfiles < MAX_FILES) {
        struct backing *fresh = open_backing(where, DISK_LOW, false);
        if (fresh) {
            struct backing *old = active;
            active = fresh;
            if (old && old->live_extents == 0) retire_backing_locked(old);
            return active;
        }
        if (disk_short) return NULL;
    }
    return active;  // fall back to extending the active file if MAX_FILES or FD limit was hit
}

bool pinguin_filemem_map(uint64_t at, uint64_t size, int prot) {
    pthread_mutex_lock(&lock);
    if (!started()) { pthread_mutex_unlock(&lock); return false; }
    forget_locked(at, size);
    if (disk_short) { pthread_mutex_unlock(&lock); return false; }
    uint64_t page = pinguin_host_page_size(), done = 0;
    bool ok = true;
    while (done < size) {
        uint64_t slice = size - done < FILE_CAP ? size - done : FILE_CAP;
        struct backing *b = pick_backing_locked(slice);
        if (!b) { ok = false; break; }
        uint64_t off = b->next_off;
        if (off + slice > b->length) {
            uint64_t want = (off + slice + GROW - 1) / GROW * GROW;
            if (!ftruncate(b->fd, (off_t)want)) b->length = want;
        }
        uint64_t addr = at + done;
        if (off + slice > b->length || !make_room() ||
            mmap((void *)(uintptr_t)addr, slice, prot, MAP_SHARED | MAP_FIXED, b->fd, (off_t)off) !=
                (void *)(uintptr_t)addr) {
            ok = false;
            break;
        }
        b->next_off = (off + slice + page - 1) & ~(page - 1);
        b->live_extents++;
        size_t i = first_after(addr);
        memmove(&extents[i + 1], &extents[i], (count - i) * sizeof(*extents));
        extents[i] = (struct extent){addr, addr + slice, off, b};
        count++;
        atomic_fetch_add(&mapped, slice);
        done += slice;
        unchecked += slice;
        if (unchecked >= DISK_CHECK) {
            unchecked = 0;
            uint64_t space = free_disk(b->fd);
            if (space < DISK_LOW) {
                disk_short = true;
                pinguin_log(NULL, "guest memory: %llu MB left on the disk of its file: new mappings stay anonymous memory",
                            (unsigned long long)(space >> 20));
            }
        }
    }
    if (!ok) {
        if (done) forget_locked(at, done);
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
            off_t d = lseek(x->file->fd, (off_t)pos, SEEK_DATA);
            if (d < 0 && errno == ENXIO) break;
            if (d >= 0) {
                if ((uint64_t)d >= to) break;
                off_t h = lseek(x->file->fd, d, SEEK_HOLE);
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

void pinguin_filemem_rescued(uint64_t pages) { atomic_fetch_add(&rescued, pages); }

void pinguin_filemem_stats(struct pinguin_filemem_stats *s) {
    s->mapped = atomic_load(&mapped);
    s->files = 0;
    s->on_disk = 0;
    if (state > 0) {
        pthread_mutex_lock(&lock);
        s->files = nfiles;
        for (struct backing *b = backings; b; b = b->next) {
            struct stat st;
            if (!fstat(b->fd, &st)) s->on_disk += (uint64_t)st.st_blocks * 512;
        }
        pthread_mutex_unlock(&lock);
    }
    s->punched = atomic_load(&punched);
    s->punch_skipped = atomic_load(&punch_skipped);
    s->punch_failures = atomic_load(&punch_failures);
    s->punch_ms = atomic_load(&punch_ns) / 1000000;
    s->punch_waiting = atomic_load(&punch_waiting);
    s->punches = atomic_load(&punches);
    s->punch_longest_ms = atomic_load(&punch_longest_ns) / 1000000;
    s->rescued = atomic_load(&rescued);
    s->page_ins = page_ins_now();
    s->found_on_disk = atomic_load(&found_on_disk);
    s->refused = atomic_load(&refused);
    s->reused = atomic_load(&reused);
    s->where = where[0] ? where : "unused";
}
