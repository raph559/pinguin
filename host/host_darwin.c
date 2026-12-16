// Darwin (iOS) backend: debugger-authorized JIT memory, TSD-based context register, Mach exception handling
// for code-write and guest faults, and Darwin-to-Linux constant translation.
#include "host.h"
#include "ctx_layout.h"
#include "region_alias.h"
#include "storeemu.h"
#include <TargetConditionals.h>
#include <errno.h>
#include <mach/mach_error.h>
#include <stddef.h>
#include <stdio.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/proc.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t mach_vm_remap(vm_map_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size,
                                   mach_vm_offset_t mask, int flags, vm_map_t src_task, mach_vm_address_t src_address,
                                   boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection,
                                   vm_inherit_t inheritance);

size_t pinguin_host_ctx_offset;
const int pinguin_host_ctx_register_ro = 1;
static pthread_key_t ctx_key;
static pthread_once_t key_once = PTHREAD_ONCE_INIT;

static void make_key(void) {
    pthread_key_create(&ctx_key, NULL);
    // Darwin's TSD array starts at TPIDRRO_EL0 (low 3 bits masked); a key indexes it directly.
    pinguin_host_ctx_offset = (size_t)ctx_key * sizeof(void *);
}

void pinguin_host_bind_ctx(void *ctx) {
    pthread_once(&key_once, make_key);
    pthread_setspecific(ctx_key, ctx);
}

// ---- JIT memory, as UTM's QEMU allocates it under a debugger on iOS 26 and later ----

static int debugger_attached(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info;
    size_t size = sizeof(info);
    info.kp_proc.p_flag = 0;
    if (sysctl(mib, 4, &info, &size, NULL, 0) == -1) return 0;
    return (info.kp_proc.p_flag & P_TRACED) != 0;
}

// What x0 holds after the breakpoint: the address again, or 0xE0000069 from StikDebug's universal script, which takes
// the request as brk #0xf00d instead and authorises nothing for this one.
static uint64_t prepare_jit_region(mach_vm_address_t addr, size_t len) {
    // StikDebug's script answers this breakpoint by authorizing the region's executable pages (TXM).
    register uint64_t x0 __asm__("x0") = addr;
    register uint64_t x1 __asm__("x1") = len;
    __asm__ volatile("brk #0x69" : "+r"(x0) : "r"(x1) : "memory");
    return x0;
}

// StikDebug authorises the pages by writing a byte to each through debugserver ("$M<addr>,1:69"), with the address
// in 9 hex digits: only its low 36 bits. Code memory at 64 GiB or above had its writes land elsewhere, silently, and
// was refused; where the region lands depends on what the app has mapped by then.
#define DEBUGGER_REACH (1ull << 36)

static kern_return_t region_info(mach_vm_address_t *at, mach_vm_size_t *size, vm_region_flavor_t flavor,
                                 vm_region_info_t info, mach_msg_type_number_t *count);

// The lowest hole of `size` bytes from `bottom` that ends below `limit`, or 0.
static mach_vm_address_t hole_below(mach_vm_address_t bottom, mach_vm_size_t size, uint64_t limit) {
    mach_vm_address_t at = bottom;
    while (at + size <= limit) {
        mach_vm_address_t next = at;
        mach_vm_size_t len = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        if (region_info(&next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n) != KERN_SUCCESS)
            return at;  // nothing mapped from here up
        if (next >= at + size) return at;
        at = (next + len + 0xffff) & ~(mach_vm_address_t)0xffff;
    }
    return 0;
}

// Room for the code memory below that reach, held without access from the engine's load: by the time the app asks
// for the code memory (after its first frame), the space below 64 GiB could hold no hole that large, and the region
// landed at 0x7000000000 and was refused (build 150). The lowest hole there that takes it; the code memory is mapped
// into it when it fits. Trying 1 GiB-aligned places from the top down found none on build 152, while a 560 MiB region
// still fit at 5 GiB: the note says what happened.
#define CODE_ROOM (640ull << 20)
static mach_vm_address_t code_room;
static char code_room_note[160];

__attribute__((constructor)) static void hold_code_room(void) {
#if TARGET_OS_IPHONE
    for (int tries = 0; tries < 4; tries++) {
        mach_vm_address_t hole = hole_below(pinguin_host_va_bottom(), CODE_ROOM, DEBUGGER_REACH);
        if (!hole) {
            snprintf(code_room_note, sizeof(code_room_note), "no hole of %llu MiB below 64 GiB when the engine loaded",
                     (unsigned long long)(CODE_ROOM >> 20));
            return;
        }
        vm_address_t slot = (vm_address_t)hole;
        kern_return_t kr = vm_allocate(mach_task_self(), &slot, (vm_size_t)CODE_ROOM, VM_FLAGS_FIXED);
        if (kr == KERN_SUCCESS) {
            vm_protect(mach_task_self(), slot, (vm_size_t)CODE_ROOM, true, VM_PROT_NONE);
            vm_protect(mach_task_self(), slot, (vm_size_t)CODE_ROOM, false, VM_PROT_NONE);
            code_room = slot;
            snprintf(code_room_note, sizeof(code_room_note), "room held at 0x%llx since the engine loaded",
                     (unsigned long long)slot);
            return;
        }
        snprintf(code_room_note, sizeof(code_room_note), "a hole at 0x%llx when the engine loaded, but holding it "
                 "failed (%d)", (unsigned long long)hole, kr);
    }
#endif
}

// 1 when code written through rw runs at rx, 0 when the kernel refuses it, -1 when it could not be tried.
static int code_runs(void *rw, void *rx);

