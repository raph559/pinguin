#include "pinguin_signal.h"
#include "family.h"
#include "linux_abi.h"
#include "procs.h"
#include "mm.h"
#include "host.h"
#include "translate.h"
#include "dispatch.h"
#include "codewatch.h"
#include "jitpool.h"
#include "protlog.h"
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static _Thread_local pinguin_ctx *current_ctx;

void pinguin_signal_init_thread(pinguin_ctx *ctx) {
    current_ctx = ctx;
    pinguin_host_bind_ctx(ctx);
}
pinguin_ctx *pinguin_current_ctx(void) { return current_ctx; }
void pinguin_signal_forget_thread(void) {
    pinguin_host_bind_ctx(NULL);
    current_ctx = NULL;
}

void pinguin_signal_raise_thread(pinguin_ctx *ctx, int sig) {
    __atomic_or_fetch(&ctx->thread->pending, PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
}

int pinguin_signal_send(struct pinguin_proc *p, int sig, int code, int from_pid) {
    if (sig < 0 || sig > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    if (sig == 0) return 0;
    pthread_mutex_lock(&p->lock);
    p->siginfo_code[sig] = code;
    p->siginfo_pid[sig] = from_pid;
    pthread_mutex_unlock(&p->lock);
    __atomic_or_fetch(&p->pending, PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
    pinguin_request_exits(p);
    if (sig == PINGUIN_SIGKILL) pinguin_pause_wake();
    return 0;
}

// A signal for one thread (tgkill, which pthread_kill uses) stays pending for that thread alone. Sent to the process
// instead, another thread could take it: a Mono game's garbage collector, which pauses each thread with one, stopped.
int pinguin_signal_send_thread(struct pinguin_proc *p, int tid, int sig, int code, int from_pid) {
    if (sig < 0 || sig > PINGUIN_NSIG) return -PINGUIN_EINVAL;
    pthread_mutex_lock(&p->lock);
    struct pinguin_thread *t = p->threads;
    while (t && t->tid != tid) t = t->next;
    if (t && sig) {
        p->siginfo_code[sig] = code;
        p->siginfo_pid[sig] = from_pid;
        __atomic_or_fetch(&t->pending, PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
    }
    pthread_mutex_unlock(&p->lock);
    if (!t) return -PINGUIN_ESRCH;
    if (sig) pinguin_request_exits(p);  // the thread notices it in translated code or in its wait
    return 0;
}

static const uint64_t synchronous = PINGUIN_SIG_BIT(PINGUIN_SIGILL) | PINGUIN_SIG_BIT(PINGUIN_SIGTRAP) | PINGUIN_SIG_BIT(PINGUIN_SIGSEGV) |
                                    PINGUIN_SIG_BIT(PINGUIN_SIGBUS) | PINGUIN_SIG_BIT(PINGUIN_SIGFPE);

static uint64_t deliverable(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    uint64_t pending = t->pending | t->proc->pending;
    // A blocked synchronous fault is still delivered (and fatal when it cannot be handled), as on Linux.
    return pending & (~t->sigmask | synchronous);
}

int pinguin_signal_interrupt_check(void) {
    pinguin_ctx *ctx = current_ctx;
    if (!ctx) return 0;
    // Every wait of the layer comes here: the thread touches no guest memory until it holds it again.
    pinguin_family_release(ctx->thread);
    pinguin_proc_park(ctx);
    if (__atomic_load_n(&ctx->thread->proc->exiting, __ATOMIC_ACQUIRE)) return -PINGUIN_EINTR;
    uint64_t pending = deliverable(ctx);
    // Signals whose action is to ignore them do not interrupt.
    for (int sig = 1; pending && sig <= PINGUIN_NSIG; sig++) {
        if (!(pending & PINGUIN_SIG_BIT(sig))) continue;
        uint64_t h = ctx->thread->proc->actions[sig].handler;
        bool ignored = h == 1 || (h == 0 && (sig == PINGUIN_SIGCHLD || sig == PINGUIN_SIGCONT || sig == PINGUIN_SIGURG ||
                                             sig == PINGUIN_SIGWINCH || sig == PINGUIN_SIGSTOP || sig == PINGUIN_SIGTSTP ||
                                             sig == PINGUIN_SIGTTIN || sig == PINGUIN_SIGTTOU));
        if (!ignored || (synchronous & PINGUIN_SIG_BIT(sig))) return -PINGUIN_EINTR;
    }
    return 0;
}

// Linux AArch64 signal frame (arch/arm64/include/uapi/asm/sigcontext.h, ucontext.h).
enum {
    FRAME_INFO = 0, FRAME_UC = 128, UC_FLAGS = 0, UC_LINK = 8, UC_STACK = 16, UC_SIGMASK = 40, UC_MCONTEXT = 176,
    MC_FAULT = 0, MC_REGS = 8, MC_SP = 256, MC_PC = 264, MC_PSTATE = 272, MC_RESERVED = 288,
    FPSIMD_MAGIC = 0x46508001, FPSIMD_SIZE = 528, FRAME_SIZE = FRAME_UC + UC_MCONTEXT + MC_RESERVED + 4096,
};

enum { MAX_FAULT_REPORTS = 20, MAX_ALIGNMENT_REPORTS = 3 };

static void report_ended_in_unaligned_handler(struct pinguin_proc *p, int sig);

static void terminate(pinguin_ctx *ctx, int sig) {
    struct pinguin_proc *p = ctx->thread->proc;
    if (!p->exiting) report_ended_in_unaligned_handler(p, sig);
    bool core = sig == PINGUIN_SIGQUIT || sig == PINGUIN_SIGILL || sig == PINGUIN_SIGTRAP || sig == PINGUIN_SIGABRT ||
                sig == PINGUIN_SIGBUS || sig == PINGUIN_SIGFPE || sig == PINGUIN_SIGSEGV || sig == 31;
    pthread_mutex_lock(&p->lock);
    if (!p->exiting) p->exit_status = sig | (core ? 0x80 : 0);
    __atomic_store_n(&p->exiting, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->lock);
    // The other threads must leave translated code to see it: one spinning without system calls never did, and the
    // process stayed hung after the crash.
    pinguin_request_exits(p);
    ctx->terminate = 1;
}

// What an arm64 instruction that raised an alignment fault does, from its encoding: FEX repairs the atomic ones.
static const char *access_kind(uint32_t w) {
    if ((w & 0x3f200c00u) == 0x19000000u) return (w >> 22 & 3) ? "acquire load (LDAPUR)" : "release store (STLUR)";
    if ((w & 0x3f200c00u) == 0x38200000u) return "atomic read-modify-write (LDADD, SWP, LDAPR...)";
    if ((w & 0x3f000000u) == 0x08000000u) {
        bool o2 = w >> 23 & 1, load = w >> 22 & 1, o1 = w >> 21 & 1;
        if (o2 && o1) return "compare and swap (CAS)";
        if (o2) return load ? "acquire load (LDAR)" : "release store (STLR)";
        if (o1) return "exclusive pair or CASP";
        return load ? "exclusive load (LDXR)" : "exclusive store (STXR)";
    }
    return w ? "another access" : "unreadable";
}

static void describe_code(struct pinguin_proc *p, uint64_t pc, char *out, size_t cap) {
    if (!pinguin_jit_describe(pc, out, cap) && !pinguin_mm_describe_pc(pc, out, cap)) snprintf(out, cap, "%s", p->exe);
}

// An unaligned access whose handler did not repair it, with what happened instead, a few times per process.
static void report_unrepaired(struct pinguin_thread *t, const char *then) {
    struct pinguin_proc *p = t->proc;
    if (__atomic_fetch_add(&p->unrepaired_reports, 1, __ATOMIC_RELAXED) >= 8) return;
    char where[256];
    describe_code(p, t->unaligned.pc, where, sizeof(where));
    pinguin_log(p, "pid %d tid %d: unaligned access not repaired: pc 0x%llx (%s), address 0x%llx, instruction 0x%08x, %s; %s",
                p->pid, t->tid, (unsigned long long)t->unaligned.pc, where, (unsigned long long)t->unaligned.addr,
                t->unaligned.word, access_kind(t->unaligned.word), then);
}

// FEX repairs an unaligned atomic in its handler and resumes next to it. Resuming anywhere else means it passed the
// fault on to the program, whose crash handler then ends it.
static void check_unaligned_return(struct pinguin_thread *t, uint64_t frame, uint64_t resumed) {
    if (t->unaligned.frame != frame) return;
    t->unaligned.frame = 0;
    if (resumed - t->unaligned.pc + 256 <= 512) return;
    char then[320], to[256];
    describe_code(t->proc, resumed, to, sizeof(to));
    snprintf(then, sizeof(then), "the handler resumed at 0x%llx (%s)", (unsigned long long)resumed, to);
    report_unrepaired(t, then);
}

// A process ended by a signal while a thread's handler for an unaligned access had not returned: FEX gave up on the
// access and let the program's default action end it.
static void report_ended_in_unaligned_handler(struct pinguin_proc *p, int sig) {
    struct pinguin_thread *pending[4];
    int n = 0;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t && n < 4; t = t->next)
        if (t->unaligned.frame) pending[n++] = t;
    pthread_mutex_unlock(&p->lock);
    char then[96];
    snprintf(then, sizeof(then), "the process ended by signal %d before its handler returned", sig);
    for (int i = 0; i < n; i++) {
        report_unrepaired(pending[i], then);
        pending[i]->unaligned.frame = 0;
    }
}

static bool default_ignores(int sig) {
    return sig == PINGUIN_SIGCHLD || sig == PINGUIN_SIGCONT || sig == PINGUIN_SIGURG || sig == PINGUIN_SIGWINCH || sig == PINGUIN_SIGSTOP ||
           sig == PINGUIN_SIGTSTP || sig == PINGUIN_SIGTTIN || sig == PINGUIN_SIGTTOU;
}

// Linux points handlers without SA_RESTORER at the vDSO's rt_sigreturn trampoline; there is no vDSO here.
// Guest code is translated, so the trampoline only has to be readable.
static const uint32_t sigreturn_code[2] __attribute__((aligned(16))) = {
    0xd2801168,  // mov x8, #139
    0xd4000001,  // svc #0
};

bool pinguin_signal_owns_pc(uint64_t pc) {
    uint64_t base = (uint64_t)(uintptr_t)sigreturn_code;
    return pc >= base && pc < base + sizeof(sigreturn_code);
}

// False, with nothing written, when the frame does not fit in memory the guest may write: Linux then kills the
// process with SIGSEGV (force_sigsegv). The frame is written with host stores, and guest and host memory share one
// address space: a handler that faulted again and again (Mono's crash handler in Human Fall Flat, hundreds of times)
// walked its frames down past its stack, through a guard page a larger host page left open, into whatever lay below.
static bool push_frame(pinguin_ctx *ctx, int sig, const struct pinguin_linux_sigaction *act) {
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    uint64_t sp = ctx->sp;
    bool on_alt = t->altstack_size && sp > t->altstack_sp && sp <= t->altstack_sp + t->altstack_size;
    if ((act->flags & PINGUIN_SA_ONSTACK) && t->altstack_size && !on_alt) sp = t->altstack_sp + t->altstack_size;
    sp = (sp - FRAME_SIZE - 16) & ~15ull;
    if (!pinguin_mm_writable(p, sp, FRAME_SIZE)) {
        pinguin_log(p, "pid %d tid %d: the frame for signal %d does not fit in writable memory at 0x%llx (stack pointer "
                    "0x%llx%s): killed by SIGSEGV, as on Linux", p->pid, t->tid, sig, (unsigned long long)sp,
                    (unsigned long long)ctx->sp, on_alt ? ", on the alternate stack" : "");
        return false;
    }
    uint8_t *frame = (uint8_t *)(uintptr_t)sp;
    memset(frame, 0, FRAME_SIZE);
    int32_t *info = (int32_t *)(frame + FRAME_INFO);
    info[0] = sig;
    pthread_mutex_lock(&p->lock);
    info[2] = t->fault_pending == sig ? t->fault_code : p->siginfo_code[sig];
    info[4] = t->fault_pending == sig ? 0 : p->siginfo_pid[sig];
    pthread_mutex_unlock(&p->lock);
    info[5] = 1000;
    if (t->fault_pending == sig) *(uint64_t *)(frame + FRAME_INFO + 16) = t->fault_addr;
    uint8_t *uc = frame + FRAME_UC;
    *(uint64_t *)(uc + UC_STACK) = t->altstack_sp;
    *(int32_t *)(uc + UC_STACK + 8) = t->altstack_size ? (on_alt ? 1 : 0) : 2;
    *(uint64_t *)(uc + UC_STACK + 16) = t->altstack_size;
    *(uint64_t *)(uc + UC_SIGMASK) = t->suspend_mask_active ? t->suspend_saved_mask : t->sigmask;
    t->suspend_mask_active = false;
    uint8_t *mc = uc + UC_MCONTEXT;
    *(uint64_t *)(mc + MC_FAULT) = t->fault_pending == sig ? t->fault_addr : 0;
    memcpy(mc + MC_REGS, ctx->x, sizeof(ctx->x));
    *(uint64_t *)(mc + MC_SP) = ctx->sp;
    *(uint64_t *)(mc + MC_PC) = ctx->pc;
    *(uint64_t *)(mc + MC_PSTATE) = ctx->nzcv;
    uint8_t *fp = mc + MC_RESERVED;
    *(uint32_t *)(fp + 0) = FPSIMD_MAGIC;
    *(uint32_t *)(fp + 4) = FPSIMD_SIZE;
    *(uint32_t *)(fp + 8) = ctx->fpsr;
    *(uint32_t *)(fp + 12) = ctx->fpcr;
    memcpy(fp + 16, ctx->v, sizeof(ctx->v));
    t->fault_pending = 0;
    ctx->x[0] = (uint64_t)sig;
    ctx->x[1] = sp + FRAME_INFO;
    ctx->x[2] = sp + FRAME_UC;
    ctx->x[29] = sp + FRAME_SIZE;
    ctx->x[30] = (act->flags & PINGUIN_SA_RESTORER) && act->restorer ? act->restorer : (uint64_t)(uintptr_t)sigreturn_code;
    ctx->sp = sp;
    ctx->pc = act->handler;
    t->sigmask |= act->mask | ((act->flags & PINGUIN_SA_NODEFER) ? 0 : PINGUIN_SIG_BIT(sig));
    t->sigmask &= ~(PINGUIN_SIG_BIT(PINGUIN_SIGKILL) | PINGUIN_SIG_BIT(PINGUIN_SIGSTOP));
    return true;
}

long pinguin_signal_return(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    if (t->fault_at_ns) {
        // A fault's whole cost: the host exception, the handler (FEX's, for a write to code it protects) and this
        // return. A handler that jumped away instead leaves the time to the next return, so longer ones are dropped.
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec - t->fault_at_ns;
        t->fault_at_ns = 0;
        if (ns < 1000000000u) {
            atomic_fetch_add(&pinguin_stats.fault_returns, 1);
            atomic_fetch_add(&pinguin_stats.fault_return_ns, ns);
            atomic_fetch_add(&pinguin_stats.fault_return_futex_ns, t->fault_futex_ns);
            atomic_fetch_add(&pinguin_stats.fault_return_syscall_ns, t->fault_syscall_ns);
            atomic_fetch_add(&pinguin_stats.fault_return_syscalls, t->fault_syscalls);
        }
    }
    uint8_t *frame = (uint8_t *)(uintptr_t)ctx->sp;
    uint8_t *uc = frame + FRAME_UC, *mc = uc + UC_MCONTEXT, *fp = mc + MC_RESERVED;
    if (t->unaligned.frame) check_unaligned_return(t, ctx->sp, *(uint64_t *)(mc + MC_PC));
    t->sigmask = *(uint64_t *)(uc + UC_SIGMASK) & ~(PINGUIN_SIG_BIT(PINGUIN_SIGKILL) | PINGUIN_SIG_BIT(PINGUIN_SIGSTOP));
    memcpy(ctx->x, mc + MC_REGS, sizeof(ctx->x));
    ctx->sp = *(uint64_t *)(mc + MC_SP);
    ctx->pc = *(uint64_t *)(mc + MC_PC);
    ctx->nzcv = *(uint64_t *)(mc + MC_PSTATE) & 0xf0000000u;
    if (*(uint32_t *)fp == FPSIMD_MAGIC) {
        ctx->fpsr = *(uint32_t *)(fp + 8);
        ctx->fpcr = *(uint32_t *)(fp + 12);
        memcpy(ctx->v, fp + 16, sizeof(ctx->v));
    }
    return (long)ctx->x[0];
}

// A guest pointer below 4 GiB that host code was given as it is: where the low 4 GiB are emulated (iOS), the guest's
// memory there lives in the aperture at p->low_base, and the host's own low 4 GiB hold nothing. FEX adds the base in
// its own code and in the thunk arguments it knows to be pointers, but not in a pointer behind a void * or inside an
// array or a structure, which host libraries then read (Rocket League's OpenGL start, through zink: a read of 0x4105d80,
// its binary's data, from Mesa). A load or store of such a library whose base register holds a low address that the
// guest has mapped is done again through the aperture, as FEX does for its own code. Not in FEX itself, which recovers
// from these faults on its own, nor in code no file holds (FEX's translations, whose registers are the guest's).
static bool retry_through_aperture(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    uint64_t base = __atomic_load_n(&p->low_base, __ATOMIC_ACQUIRE), addr = t->fault_addr;
    if (!base || addr < (64u << 10) || addr >> 32 || !pinguin_mm_readable(p, ctx->pc, 4)) return false;
    uint32_t word = *(const uint32_t *)(uintptr_t)ctx->pc;
    // Loads and stores (op0 x1x0), not the PC-relative literal loads, whose bits 5-9 are not a register.
    if ((word & 0x0a000000u) != 0x08000000u || (word & 0x3b000000u) == 0x18000000u) return false;
    unsigned rn = (word >> 5) & 31;
    if (rn == 31) return false;  // sp
    uint64_t value = ctx->x[rn];
    if (value < (64u << 10) || value >> 32 || !pinguin_mm_readable(p, base + addr, 1)) return false;
    char where[256];
    if (!pinguin_mm_describe_pc(ctx->pc, where, sizeof(where))) return false;
    size_t exe = strlen(p->exe);
    if (!strncmp(where, p->exe, exe) && where[exe] == '+') return false;
    ctx->x[rn] = value + base;
    // The first ones, then at powers of two: a pointer the library keeps (a client-side array) faults at every use.
    static atomic_ullong done;
    unsigned long long n = atomic_fetch_add_explicit(&done, 1, memory_order_relaxed) + 1;
    if (n <= 16 || !(n & (n - 1)))
        pinguin_log(p, "pid %d tid %d: %s read or wrote the guest's 0x%llx through x%u (0x%llx): done again in the low "
                       "4 GiB aperture (%llu so far)", p->pid, t->tid, where, (unsigned long long)addr, rn,
                    (unsigned long long)value, n);
    return true;
}

bool pinguin_signal_deliver_pending(pinguin_ctx *ctx) {
    struct pinguin_thread *t = ctx->thread;
    struct pinguin_proc *p = t->proc;
    for (;;) {
        uint64_t pending = deliverable(ctx);
        if (!pending) {
            if (t->suspend_mask_active) { t->sigmask = t->suspend_saved_mask; t->suspend_mask_active = false; }
            return true;
        }
        int sig = __builtin_ctzll(pending) + 1;
        // Synchronous faults first: they describe the current instruction.
        uint64_t faults = pending & synchronous & t->pending;
        if (faults) sig = __builtin_ctzll(faults) + 1;
        if (t->pending & PINGUIN_SIG_BIT(sig)) __atomic_and_fetch(&t->pending, ~PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
        else __atomic_and_fetch(&p->pending, ~PINGUIN_SIG_BIT(sig), __ATOMIC_SEQ_CST);
        if (sig == PINGUIN_SIGSEGV && t->fault_pending == sig && retry_through_aperture(ctx)) {
            t->fault_pending = 0;
            t->fault_at_ns = 0;
            continue;
        }
        pthread_mutex_lock(&p->lock);
        struct pinguin_linux_sigaction act = p->actions[sig];
        if (act.handler > 1 && (act.flags & PINGUIN_SA_RESETHAND)) p->actions[sig].handler = 0;
        pthread_mutex_unlock(&p->lock);
        bool fault = synchronous & PINGUIN_SIG_BIT(sig);
        bool blocked_fault = fault && (t->sigmask & PINGUIN_SIG_BIT(sig));
        bool fatal = act.handler == 0 || blocked_fault || (fault && act.handler == 1);
        // A crash is otherwise only visible as a crash handler's minidump attempt. Programs that recover from
        // faults raise many (one that never recovered wrote 346 MB of reports), so only the first few of those are
        // reported; a fatal one always is.
        // Unaligned accesses, which FEX repairs this way all the time, have a smaller share of their own.
        bool alignment = sig == PINGUIN_SIGBUS && t->fault_code == 1;  // BUS_ADRALN
        if (fault && t->fault_pending == sig) t->faults_delivered++;
        int *reports = alignment ? &p->alignment_reports : &p->fault_reports;
        int limit = alignment ? MAX_ALIGNMENT_REPORTS : MAX_FAULT_REPORTS;
        int report = fault && t->fault_pending == sig && !fatal ? __atomic_fetch_add(reports, 1, __ATOMIC_RELAXED) : 0;
        if (report == limit)
            pinguin_log(p, "pid %d: further handled %s are not reported", p->pid, alignment ? "unaligned accesses" : "faults");
        if (fault && t->fault_pending == sig && report < limit) {
            char where[256] = "";
            describe_code(p, ctx->pc, where, sizeof(where));  // FEX's code memory by allocation and owner
            char around[192];
            pinguin_mm_describe_addr(p, t->fault_addr, around, sizeof(around));
            uint32_t word = pinguin_mm_readable(p, ctx->pc, 4) ? *(const uint32_t *)(uintptr_t)ctx->pc : 0;
            pinguin_log(p, "pid %d tid %d: signal %d at pc 0x%llx (%s), address 0x%llx, code %d, lr 0x%llx, instruction 0x%08x",
                   p->pid, t->tid, sig, (unsigned long long)ctx->pc, where, (unsigned long long)t->fault_addr,
                   t->fault_code, (unsigned long long)ctx->x[30], word);
            pinguin_log(p, "pid %d tid %d: sp 0x%llx, x29 0x%llx; address %s; %zu regions", p->pid, t->tid,
                   (unsigned long long)ctx->sp, (unsigned long long)ctx->x[29], around, p->nmaps);
            char holds[512], watch[96];
            if (sig == PINGUIN_SIGSEGV && t->fault_code == 2 &&
                pinguin_mm_describe_page(p, t->fault_addr, holds, sizeof(holds))) {
                pinguin_watch_describe(t->fault_addr, watch, sizeof(watch));
                pinguin_log(p, "pid %d tid %d: refused in writable memory: host protection %d, %s; its host page holds%s",
                       p->pid, t->tid, pinguin_host_page_protection(pinguin_mm_low_to_host(p, t->fault_addr)), watch,
                       holds);
                pinguin_prot_describe(t->fault_addr, holds, sizeof(holds));
                pinguin_log(p, "pid %d tid %d: access taken away there:%s", p->pid, t->tid, holds);
            }
            if (sig == PINGUIN_SIGSEGV) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                uint64_t ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
                pinguin_log(p, "pid %d tid %d: x0-x4 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx, x8 0x%llx; %llu cache resets, the "
                          "last %llu ms ago", p->pid, t->tid, (unsigned long long)ctx->x[0], (unsigned long long)ctx->x[1],
                       (unsigned long long)ctx->x[2], (unsigned long long)ctx->x[3], (unsigned long long)ctx->x[4],
                       (unsigned long long)ctx->x[8], (unsigned long long)pinguin_stats.resets,
                       (unsigned long long)(pinguin_stats.resets ? ms - pinguin_stats.reset_at_ms : 0));
            }
            // The callers, from the frame records x29 links (each holds the caller's x29 and return address).
            char frames[800];
            size_t n = 0;
            frames[0] = 0;
            uint64_t fp = ctx->x[29];
            for (int i = 0; i < 16 && fp && !(fp & 7) && pinguin_mm_readable(p, fp, 16) && n < sizeof(frames); i++) {
                uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0];
                // Return addresses signed with pointer authentication carry the signature in their top bits.
                uint64_t ret = ((const uint64_t *)(uintptr_t)fp)[1] & 0x0000ffffffffffffull;
                char caller[192];
                if (!pinguin_mm_describe_pc(ret, caller, sizeof(caller)))
                    snprintf(caller, sizeof(caller), "0x%llx", (unsigned long long)ret);
                const char *name = strrchr(caller, '/');
                n += (size_t)snprintf(frames + n, sizeof(frames) - n, " %s", name ? name + 1 : caller);
                if (next <= fp) break;
                fp = next;
            }
            if (n) pinguin_log(p, "pid %d tid %d: called from%s", p->pid, t->tid, frames);
            if (t->fault_host_pc) {
                // An instruction translated into several words leaves some registers holding the translation's own
                // values: the host pc shows which word faulted.
                uint64_t entry = pinguin_cache_block_entry(t->fault_host_pc);
                pinguin_log(p, "pid %d tid %d: host exception code 0x%llx at block entry%+lld", p->pid, t->tid,
                       (unsigned long long)t->fault_host_code, (long long)(t->fault_host_pc - entry));
            }
        }
        if (sig == PINGUIN_SIGKILL || fatal) {
            if (!fault && act.handler == 0 && default_ignores(sig)) continue;
            terminate(ctx, sig);
            return false;
        }
        if (act.handler == 1) continue;
        if (t->syscall_interrupted) {
            t->syscall_interrupted = false;
            if (act.flags & PINGUIN_SA_RESTART || t->restart_always) { ctx->pc -= 4; ctx->x[0] = t->orig_x0; }
        }
        uint64_t at = ctx->pc;
        bool unaligned = alignment && fault && t->fault_pending == sig;
        if (!push_frame(ctx, sig, &act)) {
            terminate(ctx, PINGUIN_SIGSEGV);
            return false;
        }
        if (unaligned) {
            t->unaligned.frame = ctx->sp;
            t->unaligned.pc = at;
            t->unaligned.addr = t->fault_addr;
            t->unaligned.word = pinguin_mm_readable(p, at, 4) ? *(const uint32_t *)(uintptr_t)at : 0;
        }
        return true;
    }
}
