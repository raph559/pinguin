#define _GNU_SOURCE
#include "host.h"
#include "ctx_layout.h"
#include "storeemu.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>

// Through /proc/self/mem, which writes past the page protection; the guest's mapping keeps it all along.
int pinguin_host_write_through(uint64_t addr, const void *data, size_t len) {
    static int fd = -2, works = -1;
    if (fd == -2) fd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    if (fd < 0 || !works) return -1;
    if (pwrite(fd, data, len, (off_t)addr) != (ssize_t)len) return -1;
    if (works < 0) {
        works = !memcmp((const void *)(uintptr_t)addr, data, len);  // qemu-user may map guest memory elsewhere
        if (!works) {
            static const char line[] = "PINGUIN write through /proc/self/mem did not reach the guest's memory: off\n";
            ssize_t ignored = write(2, line, sizeof(line) - 1);
            (void)ignored;
            return -1;
        }
    }
    return 0;
}

uint64_t pinguin_host_sample_pc(pthread_t thread, uint64_t *x28, uint64_t callers[3]) {
    (void)thread;
    if (x28) *x28 = 0;
    if (callers) callers[0] = callers[1] = callers[2] = 0;
    // Not on the PC: under qemu a signal only lands between its translation blocks, so samples piled up at block starts
    // (and the signals themselves upset Java runs). The profiler is for the phone, which stops the thread where it is.
    return 0;
}

bool pinguin_host_describe_host_pc(uint64_t pc, char *out, size_t cap) {
    (void)pc;
    (void)out;
    (void)cap;
    return false;
}