int pinguin_host_jit_reserve(size_t size, pinguin_jit_region *out) {
    pthread_once(&key_once, make_key);
    int first_prot = PROT_READ | PROT_WRITE;
    if (__builtin_available(iOS 26, *)) first_prot = PROT_READ | PROT_EXEC;
    void *rw = pinguin_host_map_anywhere(size, 0, 0, first_prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (rw == MAP_FAILED) return -pinguin_host_errno_to_linux(errno);
    mach_vm_address_t rx = pinguin_host_va_bottom();
    vm_prot_t cur, max;
    kern_return_t kr = KERN_FAILURE;
    if (code_room && size <= CODE_ROOM) {
        // Into the room held since the engine loaded, once: what the region leaves of it stays held.
        rx = code_room;
        kr = mach_vm_remap(mach_task_self(), &rx, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                           (mach_vm_address_t)(uintptr_t)rw, false, &cur, &max, VM_INHERIT_NONE);
        if (kr == KERN_SUCCESS) code_room = 0;
        else rx = pinguin_host_va_bottom();
    }
    if (kr != KERN_SUCCESS)
        kr = mach_vm_remap(mach_task_self(), &rx, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                           (mach_vm_address_t)(uintptr_t)rw, false, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) { munmap(rw, size); return -PINGUIN_ENOMEM; }
    // Below the debugger's reach, in a hole there if the first place found is above it (another thread may take the
    // hole meanwhile: a few tries).
    uint64_t first_rx = rx;
    mach_vm_address_t last_hole = 0;
    kern_return_t last_kr = KERN_SUCCESS;
    for (int tries = 0; tries < 4 && rx + size > DEBUGGER_REACH; tries++) {
        mach_vm_address_t hole = hole_below(pinguin_host_va_bottom(), size, DEBUGGER_REACH), moved = hole;
        last_hole = hole;
        if (!hole) break;
        last_kr = mach_vm_remap(mach_task_self(), &moved, size, 0, VM_FLAGS_FIXED, mach_task_self(),
                                (mach_vm_address_t)(uintptr_t)rw, false, &cur, &max, VM_INHERIT_NONE);
        if (last_kr == KERN_SUCCESS) {
            munmap((void *)(uintptr_t)rx, size);
            rx = moved;
        }
    }
    if (code_room_note[0] || rx != first_rx || rx + size > DEBUGGER_REACH)
        fprintf(stderr, "PINGUIN code memory at 0x%llx (%llu MiB), first placed at 0x%llx: %s; %s%s\n",
                (unsigned long long)rx, (unsigned long long)(size >> 20), (unsigned long long)first_rx,
                code_room_note[0] ? code_room_note : "no room held",
                rx + size > DEBUGGER_REACH ? "still above the 64 GiB StikDebug can reach"
                : rx != first_rx            ? "moved below the 64 GiB StikDebug can reach"
                                            : "below the 64 GiB StikDebug can reach",
                rx + size <= DEBUGGER_REACH ? ""
                : last_hole                 ? " (a hole was found there, but mapping into it failed)"
                                            : " (no hole that large there)");
    (void)last_kr;
    if (mprotect((void *)(uintptr_t)rx, size, PROT_READ | PROT_EXEC)) {
        munmap((void *)(uintptr_t)rx, size);
        munmap(rw, size);
        return -PINGUIN_EACCES;
    }
    if (__builtin_available(iOS 26, *)) {
        // Whether the debugger was there to answer, and how long it took: a refusal with no debugger left is a request
        // that came too late, one with the debugger still there is a wrong answer.
        int before = debugger_attached();
        uint64_t asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t answer = before ? prepare_jit_region(rx, size) : rx;
        uint64_t answered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        fprintf(stderr, "PINGUIN code memory at 0x%llx-0x%llx: debugger attached %s, %s (%.0f ms), attached after: %s%s\n",
                (unsigned long long)rx, (unsigned long long)(rx + size), before ? "yes" : "no",
                before ? "brk #0x69 answered" : "brk #0x69 not sent", (double)(answered - asked) / 1e6,
                debugger_attached() ? "yes" : "no",
                (answer & 0xffffffffu) == 0xE0000069u ? "; it answered 0xE0000069: StikDebug's universal script, which "
                                                        "takes brk #0xf00d, not this one (choose the legacy script)" : "");
        bool writable = !mprotect(rw, size, PROT_READ | PROT_WRITE);
        int runs = writable ? code_runs(rw, (void *)(uintptr_t)rx) : -1;
        if (!runs && debugger_attached()) {
            // Asked again with the region as it was the first time: both mappings executable.
            fprintf(stderr, "PINGUIN code memory not executable after the debugger answered: asking it again\n");
            if (!mprotect(rw, size, PROT_READ | PROT_EXEC)) prepare_jit_region(rx, size);
            writable = !mprotect(rw, size, PROT_READ | PROT_WRITE);
            runs = writable ? code_runs(rw, (void *)(uintptr_t)rx) : -1;
        }
        if (!runs) fprintf(stderr, "PINGUIN code memory not executable: the debugger did not authorise it\n");
        if (!writable || !runs) {
            munmap((void *)(uintptr_t)rx, size);
            munmap(rw, size);
            return -PINGUIN_EACCES;
        }
    }
    out->rw = rw;
    out->rx = (void *)(uintptr_t)rx;
    out->size = size;
    return 0;
}

int pinguin_host_jit_alias(size_t size, pinguin_jit_region *out) { return pinguin_host_jit_reserve(size, out); }

// Through a second mapping of the same pages, made writable for the moment: the guest's mapping keeps its protection
// all along, so a write another thread makes meanwhile to the protected part still faults.
int pinguin_host_write_through(uint64_t addr, const void *data, size_t len) {
    static int works = -1;  // the first write is read back through the guest's mapping
    if (!works) return -1;
    uint64_t page_size = (uint64_t)getpagesize(), page = addr & ~(page_size - 1);
    mach_vm_size_t size = ((addr + len - 1) | (page_size - 1)) + 1 - page;
    mach_vm_address_t alias = 0;
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &alias, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), page, FALSE, &cur, &max,
                      VM_INHERIT_NONE) != KERN_SUCCESS)
        return -1;
    int r = -1;
    if ((max & VM_PROT_WRITE) &&
        vm_protect(mach_task_self(), (vm_address_t)alias, (vm_size_t)size, FALSE, VM_PROT_READ | VM_PROT_WRITE) ==
            KERN_SUCCESS) {
        uint8_t *to = (uint8_t *)(uintptr_t)(alias + (addr - page));
        // One access where the original store was one: another thread reading it must not see it half written.
        if (len == 8 && !(addr & 7)) __atomic_store_n((uint64_t *)to, *(const uint64_t *)data, __ATOMIC_SEQ_CST);
        else if (len == 4 && !(addr & 3)) __atomic_store_n((uint32_t *)to, *(const uint32_t *)data, __ATOMIC_SEQ_CST);
        else if (len == 2 && !(addr & 1)) __atomic_store_n((uint16_t *)to, *(const uint16_t *)data, __ATOMIC_SEQ_CST);
        else memcpy(to, data, len);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        r = 0;
    }
    vm_deallocate(mach_task_self(), (vm_address_t)alias, (vm_size_t)size);
    if (!r && works < 0) {
        works = !memcmp((const void *)(uintptr_t)addr, data, len);
        if (!works) {
            static const char line[] = "PINGUIN write through a second mapping did not reach the first: off\n";
            ssize_t ignored = write(2, line, sizeof(line) - 1);
            (void)ignored;
            return -1;
        }
    }
    return r;
}

uint64_t pinguin_host_sample_pc(pthread_t thread, uint64_t *x28, uint64_t callers[3]) {
    if (x28) *x28 = 0;
    if (callers) callers[0] = callers[1] = callers[2] = 0;
    if (!thread || pthread_equal(thread, pthread_self())) return 0;
    // The stack's bounds before the thread stops: these may take the thread list's lock, which it could hold.
    uintptr_t top = callers ? (uintptr_t)pthread_get_stackaddr_np(thread) : 0;
    uintptr_t bottom = callers ? top - pthread_get_stacksize_np(thread) : 0;
    mach_port_t port = pthread_mach_thread_np(thread);
    if (thread_suspend(port) != KERN_SUCCESS) return 0;
    arm_thread_state64_t state;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    bool read = thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, &n) == KERN_SUCCESS;
    uint64_t pc = read ? (uint64_t)__darwin_arm_thread_state64_get_pc(state) : 0;
    if (read && x28) *x28 = state.__x[28];
    if (read && callers) {
        // Frame records only where they lie on this thread's host stack: in guest code x29 is the guest's.
        uint64_t fp = (uint64_t)__darwin_arm_thread_state64_get_fp(state);
        callers[0] = (uint64_t)__darwin_arm_thread_state64_get_lr(state) & 0xffffffffffffull;
        for (int i = 1; i < 3 && !(fp & 7) && fp >= bottom && fp + 16 <= top; i++) {
            const uint64_t *record = (const uint64_t *)(uintptr_t)fp;
            callers[i] = record[1] & 0xffffffffffffull;
            if (record[0] <= fp) break;
            fp = record[0];
        }
    }
    thread_resume(port);
    return pc;
}

bool pinguin_host_describe_host_pc(uint64_t pc, char *out, size_t cap) {
    Dl_info info;
    if (!dladdr((const void *)(uintptr_t)pc, &info) || !info.dli_fname) return false;
    const char *name = strrchr(info.dli_fname, '/');
    int n = snprintf(out, cap, "%s+0x%llx", name ? name + 1 : info.dli_fname,
                     (unsigned long long)(pc - (uint64_t)(uintptr_t)info.dli_fbase));
    // The function too when the image says (the kernel's traps: a wait, or an exception's round trip).
    if (info.dli_sname && n > 0 && (size_t)n < cap)
        snprintf(out + n, cap - (size_t)n, " (%s)", info.dli_sname);
    return true;
}

uint64_t pinguin_host_thread_cpu_ns(pthread_t thread) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (!thread || thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, (thread_info_t)&info, &n) != KERN_SUCCESS)
        return 0;
    return ((uint64_t)info.user_time.seconds + (uint64_t)info.system_time.seconds) * 1000000000u +
           ((uint64_t)info.user_time.microseconds + (uint64_t)info.system_time.microseconds) * 1000u;
}

void pinguin_host_jit_flush(void *rx, size_t len) {
    sys_icache_invalidate(rx, len);
}

size_t pinguin_host_page_size(void) {
    return (size_t)getpagesize();
}

// ---- constants ----

int pinguin_host_errno_to_linux(int e) {
    switch (e) {
    case EAGAIN: return PINGUIN_EAGAIN;
    case EDEADLK: return PINGUIN_EDEADLK;
    case ENAMETOOLONG: return PINGUIN_ENAMETOOLONG;
    case ENOTEMPTY: return PINGUIN_ENOTEMPTY;
    case ELOOP: return PINGUIN_ELOOP;
    case ENOSYS: return PINGUIN_ENOSYS;
    case ETIMEDOUT: return PINGUIN_ETIMEDOUT;
    case ECONNREFUSED: return PINGUIN_ECONNREFUSED;
    case EINPROGRESS: return PINGUIN_EINPROGRESS;
    case EALREADY: return PINGUIN_EALREADY;
    case ENOTSOCK: return PINGUIN_ENOTSOCK;
    case EADDRINUSE: return PINGUIN_EADDRINUSE;
    case ECONNRESET: return PINGUIN_ECONNRESET;
    case ENOBUFS: return PINGUIN_ENOBUFS;
    case EISCONN: return PINGUIN_EISCONN;
    case ENOTCONN: return PINGUIN_ENOTCONN;
    case EOVERFLOW: return PINGUIN_EOVERFLOW;
    case ENODATA: return PINGUIN_ENODATA;
    case ENOATTR: return PINGUIN_ENODATA;  // a missing extended attribute
    case ETIME: return PINGUIN_ETIME;
    case EOPNOTSUPP: return PINGUIN_EOPNOTSUPP;
    case ENOTSUP: return PINGUIN_EOPNOTSUPP;
    case EDESTADDRREQ: return 89;
    case EMSGSIZE: return 90;
    case EPROTOTYPE: return 91;
    case ENOPROTOOPT: return 92;
    case EPROTONOSUPPORT: return 93;
    case EAFNOSUPPORT: return 97;
    case EADDRNOTAVAIL: return 99;
    case ENETDOWN: return 100;
    case ENETUNREACH: return 101;
    case ECONNABORTED: return 103;
    case EHOSTUNREACH: return 113;
    case ESTALE: return 116;
    case EDQUOT: return 122;
    case EILSEQ: return 84;
    case ECANCELED: return 125;
    default: return e <= 34 ? e : PINGUIN_EIO;  // 1..34 agree between Darwin and Linux
    }
}

