#define _GNU_SOURCE
#include "pinguin.h"
#include "family.h"
#include "codewatch.h"
#include "dispatch.h"
#include "loader.h"
#include "mm.h"
#include "ipc_trace.h"
#include "host.h"
#include "jitpool.h"
#include "linux_abi.h"
#include "pipe.h"
#include "proc.h"
#include "pinguin_signal.h"
#include "syscall.h"
#include "threads.h"
#include "procs.h"
#include "translate.h"
#include "vfs.h"
#include "storeemu.h"
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <unistd.h>

// PINGUIN_NATIVE_SERIAL (see serial_enter): the turn of a process's threads in translated code.
struct pinguin_serial {
    atomic_int busy;        // a thread of the process is in translated code
    atomic_int waiting;     // threads waiting for their turn
    pthread_mutex_t m;      // guards holder and yielder
    pinguin_ctx *holder, *yielder;
};

static atomic_int next_pid = 100;

int pinguin_next_pid(void) { return atomic_fetch_add(&next_pid, 1); }

// FEX keeps its instruction cache coherent as ARM requires, cleaning each cache line it wrote code to (ic ivau) before
// that code runs, once told the processor needs it (CTR_EL0.DIC = 0). Its code pages are then not write-protected: a
// write no longer retires every translation of its page (FEX writes new code next to code it runs, thousands of pages
// a second in Minecraft), and ic ivau retires the translations of that line alone. PINGUIN_NATIVE_NO_TRUST_IC=1: the
// pages are watched as for any other program.
bool pinguin_proc_trusts_ic(const struct pinguin_proc *p) {
    static int on = -1;
    if (on < 0) on = !getenv("PINGUIN_NATIVE_NO_TRUST_IC");
    const char *name = on ? strrchr(p->exe, '/') : NULL;
    return name && !strcmp(name, "/FEX");
}

static void fault(pinguin_ctx *ctx, uint32_t reason) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (reason == PINGUIN_EXIT_SYSREG) {
        uint32_t w = *(const uint32_t *)(uintptr_t)ctx->pc;
        unsigned rt = w & 31, sysreg = (w >> 5) & 0xffff;
        uint64_t value = pinguin_host_idreg(sysreg);
        if (sysreg == 0xd801 && pinguin_proc_trusts_ic(p)) value &= ~(1ull << 29);  // CTR_EL0.DIC: ic ivau is needed
        if (rt != 31) ctx->x[rt] = value;
        ctx->pc += 4;
        return;
    }
    if (reason == PINGUIN_EXIT_ICACHE) {
        uint32_t w = *(const uint32_t *)(uintptr_t)ctx->pc;
        unsigned rt = w & 31;
        if (rt != 31 && pinguin_jit_native(ctx->x[rt])) {
            // FEX's code run as it is: the host's instruction cache drops the line; there is no translation.
            pinguin_host_jit_flush((void *)(uintptr_t)(ctx->x[rt] & ~63ull), 64);
        } else if (pinguin_proc_trusts_ic(p) && rt != 31) {
            uint64_t line = ctx->x[rt] & ~63ull;  // CTR_EL0.IminLine: 64-byte lines
            atomic_fetch_add(&pinguin_stats.ic_lines, 1);
            atomic_fetch_add(&pinguin_stats.ic_blocks, pinguin_cache_invalidate_range(line, line + 64));
        }
        ctx->pc += 4;
        return;
    }
    if (reason == PINGUIN_EXIT_BAD_PC) {
        ctx->thread->fault_pending = PINGUIN_SIGSEGV;
        ctx->thread->fault_code = 1;
        ctx->thread->fault_addr = ctx->pc;
        pinguin_signal_raise_thread(ctx, PINGUIN_SIGSEGV);
        pinguin_signal_deliver_pending(ctx);
        return;
    }
    if (reason == PINGUIN_EXIT_FAULT) {
        pinguin_signal_raise_thread(ctx, ctx->thread->fault_pending);
        pinguin_signal_deliver_pending(ctx);
        return;
    }
    // FEX ends its guest's signal handlers with HLT, so these can come with every signal: report only a few.
    if (__atomic_fetch_add(&p->undefined_reports, 1, __ATOMIC_RELAXED) < 4)
        pinguin_log(p, "pid %d: undefined instruction 0x%08x at 0x%llx", p->pid, *(const uint32_t *)(uintptr_t)ctx->pc,
               (unsigned long long)ctx->pc);
    uint32_t w = *(const uint32_t *)(uintptr_t)ctx->pc;
    int sig = (w & 0xffe0001f) == 0xd4200000 ? PINGUIN_SIGTRAP : PINGUIN_SIGILL;
    ctx->thread->fault_pending = sig;
    ctx->thread->fault_code = sig == PINGUIN_SIGILL ? 1 : 1;
    ctx->thread->fault_addr = ctx->pc;
    pinguin_signal_raise_thread(ctx, sig);
    pinguin_signal_deliver_pending(ctx);
}