uint64_t pinguin_host_thread_cpu_ns(pthread_t thread) {
    clockid_t clock;
    struct timespec t;
    if (!thread || pthread_getcpuclockid(thread, &clock) || clock_gettime(clock, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <sys/syscall.h>
#include <unistd.h>

size_t pinguin_host_ctx_offset = 0;
const int pinguin_host_ctx_register_ro = 0;

// Fork snapshots include the entire host page at either end of a FEX code mapping.
// In the 16 KiB simulation a 4 KiB-aligned pool could extend that last page past
// the reservation. Align both views, keeping offset zero for the shared file.
static void *map_jit(size_t size, int prot, int flags, int fd) {
    size_t page = pinguin_host_page_size();
    if (page <= (size_t)getpagesize()) return mmap(NULL, size, prot, flags, fd, 0);
    if (size > SIZE_MAX - page) { errno = ENOMEM; return MAP_FAILED; }
    char *area = mmap(NULL, size + page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return MAP_FAILED;
    size_t prefix = (-(uintptr_t)area) & (page - 1);
    char *base = area + prefix;
    if (mmap(base, size, prot, flags | MAP_FIXED, fd, 0) == MAP_FAILED) {
        int error = errno;
        munmap(area, size + page);
        errno = error;
        return MAP_FAILED;
    }
    if (prefix) munmap(area, prefix);
    munmap(base + size, page - prefix);
    return base;
}

int pinguin_host_jit_reserve(size_t size, pinguin_jit_region *out) {
    // PINGUIN_NATIVE_JIT_DUAL=1: as on iOS, code is written through one view and runs from another, which is never
    // writable (tests of FEX's code run as it is, whose writes must all go through the writable view).
    if (getenv("PINGUIN_NATIVE_JIT_DUAL")) {
        int r = pinguin_host_jit_alias(size, out);
        if (!r && mprotect(out->rx, size, PROT_READ | PROT_EXEC)) r = -pinguin_host_errno_to_linux(errno);
        return r;
    }
    void *p = map_jit(size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    if (p == MAP_FAILED) return -pinguin_host_errno_to_linux(errno);
    out->rw = out->rx = p;
    out->size = size;
    return 0;
}

// The memory files behind the regions mapped twice. A page leaves memory mapped that way only when it is punched out of
// the file: madvise(MADV_DONTNEED) drops one view's mapping of it, and qemu-user ignores MADV_REMOVE.
static struct { char *rw; size_t size; int fd; } jit_files[8];
static size_t njit_files;
static pthread_mutex_t jit_files_lock = PTHREAD_MUTEX_INITIALIZER;

int pinguin_host_jit_alias(size_t size, pinguin_jit_region *out) {
    int fd = (int)syscall(SYS_memfd_create, "pinguin-fex-code", 0u);
    if (fd < 0) return -pinguin_host_errno_to_linux(errno);
    void *rw = MAP_FAILED, *rx = MAP_FAILED;
    if (!ftruncate(fd, (off_t)size)) {
        rw = map_jit(size, PROT_READ | PROT_WRITE, MAP_SHARED, fd);
        rx = map_jit(size, PROT_READ, MAP_SHARED, fd);
    }
    int e = errno;
    if (rw == MAP_FAILED || rx == MAP_FAILED) {
        close(fd);
        if (rw != MAP_FAILED) munmap(rw, size);
        if (rx != MAP_FAILED) munmap(rx, size);
        return -pinguin_host_errno_to_linux(e);
    }
    pthread_mutex_lock(&jit_files_lock);
    if (njit_files < sizeof(jit_files) / sizeof(jit_files[0])) jit_files[njit_files++] = (typeof(jit_files[0])){rw, size, fd};
    else close(fd);  // its pages then stay written once used (pinguin_host_jit_can_discard says so)
    pthread_mutex_unlock(&jit_files_lock);
    out->rw = rw;
    out->rx = rx;
    out->size = size;
    return 0;
}

// The memory file behind rw and the offset of rw in it, or -1 for memory mapped once.
static int jit_file(void *rw, size_t len, off_t *offset) {
    int fd = -1;
    pthread_mutex_lock(&jit_files_lock);
    for (size_t i = 0; i < njit_files && fd < 0; i++)
        if ((char *)rw >= jit_files[i].rw && (size_t)((char *)rw - jit_files[i].rw) + len <= jit_files[i].size) {
            fd = jit_files[i].fd;
            *offset = (off_t)((char *)rw - jit_files[i].rw);
        }
    pthread_mutex_unlock(&jit_files_lock);
    return fd;
}

int pinguin_host_jit_can_discard(void *rw, void *rx, size_t len, char *why, size_t cap) {
    off_t offset;
    if (rw != rx && jit_file(rw, len, &offset) < 0) {
        snprintf(why, cap, "no memory file behind its two views");
        return -1;
    }
    snprintf(why, cap, rw != rx ? "punched out of the memory file behind both views" : "dropped with MADV_DONTNEED");
    return 1;
}

int pinguin_host_jit_discard(void *rw, void *rx, size_t len) {
    off_t offset = 0;
    int fd = rw != rx ? jit_file(rw, len, &offset) : -1;
    if (fd >= 0) return fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, (off_t)len) ? -1 : 0;
    return rw == rx && !madvise(rw, len, MADV_DONTNEED) ? 0 : -1;
}

void pinguin_host_jit_reuse(void *rw, void *rx, size_t len) {
    (void)rw;
    (void)rx;
    (void)len;  // pages punched or dropped come back as zeros when written
}

// Resident pages, whether a program wrote them or only read them (the PC's tests write what they count).
uint64_t pinguin_host_written_bytes(const void *addr, size_t len) {
    uintptr_t page = (uintptr_t)getpagesize(), at = (uintptr_t)addr & ~(page - 1);
    uintptr_t end = ((uintptr_t)addr + len + page - 1) & ~(page - 1);
    unsigned char each[4096];
    uint64_t bytes = 0;
    for (size_t n; at < end; at += n * page) {
        n = (end - at) / page < sizeof(each) ? (end - at) / page : sizeof(each);
        if (mincore((void *)at, n * page, each)) break;
        for (size_t i = 0; i < n; i++) bytes += (each[i] & 1) ? page : 0;
    }
    return bytes;
}

void pinguin_host_jit_flush(void *rx, size_t len) {
    __builtin___clear_cache((char *)rx, (char *)rx + len);
}

// PINGUIN_NATIVE_PAGE_SIZE=16384 makes the layer round and report pages as on iOS, to reproduce its behavior here.
size_t pinguin_host_page_size(void) {
    static size_t size;
    if (!size) {
        const char *forced = getenv("PINGUIN_NATIVE_PAGE_SIZE");
        size = forced ? (size_t)strtoul(forced, NULL, 0) : (size_t)sysconf(_SC_PAGESIZE);
    }
    return size;
}

int pinguin_host_errno_to_linux(int host_errno) {
    return host_errno;
}

int pinguin_host_open_flags(int linux_flags) {
    return linux_flags;
}

// The runner's own files are the guest user's, as on iOS (host_darwin.c).
static uint32_t guest_id(uint32_t host, uint32_t own) {
    return host == own ? PINGUIN_GUEST_UID : host;
}

void pinguin_host_stat_to_linux(const struct stat *s, struct pinguin_linux_stat *out) {
    *out = (struct pinguin_linux_stat){
        .st_dev = s->st_dev, .st_ino = s->st_ino, .st_mode = s->st_mode, .st_nlink = (uint32_t)s->st_nlink,
        .st_uid = guest_id(s->st_uid, getuid()), .st_gid = guest_id(s->st_gid, getgid()), .st_rdev = s->st_rdev, .st_size = s->st_size,
        .st_blksize = (int32_t)s->st_blksize, .st_blocks = s->st_blocks,
        .st_atim = {s->st_atim.tv_sec, s->st_atim.tv_nsec},
        .st_mtim = {s->st_mtim.tv_sec, s->st_mtim.tv_nsec},
        .st_ctim = {s->st_ctim.tv_sec, s->st_ctim.tv_nsec},
    };
}

void pinguin_host_stat_to_statx(const struct stat *s, struct pinguin_linux_statx *out) {
    *out = (struct pinguin_linux_statx){
        .stx_mask = 0x7ff, .stx_blksize = (uint32_t)s->st_blksize, .stx_nlink = (uint32_t)s->st_nlink,
        .stx_uid = guest_id(s->st_uid, getuid()), .stx_gid = guest_id(s->st_gid, getgid()), .stx_mode = (uint16_t)s->st_mode, .stx_ino = s->st_ino,
        .stx_size = (uint64_t)s->st_size, .stx_blocks = (uint64_t)s->st_blocks,
        .stx_atime = {s->st_atim.tv_sec, (uint32_t)s->st_atim.tv_nsec},
        .stx_btime = {s->st_mtim.tv_sec, (uint32_t)s->st_mtim.tv_nsec},
        .stx_ctime = {s->st_ctim.tv_sec, (uint32_t)s->st_ctim.tv_nsec},
        .stx_mtime = {s->st_mtim.tv_sec, (uint32_t)s->st_mtim.tv_nsec},
        .stx_rdev_major = major(s->st_rdev), .stx_rdev_minor = minor(s->st_rdev),
        .stx_dev_major = major(s->st_dev), .stx_dev_minor = minor(s->st_dev),
    };
}

int pinguin_host_wait(_Atomic uint32_t *addr, uint32_t expected, const struct timespec *timeout) {
    long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, timeout, NULL, 0);
    return r == 0 ? 0 : -pinguin_host_errno_to_linux(errno);
}

int pinguin_host_wake(_Atomic uint32_t *addr, int count) {
    long r = syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
    return r < 0 ? -pinguin_host_errno_to_linux(errno) : (int)r;
}

// What the guest is told it may use: the host's features among those the iOS host offers (host_darwin.c), which the
// translator knows the general registers of. qemu-user's CPU offers SVE, SME, MTE and the memory-copy instructions,
// whose register operands core/a64.c does not decode: OpenSSL's SVE ChaCha20 and SHA-3 then gave wrong results here,
// in code the iPhone never runs.
uint64_t pinguin_host_hwcap(void) {
    // host_darwin.c's bits: 0-1, 3-10, 12-17, 20-21 and 23-29; not EVTSTRM (2), CPUID (11), SM3/SM4 (18-19), SVE (22)
    const uint64_t offered = 0x3fb3f7fbull;
    return getauxval(AT_HWCAP) & offered;
}

uint64_t pinguin_host_hwcap2(void) {
    const uint64_t offered = (1ull << 0) | (1ull << 7) | (1ull << 8) | (1ull << 13) | (1ull << 14);  // DPB2, FlagM2,
    return getauxval(AT_HWCAP2) & offered;                                                          // FRINT, I8MM, BF16
}

#define READ_ID(name) ({ uint64_t _v; __asm__ volatile("mrs %0, " #name : "=r"(_v)); _v; })

uint64_t pinguin_host_idreg(uint32_t sysreg) {
    switch (sysreg) {
    case 0xc000: return READ_ID(midr_el1);
    case 0xc005: return READ_ID(mpidr_el1);
    case 0xd801: return READ_ID(ctr_el0);
    case 0xc006: return READ_ID(revidr_el1);
    case 0xc020: return READ_ID(id_aa64pfr0_el1);
    case 0xc021: return READ_ID(id_aa64pfr1_el1);
    case 0xc028: return READ_ID(id_aa64dfr0_el1);
    case 0xc030: return READ_ID(id_aa64isar0_el1);
    case 0xc031: return READ_ID(id_aa64isar1_el1);
    case 0xc038: return READ_ID(id_aa64mmfr0_el1);
    case 0xc039: return READ_ID(id_aa64mmfr1_el1);
    // DCZID_EL0 with DZP set: qemu-user, which runs the PC tests, crashes when its DC ZVA helper meets a page the
    // layer write-protects, so glibc must not use DC ZVA there.
    case 0xd807: return 0x14;
    default: return 0;
    }
}

bool pinguin_cache_contains(uint64_t host_pc);
uint64_t pinguin_cache_guest_pc(uint64_t host_pc);
void pinguin_cache_restore_borrowed(const void *ctx, uint64_t host_pc, uint64_t *x, uint64_t *sp);
extern uint64_t pinguin_fault_rec[4];
void pinguin_common_exit(void);
void pinguin_fault_exit(void);
void pinguin_native_resume_trap(void);
void pinguin_native_fault_counted(void);

// A store next to code FEX protects (pinguin_store_in_place): done here, the thread resumes after it.
static bool store_in_place(void *ctx, ucontext_t *uc, uint64_t addr) {
    uint32_t word = *(const uint32_t *)(uintptr_t)uc->uc_mcontext.pc;
    const __uint128_t *v = NULL;
    if (pinguin_store_needs_vectors(word)) {
        for (size_t at = 0; at + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
            const struct _aarch64_ctx *head = (const void *)&uc->uc_mcontext.__reserved[at];
            if (!head->magic || !head->size) break;
            if (head->magic == FPSIMD_MAGIC) { v = ((const struct fpsimd_context *)head)->vregs; break; }
            at += head->size;
        }
        if (!v) return false;
    }
    uint64_t *x = (uint64_t *)uc->uc_mcontext.regs, sp = uc->uc_mcontext.sp;
    if (!pinguin_store_in_place(ctx, word, addr, x, &sp, v)) return false;
    uc->uc_mcontext.sp = sp;
    uc->uc_mcontext.pc += 4;
    return true;
}

// The context this thread's guest code runs with, kept in front of its signal stack: TPIDR_EL0 holds it only while
// guest code runs (pinguin_enter), which tells FEX's code run as it is (core/jitpool.c), and jumps out of it, from the
// layer's own code.
#define ALT_MAGIC 0x4d44414c54435458ull
struct alt_head { uint64_t magic; void *ctx; };
static _Thread_local void *bound;
static _Thread_local struct alt_head *guest_altstack;
static _Thread_local stack_t previous_altstack;

static void *bound_ctx(void) {  // async-signal-safe
    stack_t ss;
    if (sigaltstack(NULL, &ss) || !ss.ss_sp) return NULL;
    const struct alt_head *h = (const struct alt_head *)ss.ss_sp - 1;
    return h->magic == ALT_MAGIC ? h->ctx : NULL;
}

extern uint64_t pinguin_native_rec[];
extern uint64_t pinguin_native_lo, pinguin_native_hi;
bool pinguin_jit_in_trampoline(uint64_t pc);
static inline bool in_pool(uint64_t pc) { return pc - pinguin_native_lo < pinguin_native_hi - pinguin_native_lo; }

// Leaves guest code through pinguin_fault_exit with the record given, as the exit stubs would: the registers it does not
// save itself go into the context, and the guest stack (which may be the cause of a fault) is not touched.
static void leave(ucontext_t *uc, uint64_t ctx, const uint64_t *rec, uint64_t pc) {
    uint64_t *regs = (uint64_t *)(uintptr_t)ctx;
    regs[0] = uc->uc_mcontext.regs[0];
    regs[1] = uc->uc_mcontext.regs[1];
    regs[16] = uc->uc_mcontext.regs[16];
    regs[17] = uc->uc_mcontext.regs[17];
    *(uint64_t *)(uintptr_t)(ctx + CTX_SP) = uc->uc_mcontext.sp;
    uc->uc_mcontext.regs[0] = ctx;
    uc->uc_mcontext.regs[16] = (uint64_t)(uintptr_t)rec;
    uc->uc_mcontext.regs[17] = pc;
    uc->uc_mcontext.pc = (uint64_t)(uintptr_t)pinguin_fault_exit;
}

// pinguin_native_resume's load: every register from the context (x1), and on at its pc.
static void resume(ucontext_t *uc) {
    const uint64_t *c = (const uint64_t *)(uintptr_t)uc->uc_mcontext.regs[1];
    for (int i = 0; i < 31; i++) uc->uc_mcontext.regs[i] = c[i];
    uc->uc_mcontext.sp = c[CTX_SP / 8];
    uc->uc_mcontext.pc = c[CTX_PC / 8];
    uc->uc_mcontext.pstate = (uc->uc_mcontext.pstate & ~0xf0000000ull) | (c[CTX_NZCV / 8] & 0xf0000000ull);
}

static void on_fault(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext.pc;
    if (sig == SIGSEGV && pc == (uint64_t)(uintptr_t)pinguin_native_resume_trap) { resume(uc); return; }
    uint64_t thread_reg;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(thread_reg));
    bool translated = pinguin_cache_contains(pc);
    // FEX's code run as it is, or a jump out of it: guest code that no translation holds.
    bool native = !translated && pinguin_native_hi && thread_reg && thread_reg == (uint64_t)(uintptr_t)bound_ctx();
    bool in_guest = translated || native;
    if (native && !in_pool(pc)) {
        // A jump from FEX's code to code that is never host-executable (FEX's own, translated): pc is the target.
        // The loop runs it, with every register as the jump left it.
        leave(uc, thread_reg, pinguin_native_rec, pc);
        return;
    }
    // Guest code runs with TPIDR_EL0 pointing at its context; the handler needs the host thread pointer.
    if (in_guest) __asm__ volatile("msr tpidr_el0, %0" : : "r"(((const uint64_t *)(uintptr_t)thread_reg)[CTX_HOST_TPIDR / 8]));
    bool misaligned = sig == SIGBUS && info->si_code == BUS_ADRALN;  // no protection change would cure it
    bool handled = (sig == SIGSEGV || sig == SIGBUS) && !misaligned &&
                   pinguin_fault_from_host((uint64_t)(uintptr_t)info->si_addr);
    if (!handled && in_guest && sig == SIGSEGV && info->si_code == SEGV_ACCERR)
        handled = store_in_place((void *)(uintptr_t)thread_reg, uc, (uint64_t)(uintptr_t)info->si_addr);
    if (!handled && in_guest) {
        if (translated)
            pinguin_cache_restore_borrowed((const void *)(uintptr_t)thread_reg, pc, (uint64_t *)uc->uc_mcontext.regs,
                                      (uint64_t *)&uc->uc_mcontext.sp);
        else
            pinguin_native_fault_counted();
        // Leave guest code through the common exit, as an exit stub would, reporting the fault.
        int guest_sig = sig == SIGBUS ? 7 : sig == SIGILL ? 4 : sig == SIGTRAP ? 5 : 11;
        pinguin_guest_fault((void *)(uintptr_t)thread_reg, guest_sig, info->si_code, (uint64_t)(uintptr_t)info->si_addr);
        pinguin_guest_fault_host((void *)(uintptr_t)thread_reg, (uint64_t)info->si_code, pc);
        leave(uc, thread_reg, pinguin_fault_rec, translated ? pinguin_cache_guest_pc(pc) : pc);
        handled = true;
    }
    if (in_guest) __asm__ volatile("msr tpidr_el0, %0" : : "r"(thread_reg));
    if (handled) return;
    char line[160];
    int n = snprintf(line, sizeof(line), "PINGUIN host fault %d at on_fault%+lld (lr on_fault%+lld), address 0x%llx\n", sig,
                     (long long)(pc - (uint64_t)(uintptr_t)on_fault), (long long)(uc->uc_mcontext.regs[30] - (uint64_t)(uintptr_t)on_fault),
                     (unsigned long long)(uintptr_t)info->si_addr);
    ssize_t ignored = write(2, line, (size_t)n);
    (void)ignored;
    signal(sig, SIG_DFL);
}

// pinguin_host_kick's signal: a thread in FEX's code run as it is leaves it, with every register; one in translated
// code records its host pc into a small lock-free table so the kicker arms that block's exit word outside signal context.
#define KICK_SIGNAL SIGPWR
static _Atomic uint64_t kick_pcs[32];
static _Atomic uint32_t kick_pc_idx;

static void on_kick(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext.pc, thread_reg;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(thread_reg));
    if (!thread_reg || thread_reg != (uint64_t)(uintptr_t)bound_ctx()) return;
    if (in_pool(pc) && !pinguin_jit_in_trampoline(pc)) {
        leave(uc, thread_reg, pinguin_native_rec, pc);
        return;
    }
    if (pinguin_cache_contains(pc)) {
        uint32_t slot = atomic_fetch_add_explicit(&kick_pc_idx, 1, memory_order_relaxed) & 31;
        atomic_store_explicit(&kick_pcs[slot], pc, memory_order_release);
    }
}

size_t pinguin_host_take_kick_pcs(uint64_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < 32 && n < cap; i++) {
        uint64_t pc = atomic_exchange_explicit(&kick_pcs[i], 0, memory_order_acq_rel);
        if (pc) out[n++] = pc;
    }
    return n;
}