int pinguin_host_open_flags(int l) {
    int h = l & PINGUIN_O_ACCMODE;
    if (l & PINGUIN_O_CREAT) h |= O_CREAT;
    if (l & PINGUIN_O_EXCL) h |= O_EXCL;
    if (l & PINGUIN_O_NOCTTY) h |= O_NOCTTY;
    if (l & PINGUIN_O_TRUNC) h |= O_TRUNC;
    if (l & PINGUIN_O_APPEND) h |= O_APPEND;
    if (l & PINGUIN_O_NONBLOCK) h |= O_NONBLOCK;
    if (l & PINGUIN_O_DIRECTORY) h |= O_DIRECTORY;
    if (l & PINGUIN_O_NOFOLLOW) h |= O_NOFOLLOW;
    if (l & PINGUIN_O_CLOEXEC) h |= O_CLOEXEC;
    if ((l & PINGUIN_O_SYNC) == PINGUIN_O_SYNC) h |= O_SYNC;
    else if (l & PINGUIN_O_DSYNC) h |= O_DSYNC;
    return h;
}

// The app's own files are the guest user's. iOS has them owned by mobile (501), which is not who getuid() says the
// guest is, and programs refuse a home directory owned by someone else (PulseAudio: "Home directory not accessible").
static uint32_t guest_id(uint32_t host, uint32_t own) {
    return host == own ? PINGUIN_GUEST_UID : host;
}

void pinguin_host_stat_to_linux(const struct stat *s, struct pinguin_linux_stat *out) {
    *out = (struct pinguin_linux_stat){
        .st_dev = (uint64_t)s->st_dev, .st_ino = s->st_ino, .st_mode = s->st_mode, .st_nlink = s->st_nlink,
        .st_uid = guest_id(s->st_uid, getuid()), .st_gid = guest_id(s->st_gid, getgid()), .st_rdev = (uint64_t)s->st_rdev, .st_size = s->st_size,
        .st_blksize = s->st_blksize, .st_blocks = s->st_blocks,
        .st_atim = {s->st_atimespec.tv_sec, s->st_atimespec.tv_nsec},
        .st_mtim = {s->st_mtimespec.tv_sec, s->st_mtimespec.tv_nsec},
        .st_ctim = {s->st_ctimespec.tv_sec, s->st_ctimespec.tv_nsec},
    };
}

void pinguin_host_stat_to_statx(const struct stat *s, struct pinguin_linux_statx *out) {
    struct pinguin_linux_stat st;
    pinguin_host_stat_to_linux(s, &st);
    *out = (struct pinguin_linux_statx){
        .stx_mask = 0x7ff, .stx_blksize = (uint32_t)st.st_blksize, .stx_nlink = st.st_nlink, .stx_uid = st.st_uid,
        .stx_gid = st.st_gid, .stx_mode = (uint16_t)st.st_mode, .stx_ino = st.st_ino, .stx_size = (uint64_t)st.st_size,
        .stx_blocks = (uint64_t)st.st_blocks,
        .stx_atime = {st.st_atim.tv_sec, (uint32_t)st.st_atim.tv_nsec, 0},
        .stx_btime = {s->st_birthtimespec.tv_sec, (uint32_t)s->st_birthtimespec.tv_nsec, 0},
        .stx_ctime = {st.st_ctim.tv_sec, (uint32_t)st.st_ctim.tv_nsec, 0},
        .stx_mtime = {st.st_mtim.tv_sec, (uint32_t)st.st_mtim.tv_nsec, 0},
    };
}

// ---- waiting (tests only; guest futexes use the core's queues) ----

static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_cond = PTHREAD_COND_INITIALIZER;

int pinguin_host_wait(_Atomic uint32_t *addr, uint32_t expected, const struct timespec *timeout) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    if (timeout) {
        until.tv_sec += timeout->tv_sec;
        until.tv_nsec += timeout->tv_nsec;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    }
    pthread_mutex_lock(&wait_lock);
    int r = 0;
    while (atomic_load(addr) == expected) {
        if (timeout) {
            if (pthread_cond_timedwait(&wait_cond, &wait_lock, &until) == ETIMEDOUT) { r = -PINGUIN_ETIMEDOUT; break; }
        } else {
            pthread_cond_wait(&wait_cond, &wait_lock);
        }
    }
    pthread_mutex_unlock(&wait_lock);
    return r;
}

int pinguin_host_wake(_Atomic uint32_t *addr, int count) {
    (void)addr;
    pthread_mutex_lock(&wait_lock);
    pthread_cond_broadcast(&wait_cond);
    pthread_mutex_unlock(&wait_lock);
    return count;
}

// ---- CPU features ----

static bool feature(const char *name) {
    int value = 0;
    size_t len = sizeof(value);
    return sysctlbyname(name, &value, &len, NULL, 0) == 0 && value;
}

uint64_t pinguin_host_hwcap(void) {
    uint64_t h = (1ull << 0) | (1ull << 1);  // FP, ASIMD
    if (feature("hw.optional.arm.FEAT_AES")) h |= 1ull << 3;
    if (feature("hw.optional.arm.FEAT_PMULL")) h |= 1ull << 4;
    if (feature("hw.optional.arm.FEAT_SHA1")) h |= 1ull << 5;
    if (feature("hw.optional.arm.FEAT_SHA256")) h |= 1ull << 6;
    if (feature("hw.optional.armv8_crc32")) h |= 1ull << 7;
    if (feature("hw.optional.arm.FEAT_LSE")) h |= 1ull << 8;
    if (feature("hw.optional.arm.FEAT_FP16")) h |= (1ull << 9) | (1ull << 10);
    if (feature("hw.optional.arm.FEAT_RDM")) h |= 1ull << 12;
    if (feature("hw.optional.arm.FEAT_JSCVT")) h |= 1ull << 13;
    if (feature("hw.optional.arm.FEAT_FCMA")) h |= 1ull << 14;
    if (feature("hw.optional.arm.FEAT_LRCPC")) h |= 1ull << 15;
    if (feature("hw.optional.arm.FEAT_DPB")) h |= 1ull << 16;
    if (feature("hw.optional.arm.FEAT_SHA3")) h |= 1ull << 17;
    if (feature("hw.optional.arm.FEAT_DotProd")) h |= 1ull << 20;
    if (feature("hw.optional.arm.FEAT_SHA512")) h |= 1ull << 21;
    if (feature("hw.optional.arm.FEAT_FHM")) h |= 1ull << 23;
    if (feature("hw.optional.arm.FEAT_DIT")) h |= 1ull << 24;
    if (feature("hw.optional.arm.FEAT_LSE2")) h |= 1ull << 25;
    if (feature("hw.optional.arm.FEAT_LRCPC2")) h |= 1ull << 26;
    if (feature("hw.optional.arm.FEAT_FlagM")) h |= 1ull << 27;
    if (feature("hw.optional.arm.FEAT_SSBS")) h |= 1ull << 28;
    if (feature("hw.optional.arm.FEAT_SB")) h |= 1ull << 29;
    return h;
}

uint64_t pinguin_host_hwcap2(void) {
    uint64_t h = 0;
    if (feature("hw.optional.arm.FEAT_DPB2")) h |= 1ull << 0;
    if (feature("hw.optional.arm.FEAT_FlagM2")) h |= 1ull << 7;
    if (feature("hw.optional.arm.FEAT_FRINTTS")) h |= 1ull << 8;
    if (feature("hw.optional.arm.FEAT_I8MM")) h |= 1ull << 13;
    if (feature("hw.optional.arm.FEAT_BF16")) h |= 1ull << 14;
    return h;
}