void pinguin_request_exits(struct pinguin_proc *p) {
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) pinguin_request_thread_exit(&t->ctx);
    pthread_mutex_unlock(&p->lock);
    pinguin_jit_kick_request();
}

static void request_one(struct pinguin_proc *p, void *arg) {
    (void)arg;
    pinguin_request_exits(p);
}

static void request_all_exits(void) {
    pinguin_procs_for_each(request_one, NULL);
}

static bool code_readable(uint64_t pc) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    if (!ctx || (pc & 3)) return pc && !(pc & 3);
    struct pinguin_proc *p = ctx->thread->proc;
    bool ok = false;
    pthread_mutex_lock(&p->lock);
    size_t lo = 0, hi = p->nmaps;  // the entries are sorted: the first one that ends above pc
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->maps[mid].end <= pc) lo = mid + 1; else hi = mid;
    }
    if (lo < p->nmaps && p->maps[lo].start <= pc) ok = p->maps[lo].prot & (PINGUIN_PROT_READ | PINGUIN_PROT_EXEC);
    pthread_mutex_unlock(&p->lock);
    // The layer's own trampolines live outside the guest map.
    extern bool pinguin_signal_owns_pc(uint64_t pc);
    return ok || pinguin_signal_owns_pc(pc);
}

static void after_exit(pinguin_ctx *ctx) {
    struct pinguin_proc *p = ctx->thread->proc;
    int nice = pinguin_thread_nice(ctx->thread);
    if (__builtin_expect(ctx->thread->applied_nice != nice, 0)) {
        pinguin_host_set_thread_nice(nice);
        ctx->thread->applied_nice = nice;
    }
    pinguin_proc_park(ctx);
    pinguin_family_yield_point(ctx->thread);
    if (__atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE)) { ctx->terminate = 1; return; }
    if (ctx->thread->pending || p->pending) pinguin_signal_deliver_pending(ctx);
}

extern void (*pinguin_on_process_exit)(pinguin_ctx *ctx, int wait_status);
extern void (*pinguin_on_thread_exit)(pinguin_ctx *ctx, int code);

static void process_exit(pinguin_ctx *ctx, int wait_status) {
    struct pinguin_proc *p = ctx->thread->proc;
    static int log_exits = -1;
    if (log_exits < 0) log_exits = !getenv("PINGUIN_NATIVE_LOG_EXITS") ? 0 : !strcmp(getenv("PINGUIN_NATIVE_LOG_EXITS"), "all") ? 2 : 1;
    if (log_exits == 2 || (log_exits && wait_status))
        pinguin_log(p, "pid %d (%s) exits with status 0x%x, pc 0x%llx", p->pid, p->exe, wait_status,
               (unsigned long long)ctx->pc);
    pthread_mutex_lock(&p->lock);
    if (!p->exiting) p->exit_status = wait_status;
    __atomic_store_n(&p->exiting, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->lock);
    pinguin_request_exits(p);
    pinguin_pause_wake();
    ctx->terminate = 1;
}

static void thread_exit(pinguin_ctx *ctx, int code) {
    ctx->thread->exit_code = code;
    ctx->terminate = 1;
}

static void proc_ended(struct pinguin_proc *p) {
    pinguin_proc_on_ended(p);
}

struct pinguin_proc *pinguin_proc_ref(struct pinguin_proc *p) {
    if (p) __atomic_add_fetch(&p->references, 1, __ATOMIC_RELAXED);
    return p;
}

void pinguin_proc_unref(struct pinguin_proc *p) {
    if (!p || __atomic_sub_fetch(&p->references, 1, __ATOMIC_ACQ_REL)) return;
    if (p->root_fd >= 0) {
        close(p->root_fd);
        pinguin_vfs_forget();  // a root opened later may get the same number
    }
    if (p->log_fd >= 0) close(p->log_fd);
    if (p->serial) {
        pthread_mutex_destroy(&p->serial->m);
        free(p->serial);
    }
    pinguin_fdtable_release(p->fds);
    pthread_mutex_destroy(&p->lock);
    pthread_cond_destroy(&p->ended_cv);
    free(p->main_thread);
    free(p->maps);
    free(p->turn_dropped);
    free(p->turn_lent);
    free(p);
}