// Under qemu the signal lands between its translation blocks, which is enough: the handler moves a thread it finds in
// the pool or records its translated pc. One found elsewhere gets another on the kicker's next round.
bool pinguin_host_kick(pthread_t thread, void *ctx, uint64_t *translated_pc) {
    (void)ctx;
    if (translated_pc) *translated_pc = 0;
    return !pthread_kill(thread, KICK_SIGNAL);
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
    if (!getrlimit(RLIMIT_NOFILE, &nofile) && nofile.rlim_cur < 4096) {
        rlim_t want = nofile.rlim_max != RLIM_INFINITY && nofile.rlim_max < 10240 ? nofile.rlim_max : 10240;
        if (want > nofile.rlim_cur) {
            struct rlimit raised = {want, nofile.rlim_max};
            if (!setrlimit(RLIMIT_NOFILE, &raised)) nofile.rlim_cur = want;
        }
    }
}

// mincore says only what is resident: a swapped page would read as empty. The PC runs the tests, without that pressure.
// As on iOS, it answers once for every page of pinguin_host_page_size() the range touches, which for a range beginning
// inside a page is one more than len / page.
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

uint64_t pinguin_host_footprint(void) {
    unsigned long long size = 0, resident = 0;
    FILE *statm = fopen("/proc/self/statm", "r");
    if (!statm) return 0;
    int n = fscanf(statm, "%llu %llu", &size, &resident);
    fclose(statm);
    return n == 2 ? (uint64_t)resident * (uint64_t)sysconf(_SC_PAGESIZE) : 0;
}