uint64_t pinguin_host_idreg(uint32_t sysreg) {
    // Values built from the features above; EL1 registers trap at EL0 on Darwin.
    uint64_t caps = pinguin_host_hwcap(), caps2 = pinguin_host_hwcap2();
    switch (sysreg) {
    case 0xc000: return 0x610f0000;                                     // MIDR_EL1: Apple
    case 0xd807: {                                                      // DCZID_EL0 is readable at EL0
        uint64_t v;
        __asm__ volatile("mrs %0, dczid_el0" : "=r"(v));
        return v;
    }
    // CTR_EL0: 64-byte lines (IminLine = DminLine = CWG = ERG = 4), PIPT, and IDC = DIC = 1: guest code runs from the
    // translation cache, so its cache maintenance before running written code is not needed.
    case 0xd801: return 0xb444c004;
    case 0xc005: return 0x80000000;                                     // MPIDR_EL1
    case 0xc020: return 0x1100000011111ull | (1ull << 48);              // ID_AA64PFR0_EL1: EL0-3 AArch64, FP16, DIT
    case 0xc030: {                                                      // ID_AA64ISAR0_EL1
        uint64_t v = 0;
        if (caps & (1ull << 4)) v |= 2ull << 4; else if (caps & (1ull << 3)) v |= 1ull << 4;
        if (caps & (1ull << 5)) v |= 1ull << 8;
        if (caps & (1ull << 21)) v |= 2ull << 12; else if (caps & (1ull << 6)) v |= 1ull << 12;
        if (caps & (1ull << 7)) v |= 1ull << 16;
        if (caps & (1ull << 8)) v |= 2ull << 20;
        if (caps & (1ull << 12)) v |= 1ull << 28;
        if (caps & (1ull << 17)) v |= 1ull << 32;
        if (caps & (1ull << 20)) v |= 1ull << 44;
        if (caps & (1ull << 23)) v |= 1ull << 48;
        if (caps2 & (1ull << 7)) v |= 2ull << 52; else if (caps & (1ull << 27)) v |= 1ull << 52;
        return v;
    }
    case 0xc031: {                                                      // ID_AA64ISAR1_EL1
        uint64_t v = 0;
        if (caps2 & 1) v |= 2; else if (caps & (1ull << 16)) v |= 1;
        if (caps & (1ull << 13)) v |= 1ull << 12;
        if (caps & (1ull << 14)) v |= 1ull << 16;
        if (caps & (1ull << 26)) v |= 2ull << 20; else if (caps & (1ull << 15)) v |= 1ull << 20;
        if (caps2 & (1ull << 8)) v |= 1ull << 32;
        if (caps & (1ull << 29)) v |= 1ull << 36;
        if (caps2 & (1ull << 14)) v |= 1ull << 44;
        if (caps2 & (1ull << 13)) v |= 1ull << 52;
        return v;
    }
    case 0xc032: {                                                      // ID_AA64ISAR2_EL1
        uint64_t v = 0;
        if (feature("hw.optional.arm.FEAT_WFxT")) v |= 2ull << 0;
        if (feature("hw.optional.arm.FEAT_RPRES")) v |= 1ull << 4;
        if (feature("hw.optional.arm.FEAT_CSSC")) v |= 1ull << 52;
        return v;
    }
    case 0xc038: {                                                      // ID_AA64MMFR0_EL1
        uint64_t v = 0;
        if (feature("hw.optional.arm.FEAT_ECV")) v |= 2ull << 60;
        return v;
    }
    case 0xc039: {                                                      // ID_AA64MMFR1_EL1
        uint64_t v = 0;
        if (feature("hw.optional.arm.FEAT_AFP")) v |= 1ull << 44;
        return v;
    }
    case 0xc03a: {                                                      // ID_AA64MMFR2_EL1
        uint64_t v = 0;
        if (caps & (1ull << 25)) v |= 1ull << 32;                       // FEAT_LSE2 (AT)
        return v;
    }
    default: return 0;
    }
}

// ---- faults through Mach exceptions ----
// Thread-level exception ports take precedence over the task-level ports a debugger installs, so guest faults
// reach the layer even while StikDebug is attached.

#pragma pack(4)
typedef struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t code_count;
    int64_t code[2];
    int flavor;
    mach_msg_type_number_t state_count;
    natural_t state[614];
    char trailer[64];
} exc_request;

typedef struct {
    mach_msg_header_t head;
    NDR_record_t ndr;
    kern_return_t ret;
    int flavor;
    mach_msg_type_number_t state_count;
    natural_t state[614];
} exc_reply;
#pragma pack()

bool pinguin_cache_contains(uint64_t host_pc);
uint64_t pinguin_cache_guest_pc(uint64_t host_pc);
void pinguin_cache_restore_borrowed(const void *ctx, uint64_t host_pc, uint64_t *x, uint64_t *sp);
extern uint64_t pinguin_fault_rec[4];
void pinguin_common_exit(void);
void pinguin_fault_exit(void);

static mach_port_t exception_port = MACH_PORT_NULL;
static struct { mach_port_t thread; void *ctx; } bound[1024];
static pthread_mutex_t bound_lock = PTHREAD_MUTEX_INITIALIZER;

static void *ctx_of_thread(mach_port_t thread) {
    void *ctx = NULL;
    pthread_mutex_lock(&bound_lock);
    for (int i = 0; i < 1024; i++) if (bound[i].thread == thread) { ctx = bound[i].ctx; break; }
    pthread_mutex_unlock(&bound_lock);
    return ctx;
}

// A store next to code FEX protects (pinguin_store_in_place): done here, the thread resumes after it.
static bool store_in_place(void *ctx, mach_port_t thread, uint64_t pc, uint64_t addr, arm_thread_state64_t *state) {
    uint32_t word = *(const uint32_t *)(uintptr_t)pc;
    uint64_t x[31], sp = __darwin_arm_thread_state64_get_sp(*state);
    memcpy(x, state->__x, sizeof(state->__x));
    x[29] = (uint64_t)__darwin_arm_thread_state64_get_fp(*state);
    x[30] = (uint64_t)__darwin_arm_thread_state64_get_lr(*state);
    arm_neon_state64_t neon;
    const __uint128_t *v = NULL;
    if (pinguin_store_needs_vectors(word)) {
        mach_msg_type_number_t n = ARM_NEON_STATE64_COUNT;
        if (thread_get_state(thread, ARM_NEON_STATE64, (thread_state_t)&neon, &n) != KERN_SUCCESS) return false;
        v = neon.__v;
    }
    if (!pinguin_store_in_place(ctx, word, addr, x, &sp, v)) return false;
    memcpy(state->__x, x, sizeof(state->__x));
    __darwin_arm_thread_state64_set_fp(*state, x[29]);
    __darwin_arm_thread_state64_set_lr_fptr(*state, (void *)(uintptr_t)x[30]);
    __darwin_arm_thread_state64_set_sp(*state, sp);
    __darwin_arm_thread_state64_set_pc_fptr(*state, (void *)(uintptr_t)(pc + 4));
    return true;
}

extern uint64_t pinguin_native_rec[];
extern uint64_t pinguin_native_lo, pinguin_native_hi;
void pinguin_native_resume_trap(void);
void pinguin_native_fault_counted(void);
bool pinguin_jit_in_trampoline(uint64_t pc);
static inline bool in_pool(uint64_t pc) { return pc - pinguin_native_lo < pinguin_native_hi - pinguin_native_lo; }
static inline bool running(const void *ctx) {
    return __atomic_load_n((const uint32_t *)((const char *)ctx + CTX_RUNNING), __ATOMIC_ACQUIRE) != 0;
}

// Leaves guest code through pinguin_fault_exit with the record given, as the exit stubs would: the registers it does not
// save itself go into the context, and the guest stack (which may be the cause of a fault) is not touched.
static void leave(arm_thread_state64_t *state, void *ctx, const uint64_t *rec, uint64_t pc) {
    uint64_t *regs = ctx;
    regs[0] = state->__x[0];
    regs[1] = state->__x[1];
    regs[16] = state->__x[16];
    regs[17] = state->__x[17];
    *(uint64_t *)((char *)ctx + CTX_SP) = __darwin_arm_thread_state64_get_sp(*state);
    state->__x[0] = (uint64_t)(uintptr_t)ctx;
    state->__x[16] = (uint64_t)(uintptr_t)rec;
    state->__x[17] = pc;
    __darwin_arm_thread_state64_set_pc_fptr(*state, (void *)pinguin_fault_exit);
}

// pinguin_native_resume's load: every register from the context (x1), and on at its pc.
static void resume(arm_thread_state64_t *state) {
    const uint64_t *c = (const uint64_t *)(uintptr_t)state->__x[1];
    for (int i = 0; i < 29; i++) state->__x[i] = c[i];
    __darwin_arm_thread_state64_set_fp(*state, c[29]);
    __darwin_arm_thread_state64_set_lr_fptr(*state, (void *)(uintptr_t)c[30]);
    __darwin_arm_thread_state64_set_sp(*state, c[CTX_SP / 8]);
    __darwin_arm_thread_state64_set_pc_fptr(*state, (void *)(uintptr_t)c[CTX_PC / 8]);
    state->__cpsr = (state->__cpsr & ~0xf0000000u) | (uint32_t)(c[CTX_NZCV / 8] & 0xf0000000u);
}