struct pinguin_proc *pinguin_proc_new(int log_fd) {
    struct pinguin_proc *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->maps = calloc(PINGUIN_MAX_MAPS, sizeof(*p->maps));
    p->fds = pinguin_fdtable_new();
    if (!p->maps || !p->fds) { pinguin_fdtable_release(p->fds); free(p->maps); free(p); return NULL; }
    p->references = 1;
    p->root_fd = -1;
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&p->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_cond_init(&p->ended_cv, NULL);
    p->pid = p->pgid = p->sid = pinguin_next_pid();
    p->mm_id = p->pid;
    p->umask = 022;
    p->log_fd = log_fd < 0 ? -1 : fcntl(log_fd, F_DUPFD_CLOEXEC, 0);
    if (log_fd >= 0 && p->log_fd < 0) { pinguin_proc_unref(p); return NULL; }
    strcpy(p->cwd, "/");
    return p;
}

// ---- serial mode ----
// PINGUIN_NATIVE_SERIAL=1: one thread of a process at a time runs translated code. A thread keeps its turn across its own
// exits (system calls, lookups: handing it over at each one made Java stand still), and gives it up when it blocks in
// a system call or when, others waiting, it was asked to leave translated code (every 2 ms) and then waits a little
// before it tries again. A diagnostic: a fault that goes away with it comes from threads running at once (memory
// order on a real ARM processor, a race), one that stays does not.
static struct pinguin_serial *serial_of(struct pinguin_proc *p) {
    struct pinguin_serial *s = __atomic_load_n(&p->serial, __ATOMIC_ACQUIRE);
    if (s) return s;
    pthread_mutex_lock(&p->lock);
    if (!(s = p->serial) && (s = calloc(1, sizeof(*s)))) {
        pthread_mutex_init(&s->m, NULL);
        __atomic_store_n(&p->serial, s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&p->lock);
    return s;
}

static void serial_enter(pinguin_ctx *ctx) {
    struct pinguin_serial *s = serial_of(ctx->thread->proc);
    if (!s) return;
    pthread_mutex_lock(&s->m);
    bool yield = s->yielder == ctx;
    if (yield) s->yielder = NULL;
    pthread_mutex_unlock(&s->m);
    if (yield) { struct timespec t = {0, 300000}; nanosleep(&t, NULL); }
    int expected = 0;
    if (!atomic_compare_exchange_strong(&s->busy, &expected, 1)) {
        atomic_fetch_add(&s->waiting, 1);
        for (unsigned tries = 0;; tries++) {
            expected = 0;
            if (atomic_compare_exchange_weak(&s->busy, &expected, 1)) break;
            if (tries < 64) sched_yield();
            else { struct timespec t = {0, 50000}; nanosleep(&t, NULL); }
        }
        atomic_fetch_sub(&s->waiting, 1);
    }
    pthread_mutex_lock(&s->m);
    s->holder = ctx;
    pthread_mutex_unlock(&s->m);
}

static void serial_leave(pinguin_ctx *ctx) {
    struct pinguin_serial *s = __atomic_load_n(&ctx->thread->proc->serial, __ATOMIC_ACQUIRE);
    if (!s) return;
    pthread_mutex_lock(&s->m);
    s->holder = NULL;
    pthread_mutex_unlock(&s->m);
    atomic_store(&s->busy, 0);
}

// Every 2 ms, when threads wait: the thread in translated code leaves it and waits a little at its next entry, so
// that one of them takes its turn.
static void serial_preempt_one(struct pinguin_proc *p, void *arg) {
    (void)arg;
    struct pinguin_serial *s = __atomic_load_n(&p->serial, __ATOMIC_ACQUIRE);
    if (!s) return;
    pthread_mutex_lock(&s->m);
    if (s->holder && atomic_load(&s->waiting)) {
        s->yielder = s->holder;
        pinguin_request_thread_exit(s->holder);
    }
    pthread_mutex_unlock(&s->m);
    pinguin_jit_kick_request();
}

static void *serial_preempter(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec t = {0, 2000000};
        nanosleep(&t, NULL);
        pinguin_procs_for_each(serial_preempt_one, NULL);
    }
    return NULL;
}