bool pinguin_host_move_pages(uint64_t from, uint64_t to, uint64_t len) {
    return mremap((void *)(uintptr_t)from, len, len, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
                  (void *)(uintptr_t)to) != MAP_FAILED;
}

uint64_t pinguin_host_copy_pages(uint64_t from, uint64_t len) {
    (void)from;
    (void)len;
    return 0;  // no copy-on-write duplicate of a range: the family keeps a file of its memory instead
}

int pinguin_host_page_presence(const void *addr, size_t len, unsigned char *present) {
    uintptr_t page = pinguin_host_page_size(), real = (uintptr_t)getpagesize(), step = page / real;
    uintptr_t at = (uintptr_t)addr & ~(page - 1), end = ((uintptr_t)addr + len + page - 1) & ~(page - 1);
    unsigned char each[4096];
    if (!step || step > sizeof(each) || sizeof(each) % step) return -1;
    for (size_t i = 0, bytes; at < end; at += bytes) {
        bytes = end - at < sizeof(each) * real ? end - at : sizeof(each) * real;
        if (mincore((void *)at, bytes, each)) return -1;
        for (size_t k = 0; k < bytes / real; k += step, i++) {
            present[i] = 0;
            for (size_t j = 0; j < step; j++) present[i] |= each[k + j] & 1;
        }
    }
    return 0;
}