static kern_return_t handle(exc_request *req, arm_thread_state64_t *state) {
    uint64_t pc = __darwin_arm_thread_state64_get_pc(*state);
    if (req->exception == EXC_BAD_ACCESS && pc == (uint64_t)(uintptr_t)pinguin_native_resume_trap) {
        resume(state);
        return KERN_SUCCESS;
    }
    // Only a bad access names an address; for an undefined instruction the second code is the instruction itself, and
    // Linux gives the pc for SIGILL and SIGTRAP.
    uint64_t addr = req->exception == EXC_BAD_ACCESS && req->code_count > 1 ? (uint64_t)req->code[1] : pc;
    bool translated = pinguin_cache_contains(pc);
    void *ctx = NULL;
    // FEX's code run as it is (core/jitpool.c), or a jump out of it: guest code that no translation holds.
    bool native = false;
    if (!translated && pinguin_native_hi) {
        ctx = ctx_of_thread(req->thread.name);
        native = ctx && running(ctx);
    }
    if (native && !in_pool(pc)) {
        // A jump from FEX's code to code that is never host-executable (FEX's own, translated): pc is the target.
        // The loop runs it, with every register as the jump left it.
        if (req->exception != EXC_BAD_ACCESS || addr != pc) return KERN_FAILURE;
        leave(state, ctx, pinguin_native_rec, pc);
        return KERN_SUCCESS;
    }
    // A misaligned access the processor refuses, such as an exclusive or acquire load across a 16-byte boundary.
    // Linux sends SIGBUS (BUS_ADRALN) for it, and FEX repairs its own from that signal.
    bool misaligned = req->exception == EXC_BAD_ACCESS &&
                      (req->code[0] == EXC_ARM_DA_ALIGN || req->code[0] == EXC_ARM_SP_ALIGN);
    if (req->exception == EXC_BAD_ACCESS && !misaligned && pinguin_fault_from_host(addr)) return KERN_SUCCESS;
    // Breakpoints the layer did not cause (StikDebug's brk #0x69 among them) go on to the debugger.
    if (!translated && !native) return KERN_FAILURE;
    if (!ctx) ctx = ctx_of_thread(req->thread.name);
    if (!ctx) return KERN_FAILURE;
    if (req->exception == EXC_BAD_ACCESS && !misaligned && req->code[0] == KERN_PROTECTION_FAILURE &&
        store_in_place(ctx, req->thread.name, pc, addr, state))
        return KERN_SUCCESS;
    int sig = req->exception == EXC_BAD_INSTRUCTION ? 4 : req->exception == EXC_BREAKPOINT ? 5 : misaligned ? 7 : 11;
    pinguin_guest_fault(ctx, sig, req->exception == EXC_BAD_ACCESS && !misaligned && req->code[0] == KERN_PROTECTION_FAILURE ? 2 : 1,
                   addr);
    pinguin_guest_fault_host(ctx, (uint64_t)req->code[0], pc);
    if (translated) {
        uint64_t sp = __darwin_arm_thread_state64_get_sp(*state);
        pinguin_cache_restore_borrowed(ctx, pc, state->__x, &sp);
        __darwin_arm_thread_state64_set_sp(*state, sp);
    } else {
        pinguin_native_fault_counted();
    }
    leave(state, ctx, pinguin_fault_rec, translated ? pinguin_cache_guest_pc(pc) : pc);
    return KERN_SUCCESS;
}

// Moves a thread found in FEX's code run as it is to pinguin_fault_exit (pinguin_host_kick). A thread stopped in an exception
// keeps what the exception's reply says: the reply comes after and wins, and the kicker tries again. When the thread is
// running translated code instead, reports its host pc in *translated_pc so the kicker can arm that block's exit word.
bool pinguin_host_kick(pthread_t thread, void *ctx, uint64_t *translated_pc) {
    if (translated_pc) *translated_pc = 0;
    mach_port_t port = pthread_mach_thread_np(thread);
    if (port == MACH_PORT_NULL || thread_suspend(port) != KERN_SUCCESS) return false;
    bool moved = false;
    arm_thread_state64_t st;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS) {
        uint64_t pc = __darwin_arm_thread_state64_get_pc(st);
        if (in_pool(pc) && !pinguin_jit_in_trampoline(pc) && running(ctx)) {
            leave(&st, ctx, pinguin_native_rec, pc);
            moved = thread_set_state(port, ARM_THREAD_STATE64, (thread_state_t)&st, n) == KERN_SUCCESS;
        } else if (translated_pc && pinguin_cache_contains(pc) && running(ctx)) {
            *translated_pc = pc;
        }
    }
    thread_resume(port);
    return moved;
}

size_t pinguin_host_take_kick_pcs(uint64_t *out, size_t cap) {
    (void)out;
    (void)cap;
    return 0;
}

static void *exception_server(void *unused) {
    (void)unused;
    // Every guest fault waits for this thread: below the guest threads' class (USER_INTERACTIVE, pinguin_host_thread_init) it
    // waited behind busy ones, and threads that spun until a faulting one went on (Java's safepoints) spun for good.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        exc_request req;
        if (mach_msg(&req.head, MACH_RCV_MSG | MACH_RCV_LARGE, 0, sizeof(req), exception_port, MACH_MSG_TIMEOUT_NONE,
                     MACH_PORT_NULL) != MACH_MSG_SUCCESS)
            continue;
        uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        exc_reply reply = {0};
        reply.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req.head.msgh_bits), 0);
        reply.head.msgh_remote_port = req.head.msgh_remote_port;
        // MIG checks the exact size of a reply with variable-length state.
        reply.head.msgh_size = (mach_msg_size_t)(offsetof(exc_reply, state) + req.state_count * sizeof(natural_t));
        reply.head.msgh_id = req.head.msgh_id + 100;
        reply.ndr = NDR_record;
        reply.flavor = req.flavor;
        reply.state_count = req.state_count;
        memcpy(reply.state, req.state, req.state_count * sizeof(natural_t));
        reply.ret = req.flavor == ARM_THREAD_STATE64 ? handle(&req, (arm_thread_state64_t *)(void *)reply.state)
                                                      : KERN_FAILURE;
        mach_msg(&reply.head, MACH_SEND_MSG, reply.head.msgh_size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                 MACH_PORT_NULL);
        pinguin_exception_handled(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began);
        mach_port_deallocate(mach_task_self(), req.thread.name);
        mach_port_deallocate(mach_task_self(), req.task.name);
    }
    return NULL;
}

// ---- whether the code memory runs ----
// On iOS 26, TXM refuses to run a page the debugger did not authorise (EXC_BAD_ACCESS, KERN_CODESIGN_ERROR = 0x32).
// When StikDebug answered the brk #0x69 without authorising, the first program died on its first block and the
// screen stayed black for 60 s (build 55). A two-instruction stub run at reservation tells it at once.

struct code_probe {
    mach_port_t port;
    void *code;
    int result;
};

static void *probe_thread(void *arg) {
    struct code_probe *probe = arg;
    // Its own exception port, which comes before the debugger's: the refusal reaches only code_runs.
    mach_port_t self = mach_thread_self();
    kern_return_t kr = thread_set_exception_ports(self, EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION, probe->port,
                                                  (exception_behavior_t)(EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES),
                                                  ARM_THREAD_STATE64);
    mach_port_deallocate(mach_task_self(), self);
    // 1 from the stub, or 0 when code_runs returns from it in its place.
    probe->result = kr == KERN_SUCCESS ? ((int (*)(void))probe->code)() : -1;
    mach_msg_header_t done = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), .msgh_size = sizeof(done),
                              .msgh_remote_port = probe->port, .msgh_id = 0};
    mach_msg(&done, MACH_SEND_MSG, sizeof(done), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    return NULL;
}