// Before a wait of the layer that knows nothing of threads (core/pipe.c) touches guest memory again.
static void hold_current(void) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    if (ctx) pinguin_family_hold(ctx->thread);
}
static bool held_current(void) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    return !ctx || pinguin_family_held(ctx->thread);
}

static size_t init_jit_bytes;
static int init_status;

static void initialize_once(void) {
    pinguin_sys_init_all();
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    size_t jit_bytes = __atomic_load_n(&init_jit_bytes, __ATOMIC_RELAXED);
    init_status = pinguin_cache_init(jit_bytes ? jit_bytes : (size_t)256 << 20);
    if (!init_status) pinguin_jit_start_kicker();
    clock_gettime(CLOCK_MONOTONIC, &after);
    pinguin_stats.cache_init_ms = (uint64_t)((after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000);
    if (init_status) return;
    pinguin_fault_handler = fault;
    pinguin_wait_interrupted = pinguin_wait_check;
    pinguin_memory_hold = hold_current;
    pinguin_memory_held = held_current;
    pinguin_after_exit = after_exit;
    pinguin_watch_init();
    pinguin_on_translated_page = pinguin_watch_page;
    pinguin_code_readable = code_readable;
    if (getenv("PINGUIN_NATIVE_SERIAL") && atoi(getenv("PINGUIN_NATIVE_SERIAL"))) {
        pthread_t preempter;
        if (!pthread_create(&preempter, NULL, serial_preempter, NULL)) {
            pthread_detach(preempter);
            pinguin_guest_enter = serial_enter;
            pinguin_guest_leave = serial_leave;
        }
    }
    pinguin_request_all_exits = request_all_exits;
    pinguin_on_process_exit = process_exit;
    pinguin_on_thread_exit = thread_exit;
    pinguin_proc_ended = proc_ended;
    pinguin_host_install_fault_handler();
    char limits[256];
    pinguin_host_raise_limits(limits, sizeof(limits));  // mmap failures describe the limits again
    signal(SIGPIPE, SIG_IGN);  // a guest write to a closed host pipe must fail with EPIPE, not end the app
}

// Several programs may start at once (an X server and its clients), and a host may prepare before any: initialize
// exactly once, with the first caller's code memory size.
static int initialize(size_t jit_bytes) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    size_t unset = 0;
    __atomic_compare_exchange_n(&init_jit_bytes, &unset, jit_bytes, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    pthread_once(&once, initialize_once);
    return init_status;
}

int pinguin_native_prepare(size_t jit_bytes) { return initialize(jit_bytes); }

int pinguin_native_family_probe(int log_fd) {
    struct pinguin_proc logger = {.log_fd = log_fd};
    return pinguin_family_probe(log_fd >= 0 ? &logger : NULL) ? 0 : 1;
}

// PINGUIN_NATIVE_FEX_ENV="KEY=VALUE;KEY=VALUE": entries for the first program's environment, which replace the same keys
// there and which its children inherit. The app passes the host's PINGUIN_NATIVE_ variables only, so this is how a
// device changes an option FEX reads from its environment (FEX_SPINPAUSEWAIT=0) without a build. NULL when unset; the
// caller frees the array and *text.
static const char **guest_environment(const char *const *envp, char **text) {
    const char *extra = getenv("PINGUIN_NATIVE_FEX_ENV");
    if (!extra || !*extra || !(*text = strdup(extra))) return NULL;
    size_t n = 0, items = 1;
    while (envp && envp[n]) n++;
    for (const char *s = extra; *s; s++) items += *s == ';';
    const char **out = calloc(n + items + 1, sizeof(*out));
    char **added = calloc(items, sizeof(*added));
    if (!out || !added) {
        free(out);
        free(added);
        free(*text);
        *text = NULL;
        return NULL;
    }
    size_t count = 0, k = 0;
    char *save = NULL;
    for (char *item = strtok_r(*text, ";", &save); item; item = strtok_r(NULL, ";", &save))
        if (strchr(item, '=') && item[0] != '=') added[count++] = item;
    for (size_t i = 0; i < n; i++) {
        size_t key = strcspn(envp[i], "=");
        bool replaced = false;
        for (size_t j = 0; j < count && !replaced; j++) replaced = !strncmp(added[j], envp[i], key) && added[j][key] == '=';
        if (!replaced) out[k++] = envp[i];
    }
    for (size_t j = 0; j < count; j++) out[k++] = added[j];
    free(added);
    return out;
}

int pinguin_native_run(const pinguin_native_config *cfg) {
    if (initialize(cfg->jit_bytes)) return 127 << 8;
    pinguin_mm_keep_spare_low();
    if (pinguin_x18_raw != (cfg->x18_raw != 0)) {
        pinguin_cache_invalidate_all();
        pinguin_x18_raw = cfg->x18_raw != 0;
    }
    struct pinguin_proc *p = pinguin_proc_new(cfg->log_fd);
    if (!p) return 127 << 8;
    if (pinguin_ipc_trace) {
        static atomic_bool announced;
        if (!atomic_exchange(&announced, true)) pinguin_log(p, "ipc trace: enabled");
    }
    pinguin_family_startup(p);  // nothing unless PINGUIN_NATIVE_FAMILY_PROBE or a family on Darwin asks for it
    p->ppid = 1;
    p->root_fd = open(cfg->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (!realpath(cfg->root, p->root_path)) snprintf(p->root_path, sizeof(p->root_path), "%s", cfg->root);
    if (p->root_fd < 0) {
        pinguin_log(p, "cannot open guest root %s", cfg->root);
        pinguin_proc_unref(p);
        return 127 << 8;
    }
    if (cfg->cwd) {
        // Resolved, as chdir leaves it: a ".." in a relative path takes away the cwd's components as they are
        // (core/vfs.c join_lexically), which is right only when none of them is a link.
        char resolved[PINGUIN_PATH_MAX];
        if (!pinguin_vfs_resolve(p, PINGUIN_AT_FDCWD, cfg->cwd, PINGUIN_FOLLOW_LAST, resolved))
            snprintf(p->cwd, sizeof(p->cwd), "%s", resolved);
        else
            snprintf(p->cwd, sizeof(p->cwd), "%s", cfg->cwd);
    }
    for (int i = 0; i < 3; i++) {
        int fd = dup(cfg->stdio[i]);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        struct pinguin_file *f = pinguin_file_host(fd, i == 0 ? 0 : 1, NULL);
        if (f) pinguin_fd_install_at(p, f, i, false);
        else close(fd);
    }
    struct pinguin_thread *t = pinguin_thread_new(p, p->pid);
    if (!t) { pinguin_proc_unref(p); return 127 << 8; }
    p->main_thread = t;
    p->runner_owned = true;
    uint64_t entry = 0, sp = 0;
    char *extra_text = NULL;
    const char **envp = guest_environment(cfg->envp, &extra_text);
    int r = pinguin_elf_load(p, cfg->argv[0], cfg->argv, envp ? envp : cfg->envp, &entry, &sp);
    free(envp);
    free(extra_text);
    if (r) {
        pinguin_log(p, "cannot run %s: error %d", cfg->argv[0], -r);
        pinguin_mm_release_own(p);
        pinguin_proc_unref(p);
        return (r == -PINGUIN_ENOENT ? 127 : 126) << 8;
    }
    pinguin_procs_register(p);
    if (cfg->pid) __atomic_store_n(cfg->pid, p->pid, __ATOMIC_RELEASE);
    t->ctx.pc = entry;
    t->ctx.sp = sp;
    pinguin_signal_init_thread(&t->ctx);
    pinguin_host_thread_init();
    int nice = pinguin_thread_nice(t);
    if (nice) pinguin_host_set_thread_nice(nice);
    t->applied_nice = nice;
    t->host = pthread_self();
    pinguin_thread_running(1);
    pinguin_run_thread(&t->ctx, pinguin_syscall);
    pinguin_host_thread_exit();
    pinguin_thread_finished(t);
    pthread_mutex_lock(&p->lock);
    while (!p->ended) pthread_cond_wait(&p->ended_cv, &p->lock);
    pthread_mutex_unlock(&p->lock);
    if (getenv("PINGUIN_NATIVE_STATS")) {
        int64_t mapped, peak;
        pinguin_mm_stats(&mapped, &peak);
        pinguin_log(p, "stats mapped_mib=%lld mapped_peak_mib=%lld pipe_peak_kib=%lld blocks=%llu lookups=%llu "
                  "far_chains=%llu cache_bytes=%llu resets=%llu write_faults=%llu pages_checked=%llu stale_exits=%llu "
                  "smc=%llu smc_near=%llu smc_in_place=%llu ic_lines=%llu exits_indirect=%llu exits_chained=%llu "
                  "exits_unchained=%llu exits_other=%llu dispatch_translated=%llu forwards=%llu x18_insns=%llu "
                  "fast_checks=%llu near_addresses=%llu far_addresses=%llu",
               (long long)(mapped >> 20), (long long)(peak >> 20), (long long)(pinguin_pipe_peak_bytes() >> 10),
               (unsigned long long)pinguin_stats.blocks_translated, (unsigned long long)pinguin_stats.lookup_exits,
               (unsigned long long)pinguin_stats.far_chains, (unsigned long long)pinguin_cache_used(),
               (unsigned long long)pinguin_stats.resets, (unsigned long long)pinguin_stats.write_faults,
               (unsigned long long)pinguin_stats.pages_checked, (unsigned long long)pinguin_stats.stale_exits,
               (unsigned long long)pinguin_stats.smc_faults, (unsigned long long)pinguin_stats.smc_neighbour_faults,
               (unsigned long long)pinguin_stats.smc_in_place, (unsigned long long)pinguin_stats.ic_lines,
               (unsigned long long)pinguin_stats.exits_indirect, (unsigned long long)pinguin_stats.exits_chained,
               (unsigned long long)pinguin_stats.exits_unchained, (unsigned long long)pinguin_stats.exits_other,
               (unsigned long long)pinguin_stats.dispatch_translated, (unsigned long long)pinguin_stats.forwards,
               (unsigned long long)pinguin_stats.x18_insns, (unsigned long long)pinguin_stats.fast_checks,
               (unsigned long long)pinguin_stats.near_addresses, (unsigned long long)pinguin_stats.far_addresses);
    }
    int status = p->exit_status;
    pinguin_proc_unref(p);
    return status;
}

bool pinguin_fault_from_host(uint64_t addr) {
    return pinguin_snapshot_fault(addr) || pinguin_watch_write_fault(addr);
}

// A store next to x86 code FEX protects, in the same host page, faults only because of that neighbour: done here,
// FEX no longer hears of it as a write to its code, which it dropped and compiled again although it had not changed
// (hundreds of times a second while Java installs compiled code in Minecraft). Stores into the protected code itself,
// and anything that is not a plain store, still go to FEX.
bool pinguin_store_in_place(void *context, uint32_t word, uint64_t addr, uint64_t x[31], uint64_t *sp, const __uint128_t *v) {
    static int off = -1;
    if (off < 0) off = getenv("PINGUIN_NATIVE_NO_STORE_IN_PLACE") != NULL;
    pinguin_ctx *ctx = context;
    struct pinguin_store s;
    if (off || !pinguin_store_decode(word, x, *sp, v, &s)) return false;
    if (addr < s.addr || addr >= s.addr + s.len) return false;  // not the access that faulted
    if (!pinguin_mm_neighbour_write(ctx->thread->proc, s.addr, s.len, s.data, s.release)) return false;
    if (s.writeback == 31) *sp = s.writeback_value;
    else if (s.writeback >= 0) x[s.writeback] = s.writeback_value;
    atomic_fetch_add(&pinguin_stats.smc_in_place, 1);
    return true;
}

void pinguin_exception_handled(uint64_t ns) {
    atomic_fetch_add(&pinguin_stats.exceptions, 1);
    atomic_fetch_add(&pinguin_stats.exception_ns, ns);
}

void pinguin_guest_fault(void *context, int sig, int code, uint64_t addr) {
    pinguin_ctx *ctx = context;
    struct pinguin_proc *p = ctx->thread->proc;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    ctx->thread->fault_at_ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
    ctx->thread->fault_futex_ns = ctx->thread->fault_syscall_ns = ctx->thread->fault_syscalls = 0;
    if (sig == 11 && code == 2) addr = pinguin_mm_write_fault_address(p, addr);
    addr = pinguin_mm_host_to_low(p, addr);
    ctx->thread->fault_pending = sig;
    ctx->thread->fault_code = code;
    ctx->thread->fault_addr = addr;
    ctx->thread->fault_host_code = 0;
    ctx->thread->fault_host_pc = 0;
}

void pinguin_guest_fault_host(void *context, uint64_t host_code, uint64_t host_pc) {
    pinguin_ctx *ctx = context;
    ctx->thread->fault_host_code = host_code;
    ctx->thread->fault_host_pc = host_pc;
}