int pinguin_host_page_protection(uint64_t addr) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return -1;
    char line[512];
    int prot = -1;
    while (prot < 0 && fgets(line, sizeof(line), maps)) {
        unsigned long long start, end;
        char r, w, x;
        if (sscanf(line, "%llx-%llx %c%c%c", &start, &end, &r, &w, &x) == 5 && start <= addr && addr < end)
            prot = (r == 'r' ? PROT_READ : 0) | (w == 'w' ? PROT_WRITE : 0) | (x == 'x' ? PROT_EXEC : 0);
    }
    fclose(maps);
    return prot;
}

// Tests can supply fixed headroom or simulate an app limit. Approximate anonymous memory with
// resident pages less file-backed and shared pages, so reserving address space alone costs nothing.
uint64_t pinguin_host_memory_available(void) {
    const char *mib = getenv("PINGUIN_NATIVE_MEMORY_MB");
    if (mib) return strtoull(mib, NULL, 10) << 20;
    const char *limit_mib = getenv("PINGUIN_NATIVE_MEMORY_LIMIT_MB");
    if (!limit_mib) return UINT64_MAX;
    uint64_t limit = strtoull(limit_mib, NULL, 10) << 20;
    unsigned long long size, resident, shared;
    FILE *statm = fopen("/proc/self/statm", "r");
    if (!statm) return UINT64_MAX;
    int fields = fscanf(statm, "%llu %llu %llu", &size, &resident, &shared);
    fclose(statm);
    if (fields != 3 || resident < shared) return UINT64_MAX;
    uint64_t used = (uint64_t)(resident - shared) * (uint64_t)sysconf(_SC_PAGESIZE);
    return used < limit ? limit - used : 0;
}