static int code_runs(void *rw, void *rx) {
    static const uint32_t stub[] = {0x52800020, 0xd65f03c0};  // mov w0, #1; ret
    // On the heap: a probe that never reports keeps it.
    struct code_probe *probe = calloc(1, sizeof(*probe));
    if (!probe) return -1;
    probe->code = rx;
    probe->result = -1;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &probe->port) != KERN_SUCCESS) {
        free(probe);
        return -1;
    }
    mach_port_t port = probe->port;
    if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
        free(probe);
        return -1;
    }
    memcpy(rw, stub, sizeof(stub));
    sys_icache_invalidate(rx, sizeof(stub));
    pthread_t thread;
    bool started = !pthread_create(&thread, NULL, probe_thread, probe), reported = !started;
    if (started) {
        for (;;) {
            exc_request req;
            if (mach_msg(&req.head, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT, 0, sizeof(req), port, 10000,
                         MACH_PORT_NULL) != MACH_MSG_SUCCESS)
                break;
            if (req.head.msgh_id == 0) {
                reported = true;
                break;
            }
            // The refused stub: the thread goes on at its return address with 0 in w0.
            exc_reply reply = {0};
            reply.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req.head.msgh_bits), 0);
            reply.head.msgh_remote_port = req.head.msgh_remote_port;
            reply.head.msgh_size = (mach_msg_size_t)(offsetof(exc_reply, state) + req.state_count * sizeof(natural_t));
            reply.head.msgh_id = req.head.msgh_id + 100;
            reply.ndr = NDR_record;
            reply.flavor = req.flavor;
            reply.state_count = req.state_count;
            memcpy(reply.state, req.state, req.state_count * sizeof(natural_t));
            reply.ret = KERN_FAILURE;
            if (req.flavor == ARM_THREAD_STATE64) {
                arm_thread_state64_t *state = (arm_thread_state64_t *)(void *)reply.state;
                state->__x[0] = 0;
                __darwin_arm_thread_state64_set_pc_fptr(*state, __darwin_arm_thread_state64_get_lr_fptr(*state));
                reply.ret = KERN_SUCCESS;
            }
            mach_msg(&reply.head, MACH_SEND_MSG, reply.head.msgh_size, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                     MACH_PORT_NULL);
            mach_port_deallocate(mach_task_self(), req.thread.name);
            mach_port_deallocate(mach_task_self(), req.task.name);
        }
        if (reported) pthread_join(thread, NULL);
        else pthread_detach(thread);
    }
    memset(rw, 0, sizeof(stub));
    sys_icache_invalidate(rx, sizeof(stub));
    if (!reported) return -1;  // the port and the probe stay with the thread, which never reported
    int result = started ? probe->result : -1;
    mach_port_deallocate(mach_task_self(), port);
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    free(probe);
    return result;
}

// ---- code memory given back (core/jitpool.c) ----
// MADV_FREE_REUSABLE takes pages out of the app's footprint at once, as malloc does with memory it frees; the region
// keeps both its mappings. The pages stay in RAM until the system needs them; one it takes is a new, zero-filled page
// when written again. Tried once on a free page before anything is given back, after the debugger has left: the page
// must stop counting as written seen from the other view (the kernel skips pages it considers shared), and code written
// there afterwards must run. That run is on the page as it was, most likely, not on one the system took and gave anew:
// whether such a page still runs code once the debugger has gone is not tried here, and shows only on the device, under
// memory pressure, as a code signing fault in FEX's code memory.

// Modified or compressed pages.
uint64_t pinguin_host_written_bytes(const void *addr, size_t len) {
    uintptr_t page = (uintptr_t)getpagesize(), at = (uintptr_t)addr & ~(page - 1);
    uintptr_t end = ((uintptr_t)addr + len + page - 1) & ~(page - 1);
    char each[4096];
    uint64_t bytes = 0;
    for (size_t n; at < end; at += n * page) {
        n = (end - at) / page < sizeof(each) ? (end - at) / page : sizeof(each);
        if (mincore((void *)at, n * page, each)) break;
        for (size_t i = 0; i < n; i++) bytes += (each[i] & (MINCORE_MODIFIED | MINCORE_PAGED_OUT)) ? page : 0;
    }
    return bytes;
}

int pinguin_host_jit_discard(void *rw, void *rx, size_t len) {
    (void)rx;
    return madvise(rw, len, MADV_FREE_REUSABLE) ? -1 : 0;
}

void pinguin_host_jit_reuse(void *rw, void *rx, size_t len) {
    (void)rx;
    madvise(rw, len, MADV_FREE_REUSE);
}

int pinguin_host_jit_can_discard(void *rw, void *rx, size_t len, char *why, size_t cap) {
    // Pages the system took back run code again once written (build 328 on an iPad: 245 MiB of them over 690 s);
    // PINGUIN_NATIVE_FEX_JIT_GIVEBACK=0 keeps them all the same.
    const char *setting = getenv("PINGUIN_NATIVE_FEX_JIT_GIVEBACK");
    if (setting && !strcmp(setting, "0")) {
        snprintf(why, cap, "PINGUIN_NATIVE_FEX_JIT_GIVEBACK=0");
        return -1;
    }
    size_t page = (size_t)getpagesize();
    if (len < page) {
        snprintf(why, cap, "no free page to try on");
        return 0;
    }
    // While the debugger is there, a page it did not authorise may run all the same.
    if (debugger_attached()) {
        snprintf(why, cap, "the debugger is still attached");
        return 0;
    }
    volatile uint8_t *first = rw;
    uint8_t byte = first[0];
    first[0] = byte;  // written, whatever the debugger left there
    uint64_t before = pinguin_host_written_bytes(rx, page);
    if (pinguin_host_jit_discard(rw, rx, page)) {
        snprintf(why, cap, "madvise refused it (%d)", errno);
        return -1;
    }
    uint64_t after = pinguin_host_written_bytes(rx, page);
    pinguin_host_jit_reuse(rw, rx, page);
    if (!before || after) {
        snprintf(why, cap, "a page given back at 0x%llx stayed written (%llu bytes, then %llu)",
                 (unsigned long long)(uintptr_t)rx, (unsigned long long)before, (unsigned long long)after);
        return -1;
    }
    int runs = code_runs(rw, rx);
    if (runs != 1) {
        snprintf(why, cap, "code written at 0x%llx after it was given back did not run (%d)",
                 (unsigned long long)(uintptr_t)rx, runs);
        return -1;
    }
    snprintf(why, cap, "tried at 0x%llx: the page stopped counting as written, and code written there again ran",
             (unsigned long long)(uintptr_t)rx);
    return 1;
}

static void report(const char *what, kern_return_t kr) {
    if (kr == KERN_SUCCESS) return;
    char line[128];
    int n = snprintf(line, sizeof(line), "PINGUIN %s failed: %s (%d)\n", what, mach_error_string(kr), kr);
    ssize_t ignored = write(2, line, (size_t)n);
    (void)ignored;
}

static void limit_text(const char *name, int which, char *out, size_t cap) {
    struct rlimit r;
    size_t n = strlen(out);
    if (getrlimit(which, &r)) { snprintf(out + n, cap - n, "%s ?; ", name); return; }
    if (r.rlim_cur != r.rlim_max) {
        struct rlimit raised = {r.rlim_max, r.rlim_max};
        if (!setrlimit(which, &raised)) r.rlim_cur = r.rlim_max;
    }
    if (r.rlim_cur == RLIM_INFINITY) snprintf(out + n, cap - n, "%s unlimited; ", name);
    else snprintf(out + n, cap - n, "%s %llu MiB (hard %llu MiB); ", name, (unsigned long long)(r.rlim_cur >> 20),
                  r.rlim_max == RLIM_INFINITY ? 0ull : (unsigned long long)(r.rlim_max >> 20));
}

void pinguin_host_raise_limits(char *out, size_t cap) {
    out[0] = 0;
    limit_text("address space", RLIMIT_AS, out, cap);
    limit_text("data", RLIMIT_DATA, out, cap);
    struct rlimit nofile;
    if (!getrlimit(RLIMIT_NOFILE, &nofile)) {
        static const rlim_t targets[] = {10240, 4096};
        for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
            rlim_t want = targets[i];
            if (nofile.rlim_max != RLIM_INFINITY && want > nofile.rlim_max) want = nofile.rlim_max;
            if (want <= nofile.rlim_cur) break;
            struct rlimit raised = {want, nofile.rlim_max};
            if (!setrlimit(RLIMIT_NOFILE, &raised)) { nofile.rlim_cur = want; break; }
        }
        size_t n = strlen(out);
        snprintf(out + n, cap - n, "nofile %llu; ", (unsigned long long)nofile.rlim_cur);
    }
}

extern kern_return_t mach_vm_region(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t *size,
                                    vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count,
                                    mach_port_t *object_name);

static kern_return_t region_info(mach_vm_address_t *at, mach_vm_size_t *size, vm_region_flavor_t flavor,
                                 vm_region_info_t info, mach_msg_type_number_t *count) {
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t result = mach_vm_region(mach_task_self(), at, size, flavor, info, count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    return result;
}

uint64_t pinguin_host_footprint(void) {
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) != KERN_SUCCESS) return 0;
    return vm.phys_footprint;
}

bool pinguin_host_move_pages(uint64_t from, uint64_t to, uint64_t len) {
    mach_vm_address_t at = to;
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &at, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), from, false,
                      &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
        return false;
    // Both ranges map the same pages now: a reservation over the source leaves the destination their only owner.
    return mmap((void *)(uintptr_t)from, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED;
}

uint64_t pinguin_host_copy_pages(uint64_t from, uint64_t len) {
    mach_vm_address_t at = 0;
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &at, len, 0, VM_FLAGS_ANYWHERE, mach_task_self(), from, true, &cur, &max,
                      VM_INHERIT_NONE) != KERN_SUCCESS)
        return 0;
    return at;
}

int pinguin_host_page_presence(const void *addr, size_t len, unsigned char *present) {
    if (mincore(addr, len, (char *)present)) return -1;
    for (size_t i = 0, n = len / (size_t)getpagesize(); i < n; i++)
        present[i] = (present[i] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
    return 0;
}

int pinguin_host_page_protection(uint64_t addr) {
    mach_vm_address_t at = addr;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
    if (region_info(&at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n) != KERN_SUCCESS || at > addr)
        return -1;
    return (info.protection & VM_PROT_READ ? PROT_READ : 0) | (info.protection & VM_PROT_WRITE ? PROT_WRITE : 0) |
           (info.protection & VM_PROT_EXECUTE ? PROT_EXEC : 0);
}

uint64_t pinguin_host_memory_available(void) {
#if TARGET_OS_IPHONE
    return os_proc_available_memory();
#else
    return UINT64_MAX;
#endif
}

void pinguin_host_memory_info(uint64_t *total, uint64_t *available) {
    uint64_t physical = 0;
    size_t size = sizeof(physical);
    sysctlbyname("hw.memsize", &physical, &size, NULL, 0);
    *available = pinguin_host_memory_available();
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (*available != UINT64_MAX &&
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS &&
        count >= TASK_VM_INFO_REV1_COUNT) {
        *total = vm.phys_footprint + *available;
        if (physical && *total > physical) *total = physical;
    } else {
        *total = physical;
    }
    if (*available == UINT64_MAX) {
        mach_port_t host = mach_host_self();
        vm_statistics64_data_t stats;
        count = HOST_VM_INFO64_COUNT;
        *available = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&stats, &count) == KERN_SUCCESS
            ? (uint64_t)stats.free_count * pinguin_host_page_size() : 0;
        mach_port_deallocate(mach_task_self(), host);
    }
    if (*available > *total) *available = *total;
}

void pinguin_host_address_space(char *out, size_t cap) {
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) != KERN_SUCCESS) {
        snprintf(out, cap, "task_info failed");
        return;
    }
    uint64_t top = count >= TASK_VM_INFO_REV1_COUNT ? vm.max_address : 0;
    // The largest hole between regions, up to the highest address the task may use.
    mach_vm_address_t at = 0, prev_end = 0;
    uint64_t gap = 0, gap_at = 0, regions = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        if (region_info(&at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n) != KERN_SUCCESS)
            break;
        if (at > prev_end && at - prev_end > gap) { gap = at - prev_end; gap_at = prev_end; }
        prev_end = at + size;
        at += size;
        regions++;
    }
    if (top > prev_end && top - prev_end > gap) { gap = top - prev_end; gap_at = prev_end; }
    snprintf(out, cap, "host virtual size %llu MiB, top 0x%llx, %llu regions, largest free %llu MiB at 0x%llx",
             (unsigned long long)(vm.virtual_size >> 20), (unsigned long long)top, (unsigned long long)regions,
             (unsigned long long)(gap >> 20), (unsigned long long)gap_at);
}

static size_t describe_host(char *out, size_t cap, uint64_t pc) {
    if (pinguin_cache_contains(pc)) return (size_t)snprintf(out, cap, " translated");
    Dl_info info;
    if (!dladdr((void *)(uintptr_t)pc, &info) || !info.dli_fname)
        return (size_t)snprintf(out, cap, " 0x%llx", (unsigned long long)pc);
    const char *name = strrchr(info.dli_fname, '/');
    return (size_t)snprintf(out, cap, " %s+0x%llx%s%s", name ? name + 1 : info.dli_fname,
                            (unsigned long long)(pc - (uint64_t)(uintptr_t)info.dli_fbase), info.dli_sname ? ":" : "",
                            info.dli_sname ? info.dli_sname : "");
}

extern kern_return_t mach_vm_read_overwrite(vm_map_t task, mach_vm_address_t address, mach_vm_size_t size,
                                            mach_vm_address_t data, mach_vm_size_t *outsize);

void pinguin_host_dump_threads(void (*line)(const char *text, void *arg), void *arg) {
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
    thread_t self = mach_thread_self();
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        arm_thread_state64_t st;
        mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
        if (threads[i] != self &&
            thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS) {
            char text[900];
            size_t len = (size_t)snprintf(text, sizeof(text), "host thread %u:", i);
            uint64_t pc = __darwin_arm_thread_state64_get_pc(st), lr = __darwin_arm_thread_state64_get_lr(st);
            uint64_t fp = __darwin_arm_thread_state64_get_fp(st);
            len += describe_host(text + len, sizeof(text) - len, pc);
            if (len < sizeof(text)) len += describe_host(text + len, sizeof(text) - len, lr);
            for (int depth = 0; depth < 10 && fp && !(fp & 7) && len < sizeof(text); depth++) {
                uint64_t frame[2];
                mach_vm_size_t got = 0;
                if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof(frame), (mach_vm_address_t)(uintptr_t)frame,
                                           &got) != KERN_SUCCESS || got != sizeof(frame))
                    break;
                len += describe_host(text + len, sizeof(text) - len, frame[1] & 0x0000ffffffffffffull);
                if (frame[0] <= fp) break;
                fp = frame[0];
            }
            line(text, arg);
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
}

extern kern_return_t mach_vm_region_recurse(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t *size,
                                            natural_t *depth, vm_region_recurse_info_t info,
                                            mach_msg_type_number_t *count);

void pinguin_host_regions(void (*fn)(uint64_t start, uint64_t size, uint64_t dirty, unsigned tag, bool file, void *arg),
                     void *arg) {
    mach_vm_address_t at = 0;
    natural_t depth = 0;
    // A placed Vulkan mapping can alias the buffer's CPU address. Keep the raw VM tag count and measure
    // how much of it we can identify twice, separately from the footprint charged to this process.
    struct pinguin_shared_range *gpu = NULL;
    size_t n = 0, cap = 0;
    uint64_t gpu_bytes = 0, identified = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &count) !=
            KERN_SUCCESS)
            break;
        if (info.is_submap) {
            depth++;
            continue;
        }
        uint64_t dirty = ((uint64_t)info.pages_dirtied + info.pages_swapped_out) * (uint64_t)getpagesize();
        if (dirty && info.user_tag == VM_MEMORY_IOACCELERATOR) {
            gpu_bytes += dirty;
            if (count >= VM_REGION_SUBMAP_INFO_V2_COUNT_64 && info.object_id_full &&
                (info.share_mode == SM_SHARED || info.share_mode == SM_TRUESHARED || info.share_mode == SM_SHARED_ALIASED)) {
                if (n == cap && cap < 8192) {
                    size_t next = cap ? cap * 2 : 128;
                    struct pinguin_shared_range *more = realloc(gpu, next * sizeof(*gpu));
                    if (more) { gpu = more; cap = next; }
                }
                if (n < cap) {
                    gpu[n++] = (struct pinguin_shared_range){info.object_id_full, info.offset, size, dirty};
                    identified += dirty;
                }
            }
        }
        if (dirty) fn(at, size, dirty, info.user_tag, info.external_pager != 0, arg);
        at += size;
    }
    if (gpu_bytes)
        fprintf(stderr, "PINGUIN memory, GPU mappings: %llu MiB dirty or compressed, %llu MiB identified shared, "
                        "%llu MiB repeated in matching ranges\n", (unsigned long long)(gpu_bytes >> 20),
                (unsigned long long)(identified >> 20), (unsigned long long)(pinguin_repeated_bytes(gpu, n) >> 20));
    free(gpu);
}

ssize_t pinguin_host_getxattr(const char *path, int fd, const char *name, void *value, size_t size) {
    return path ? getxattr(path, name, value, size, 0, XATTR_NOFOLLOW) : fgetxattr(fd, name, value, size, 0, 0);
}

int pinguin_host_lookup_without_links(int dirfd, const char *rel, struct stat *st) {
    struct stat own;
    return fstatat(dirfd, rel, st ? st : &own, AT_SYMLINK_NOFOLLOW_ANY);
}

int pinguin_host_setxattr(const char *path, int fd, const char *name, const void *value, size_t size, int linux_flags) {
    int flags = (linux_flags & 1 ? XATTR_CREATE : 0) | (linux_flags & 2 ? XATTR_REPLACE : 0);
    return path ? setxattr(path, name, value, size, 0, flags | XATTR_NOFOLLOW)
                : fsetxattr(fd, name, value, size, 0, flags);
}