void pinguin_host_memory_info(uint64_t *total, uint64_t *available) {
    struct sysinfo info = {0};
    sysinfo(&info);
    *total = (uint64_t)info.totalram * info.mem_unit;
    uint64_t left = pinguin_host_memory_available();
    const char *limit_mib = getenv("PINGUIN_NATIVE_MEMORY_LIMIT_MB");
    if (limit_mib && !getenv("PINGUIN_NATIVE_MEMORY_MB") && left != UINT64_MAX)
        *total = strtoull(limit_mib, NULL, 10) << 20;
    *available = left == UINT64_MAX ? (uint64_t)info.freeram * info.mem_unit : left;
    if (*available > *total) *available = *total;
}

void pinguin_host_address_space(char *out, size_t cap) {
    // The largest hole between the mappings listed in /proc/self/maps.
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) { snprintf(out, cap, "no /proc/self/maps"); return; }
    unsigned long long lo, hi, prev = 0, gap = 0, gap_at = 0, total = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
        if (lo > prev && lo - prev > gap) { gap = lo - prev; gap_at = prev; }
        prev = hi;
        total += hi - lo;
    }
    fclose(f);
    snprintf(out, cap, "host virtual size %llu MiB, largest free %llu MiB at 0x%llx below the last mapping",
             total >> 20, gap >> 20, gap_at);
}

void pinguin_host_address_map(char *out, size_t cap) { snprintf(out, cap, "see /proc/self/maps"); }

// Darwin's AT_SYMLINK_NOFOLLOW_ANY, through openat2's RESOLVE_NO_SYMLINKS (Linux 5.6). Without openat2 (qemu-user
// has none), each component is checked in turn, with the same answers.
int pinguin_host_lookup_without_links(int dirfd, const char *rel, struct stat *out) {
    struct { uint64_t flags, mode, resolve; } how = {O_PATH | O_CLOEXEC, 0, 0x04 /* RESOLVE_NO_SYMLINKS */};
    long fd = syscall(SYS_openat2, dirfd, rel, &how, sizeof(how));
    if (fd >= 0) {
        int r = out ? fstat((int)fd, out) : 0;
        close((int)fd);
        return r;
    }
    if (errno != ENOSYS) return -1;
    char prefix[4096];
    size_t len = strlen(rel);
    if (len >= sizeof(prefix)) return errno = ENAMETOOLONG, -1;
    memcpy(prefix, rel, len + 1);
    for (size_t i = 0; i <= len; i++) {
        if (prefix[i] != '/' && prefix[i]) continue;
        if (!i || prefix[i - 1] == '/') continue;
        char end = prefix[i];
        prefix[i] = '\0';
        struct stat st;
        int r = fstatat(dirfd, prefix, &st, AT_SYMLINK_NOFOLLOW);
        prefix[i] = end;
        if (r) return -1;
        if (S_ISLNK(st.st_mode)) return errno = ELOOP, -1;
        if (end && !S_ISDIR(st.st_mode)) return errno = ENOTDIR, -1;
        if (!end && out) *out = st;
    }
    return 0;
}

ssize_t pinguin_host_getxattr(const char *path, int fd, const char *name, void *value, size_t size) {
    return path ? lgetxattr(path, name, value, size) : fgetxattr(fd, name, value, size);
}

int pinguin_host_setxattr(const char *path, int fd, const char *name, const void *value, size_t size, int linux_flags) {
    return path ? lsetxattr(path, name, value, size, linux_flags) : fsetxattr(fd, name, value, size, linux_flags);
}

ssize_t pinguin_host_listxattr(const char *path, int fd, char *list, size_t size) {
    return path ? llistxattr(path, list, size) : flistxattr(fd, list, size);
}

int pinguin_host_removexattr(const char *path, int fd, const char *name) {
    return path ? lremovexattr(path, name) : fremovexattr(fd, name);
}

size_t pinguin_host_free_ranges(const char *maps, uint64_t from, uint64_t to, uint64_t keep, uint64_t (*out)[2],
                                size_t max) {
    size_t n = 0;
    uint64_t at = from;
    for (const char *line = maps; line && *line && at < to;) {
        const char *next = strchr(line, '\n');
        size_t len = next ? (size_t)(next - line) : strlen(line);
        char *end;
        uint64_t s = strtoull(line, &end, 16), e = *end == '-' ? strtoull(end + 1, &end, 16) : 0;
        if (e > s) {
            if (memmem(line, len, "[stack]", 7)) s = s > keep ? s - keep : 0;  // room for the main stack to grow
            if (s > at) {
                if (n < max) out[n][0] = at, out[n][1] = s < to ? s : to, n++;
            }
            if (e > at) at = e;
        }
        line = next ? next + 1 : NULL;
    }
    if (at < to && n < max) out[n][0] = at, out[n][1] = to, n++;
    return n;
}

// Holds the free ranges of [from, to) (no access, nothing reserved), so that the host's later mappings, and the
// programs' with them, are made below from. False when the host's map could not be read whole.
static bool hold_above(uint64_t from, uint64_t to) {
    static char maps[1 << 17];
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = 0;
    ssize_t r;
    while (len < sizeof(maps) - 1 && (r = read(fd, maps + len, sizeof(maps) - 1 - len)) > 0) len += (size_t)r;
    close(fd);
    maps[len] = 0;
    if (len == sizeof(maps) - 1) return false;
    // The main stack's limit, at most 1 GiB, and the kernel's guard gap below it (256 pages).
    uint64_t keep = 8ull << 20;
    struct rlimit stack;
    if (!getrlimit(RLIMIT_STACK, &stack) && stack.rlim_cur != RLIM_INFINITY && stack.rlim_cur > keep) keep = stack.rlim_cur;
    if (keep > (1ull << 30)) keep = 1ull << 30;
    keep += 256 * (uint64_t)getpagesize();
    static uint64_t ranges[512][2];
    size_t n = pinguin_host_free_ranges(maps, from, to, keep, ranges, 512);
    for (size_t i = 0; i < n; i++)
        mmap((void *)(uintptr_t)ranges[i][0], ranges[i][1] - ranges[i][0], PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    return true;
}

// The process's first stack (AT_RANDOM points into it), not the caller's, which may be a thread stack mapped anywhere.
static uint64_t main_stack(void) {
    uint64_t stack = getauxval(AT_RANDOM);
    return stack ? stack : (uint64_t)(uintptr_t)__builtin_frame_address(0);
}

// Whether mmap places mappings bottom up from a quarter of the address space (ADDR_COMPAT_LAYOUT), not down from below
// the stack.
static bool bottom_up(void) {
    int persona = personality(0xffffffff);
    return persona != -1 && (persona & ADDR_COMPAT_LAYOUT);
}

// The command line the process was started with, whole: run through the dynamic loader (ld.so --library-path DIR
// pinguin-linux ...), main's argv has lost the loader's own arguments, and /proc/self/exe is the loader. NULL when it
// cannot be read. One allocation, the strings after the pointers.
static char **started_with(void) {
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    size_t cap = 1 << 16, len = 0;
    char *text = malloc(cap);
    ssize_t r;
    while (text && (r = read(fd, text + len, cap - len)) > 0) {
        len += (size_t)r;
        if (len == cap) text = realloc(text, cap *= 2);
    }
    close(fd);
    if (!text || !len) { free(text); return NULL; }
    size_t n = 0;
    for (size_t i = 0; i < len; i++) n += !text[i];
    char **args = malloc((n + 1) * sizeof(char *) + len);
    if (!args) { free(text); return NULL; }
    char *strings = (char *)(args + n + 1);
    memcpy(strings, text, len);
    free(text);
    size_t k = 0;
    for (size_t i = 0; i < len && k < n; i += strlen(strings + i) + 1) args[k++] = strings + i;
    args[k] = NULL;
    return args;
}

void pinguin_host_start(char **argv) {
    (void)argv;
    // An arm64 kernel built for 48-bit addresses places mappings just below its stack, above 2^47: started again with
    // the layout that places them bottom up, from 2^46, they are made below 2^47 with free space above each, as on
    // x86-64 below its stack (Mono asks for its code near its first mappings).
    if (main_stack() > (1ull << 47) && !bottom_up() && !getenv("PINGUIN_BOTTOM_UP")) {
        int persona = personality(0xffffffff);
        char **args = started_with();
        if (args && persona != -1 && personality((unsigned long)persona | ADDR_COMPAT_LAYOUT) != -1) {
            setenv("PINGUIN_BOTTOM_UP", "1", 1);
            execv("/proc/self/exe", args);
            personality((unsigned long)persona);  // not started again: the space above 2^47 is held instead
        }
        free(args);
    }
    unsetenv("PINGUIN_BOTTOM_UP");
    pinguin_host_va_top();
}

// The top of the address space the programs see: the power of two above the process's stack, which Linux places at the
// top, 47 bits at least. 47 bits on x86-64 and under qemu. Above that (an arm64 kernel built for 48-bit addresses,
// GitHub's arm64 runners), the programs see 47 bits, as on x86-64, and mappings are made below 2^47: bottom up
// (pinguin_host_start), or else with the space above 2^47 held. FEX, seeing 48, set its own allocator up above 2^47,
// where pinguin-linux's binary, its libraries and its first mappings were, shared by every program; it reserved the gaps
// its own map showed, failed on those that were not free (assertions are off in its release builds) and handed out
// memory it never held, and the x86-64 program faulted there (an alternate signal stack test, at every run of the
// matrix). The space was held at first: then mappings were made down from 2^47, and an address asked for above a
// program's first mapping fell in what was held.
static uint64_t va_top;

static void find_va_top(void) {
    uint64_t stack = main_stack(), t;
    for (t = 1ull << 47; t <= stack && t < (1ull << 56); t <<= 1) {}
    if (t > (1ull << 47) && (bottom_up() || hold_above(1ull << 47, t))) t = 1ull << 47;
    va_top = t;
}

uint64_t pinguin_host_va_top(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_va_top);
    return va_top;
}
void pinguin_host_va_free(uint64_t *total, uint64_t *largest) { *total = *largest = 0; }
uint64_t pinguin_host_va_bottom(void) {
    static int emu = -1;
    if (emu < 0) {
        const char *v = getenv("PINGUIN_NATIVE_EMULATE_LOW4G");
        emu = v && strcmp(v, "0") != 0;
    }
    return emu ? (1ull << 32) : (64 << 10);  // vm.mmap_min_addr (or simulated iOS 4 GiB floor)
}