ssize_t pinguin_host_listxattr(const char *path, int fd, char *list, size_t size) {
    return path ? listxattr(path, list, size, XATTR_NOFOLLOW) : flistxattr(fd, list, size, 0);
}

int pinguin_host_removexattr(const char *path, int fd, const char *name) {
    return path ? removexattr(path, name, XATTR_NOFOLLOW) : fremovexattr(fd, name, 0);
}

uint64_t pinguin_host_va_bottom(void) { return 1ull << 32; }

uint64_t pinguin_host_va_top(void) {
    task_vm_info_data_t vm;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS &&
        count >= TASK_VM_INFO_REV1_COUNT && vm.max_address)
        return vm.max_address;
    return 1ull << 39;
}

void *pinguin_host_map_anywhere(size_t size, uint64_t align, uint64_t residue, int prot, int flags, int fd, off_t offset) {
    uint64_t bottom = pinguin_host_va_bottom();
    if (!align) {
        // Darwin first searches upward from a hint. Pack ordinary mappings at the low end so large holes survive.
        return mmap((void *)(uintptr_t)bottom, size, prot, flags, fd, offset);
    }

    uint64_t top = pinguin_host_va_top(), end = bottom;
    while (end < top) {
        mach_vm_address_t next = end;
        mach_vm_size_t length = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        kern_return_t result = region_info(&next, &length, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count);
        uint64_t stop = result == KERN_SUCCESS && next < top ? next : top;
        uint64_t address = end + ((residue - end) & (align - 1));
        while (address <= stop && size <= stop - address) {
            // A hint cannot overwrite a mapping that appeared after mach_vm_region.
            void *mapping = mmap((void *)(uintptr_t)address, size, prot, flags, fd, offset);
            if (mapping == (void *)(uintptr_t)address) return mapping;
            if (mapping != MAP_FAILED) munmap(mapping, size);
            address += align;
        }
        if (stop == top || next + length <= end) break;
        end = next + length;
    }
    return mmap((void *)(uintptr_t)bottom, size, prot, flags, fd, offset);
}

void pinguin_host_va_free(uint64_t *total, uint64_t *largest) {
    uint64_t bottom = pinguin_host_va_bottom(), top = pinguin_host_va_top(), prev_end = bottom;
    *total = *largest = 0;
    mach_vm_address_t at = bottom;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        if (region_info(&at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n) != KERN_SUCCESS || at >= top)
            break;
        if (at > prev_end) {
            *total += at - prev_end;
            if (at - prev_end > *largest) *largest = at - prev_end;
        }
        prev_end = at + size;
        at += size;
    }
    if (top > prev_end) {
        *total += top - prev_end;
        if (top - prev_end > *largest) *largest = top - prev_end;
    }
}

void pinguin_host_address_map(char *out, size_t cap) {
    // Totals by the region's tag (VM_MEMORY_*: 0 is plain mmap, which guest memory uses) and the largest regions.
    static uint64_t by_tag[256];
    memset(by_tag, 0, sizeof(by_tag));
    struct { uint64_t at, size; unsigned tag, prot; } big[6] = {{0}};
    mach_vm_address_t at = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_extended_info_data_t info;
        mach_msg_type_number_t n = VM_REGION_EXTENDED_INFO_COUNT;
        if (region_info(&at, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &n) != KERN_SUCCESS)
            break;
        by_tag[info.user_tag & 255] += size;
        for (int i = 0; i < 6; i++)
            if (size > big[i].size) {
                memmove(&big[i + 1], &big[i], (size_t)(5 - i) * sizeof(big[0]));
                big[i].at = at; big[i].size = size; big[i].tag = info.user_tag; big[i].prot = (unsigned)info.protection;
                break;
            }
        at += size;
    }
    size_t len = (size_t)snprintf(out, cap, "by tag:");
    for (int shown = 0; shown < 6 && len < cap; shown++) {
        int best = -1;
        for (int t = 0; t < 256; t++) if (by_tag[t] && (best < 0 || by_tag[t] > by_tag[best])) best = t;
        if (best < 0) break;
        len += (size_t)snprintf(out + len, cap - len, " %d=%llu MiB", best, (unsigned long long)(by_tag[best] >> 20));
        by_tag[best] = 0;
    }
    for (int i = 0; i < 6 && big[i].size && len < cap; i++)
        len += (size_t)snprintf(out + len, cap - len, "%s0x%llx %llu MiB tag %u prot %u", i ? ", " : "; largest: ",
                                (unsigned long long)big[i].at, (unsigned long long)(big[i].size >> 20), big[i].tag,
                                big[i].prot);
    // On the iPhone a guard region (VM_MEMORY_GUARD) covers 64 to 448 GiB. Whether a fixed mapping may replace part
    // of it decides whether guest memory could use that range: probe one page in its middle.
    for (int i = 0; i < 6 && big[i].size && len < cap; i++) {
        if (big[i].tag != VM_MEMORY_GUARD || big[i].size < (1ull << 32)) continue;
        uint64_t probe = (big[i].at + big[i].size / 2) & ~(uint64_t)0xffffff;
        void *got = mmap((void *)(uintptr_t)probe, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        int e = got == MAP_FAILED ? errno : 0;
        if (got != MAP_FAILED) munmap(got, 16384);
        len += (size_t)snprintf(out + len, cap - len, "; fixed page in the guard at 0x%llx: %s", (unsigned long long)probe,
                                got == MAP_FAILED ? strerror(e) : got == (void *)(uintptr_t)probe ? "ok" : "moved");
        break;
    }
}

void pinguin_host_install_fault_handler(void) {
    if (exception_port != MACH_PORT_NULL) return;
    report("mach_port_allocate", mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &exception_port));
    report("mach_port_insert_right",
           mach_port_insert_right(mach_task_self(), exception_port, exception_port, MACH_MSG_TYPE_MAKE_SEND));
    pthread_t server;
    pthread_create(&server, NULL, exception_server, NULL);
    pthread_detach(server);
}

void pinguin_host_set_thread_nice(int nice) {
    qos_class_t qos = nice >= 10 ? QOS_CLASS_BACKGROUND
                    : nice >= 1  ? QOS_CLASS_UTILITY
                                 : QOS_CLASS_USER_INTERACTIVE;
    pthread_set_qos_class_self_np(qos, 0);
}

const char *pinguin_host_nice_class(int nice) {
    return nice >= 10 ? "background" : nice >= 1 ? "utility" : "user-interactive";
}

// Mach's time-constraint policy, as Core Audio's own threads have: the scheduler runs the thread at each period ahead of
// every QoS class, and takes the policy back if it works for longer than it said.
int pinguin_host_set_thread_realtime(uint64_t period_ns, uint64_t computation_ns) {
    mach_timebase_info_data_t base;
    if (mach_timebase_info(&base) != KERN_SUCCESS || !base.numer) return -1;
    uint32_t period = (uint32_t)(period_ns * base.denom / base.numer);
    thread_time_constraint_policy_data_t policy = {
        .period = period,
        .computation = (uint32_t)(computation_ns * base.denom / base.numer),
        .constraint = period,
        .preemptible = TRUE,
    };
    mach_port_t self = mach_thread_self();
    kern_return_t r = thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                                        THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(), self);
    return r == KERN_SUCCESS ? 0 : -1;
}

void pinguin_host_thread_init(void) {
    // Guest threads run what the user is looking at (a game's server and render threads): the highest class, which iOS
    // keeps on the performance cores. They used to inherit whatever the thread that started them had.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    mach_port_t self = mach_thread_self();
    report("thread_set_exception_ports",
           thread_set_exception_ports(self, EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | EXC_MASK_BREAKPOINT,
                                      exception_port,
                                      (exception_behavior_t)(EXCEPTION_STATE_IDENTITY | MACH_EXCEPTION_CODES),
                                      ARM_THREAD_STATE64));
    void *ctx = pthread_getspecific(ctx_key);
    pthread_mutex_lock(&bound_lock);
    int slot = -1;
    for (int i = 0; i < 1024; i++) {
        if (bound[i].thread == self) { slot = i; break; }
        if (slot < 0 && !bound[i].thread) slot = i;
    }
    if (slot >= 0) { bound[slot].thread = self; bound[slot].ctx = ctx; }
    pthread_mutex_unlock(&bound_lock);
}

void pinguin_host_thread_exit(void) {
    mach_port_t self = mach_thread_self();
    pthread_mutex_lock(&bound_lock);
    for (int i = 0; i < 1024; i++) {
        if (bound[i].thread == self) {
            // Drop the reference pinguin_host_thread_init's mach_thread_self() took, along with this one.
            mach_port_deallocate(mach_task_self(), bound[i].thread);
            bound[i].thread = MACH_PORT_NULL;
            bound[i].ctx = NULL;
        }
    }
    pthread_mutex_unlock(&bound_lock);
    mach_port_deallocate(mach_task_self(), self);
}