void *pinguin_host_map_anywhere(size_t size, uint64_t align, uint64_t residue, int prot, int flags, int fd, off_t offset) {
    void *first = mmap(NULL, size, prot, flags, fd, offset);
    if (!align || first == MAP_FAILED || ((uintptr_t)first & (align - 1)) == residue) return first;
    uintptr_t from = (uintptr_t)first + ((residue - (uintptr_t)first) & (align - 1));
    munmap(first, size);
    uint64_t bottom = pinguin_host_va_bottom(), top = pinguin_host_va_top();
    for (int pass = 0; pass < 2; pass++) {
        uint64_t address = pass ? bottom + ((residue - bottom) & (align - 1)) : from;
        uint64_t stop = pass ? from : top;
        for (unsigned i = 0; i < 1024 && address <= stop && size <= stop - address; i++, address += align) {
            void *mapping = mmap((void *)(uintptr_t)address, size, prot, flags, fd, offset);
            if (mapping == (void *)(uintptr_t)address) return mapping;
            if (mapping != MAP_FAILED) munmap(mapping, size);
        }
    }
    return mmap(NULL, size, prot, flags, fd, offset);
}

void pinguin_host_dump_threads(void (*line)(const char *text, void *arg), void *arg) { (void)line; (void)arg; }

void pinguin_host_regions(void (*fn)(uint64_t start, uint64_t size, uint64_t dirty, unsigned tag, bool file, void *arg),
                     void *arg) {
    (void)fn;
    (void)arg;
}

void pinguin_host_install_fault_handler(void) {
    struct sigaction sa = {0};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    // FEX's code run as it is raises these itself (hlt, udf, brk), where translated code exits instead.
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
    struct sigaction kick = {0};
    kick.sa_sigaction = on_kick;
    kick.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&kick.sa_mask);
    sigaction(KICK_SIGNAL, &kick, NULL);
}

void pinguin_host_set_thread_nice(int nice) {
    (void)nice;
}

const char *pinguin_host_nice_class(int nice) {
    (void)nice;
    return "unchanged on Linux";
}

// An unprivileged process gets no real-time policy on Linux; the PC has cores to spare anyway.
int pinguin_host_set_thread_realtime(uint64_t period_ns, uint64_t computation_ns) {
    (void)period_ns;
    (void)computation_ns;
    return -1;
}

void pinguin_host_thread_init(void) {
    stack_t ss = {0};
    ss.ss_size = 256 * 1024;
    struct alt_head *h = malloc(ss.ss_size + sizeof(*h));
    if (!h) return;
    *h = (struct alt_head){ALT_MAGIC, bound};
    ss.ss_sp = h + 1;
    if (sigaltstack(&ss, &previous_altstack)) free(h);
    else guest_altstack = h;
}

// pinguin_enter sets TPIDR_EL0 itself; the fault handlers find the context in front of the signal stack (bound_ctx).
void pinguin_host_bind_ctx(void *ctx) {
    bound = ctx;
    if (guest_altstack) guest_altstack->ctx = ctx;
}

void pinguin_host_thread_exit(void) {
    if (guest_altstack && !sigaltstack(&previous_altstack, NULL)) {
        free(guest_altstack);
        guest_altstack = NULL;
    }
}
