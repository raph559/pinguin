#pragma once
#include "ctx_layout.h"
#include <stddef.h>
#include <stdint.h>

struct pinguin_thread;

typedef struct pinguin_ctx {
    uint64_t x[31];  // x[18] holds guest x18 unless the raw x18 mode is on
    uint64_t sp, pc, nzcv, tpidr;
    uint64_t entry;
    __uint128_t v[32];
    uint32_t fpcr, fpsr;
    uint32_t exit_reason;
    uint32_t terminate;
    uint64_t exit_rec;
    uint64_t host_sp, host_tpidr;
    uint64_t tmp_s, tmp_c;
    struct pinguin_thread *thread;
    uint32_t exit_request;  // nonzero: leave translated code at the next backward branch or indirect jump
    uint32_t running;       // nonzero while the thread runs guest code (inside pinguin_enter or pinguin_native_resume)
    uint64_t cache_gen;     // cache generation when this thread last entered translated code
} __attribute__((aligned(16))) pinguin_ctx;

_Static_assert(offsetof(pinguin_ctx, x[16]) == CTX_X16, "ctx x16");
_Static_assert(offsetof(pinguin_ctx, sp) == CTX_SP, "ctx sp");
_Static_assert(offsetof(pinguin_ctx, pc) == CTX_PC, "ctx pc");
_Static_assert(offsetof(pinguin_ctx, nzcv) == CTX_NZCV, "ctx nzcv");
_Static_assert(offsetof(pinguin_ctx, tpidr) == CTX_TPIDR, "ctx tpidr");
_Static_assert(offsetof(pinguin_ctx, entry) == CTX_ENTRY, "ctx entry");
_Static_assert(offsetof(pinguin_ctx, v) == CTX_V, "ctx v");
_Static_assert(offsetof(pinguin_ctx, fpcr) == CTX_FPCR, "ctx fpcr");
_Static_assert(offsetof(pinguin_ctx, exit_reason) == CTX_EXIT_REASON, "ctx exit_reason");
_Static_assert(offsetof(pinguin_ctx, terminate) == CTX_TERMINATE, "ctx terminate");
_Static_assert(offsetof(pinguin_ctx, exit_rec) == CTX_EXIT_REC, "ctx exit_rec");
_Static_assert(offsetof(pinguin_ctx, host_sp) == CTX_HOST_SP, "ctx host_sp");
_Static_assert(offsetof(pinguin_ctx, host_tpidr) == CTX_HOST_TPIDR, "ctx host_tpidr");
_Static_assert(offsetof(pinguin_ctx, tmp_s) == CTX_TMP_S, "ctx tmp_s");
_Static_assert(offsetof(pinguin_ctx, tmp_c) == CTX_TMP_C, "ctx tmp_c");
_Static_assert(offsetof(pinguin_ctx, thread) == CTX_THREAD, "ctx thread");
_Static_assert(offsetof(pinguin_ctx, exit_request) == CTX_EXIT_REQUEST, "ctx exit_request");
_Static_assert(offsetof(pinguin_ctx, running) == CTX_RUNNING, "ctx running");
_Static_assert(offsetof(pinguin_ctx, cache_gen) == CTX_CACHE_GEN, "ctx cache_gen");
_Static_assert(sizeof(pinguin_ctx) == CTX_SIZE, "ctx size");

typedef long (*pinguin_syscall_fn)(pinguin_ctx *);

// Runs guest code from ctx->pc until a syscall handler sets ctx->terminate.
void pinguin_run_thread(pinguin_ctx *ctx, pinguin_syscall_fn sys);

// Called for exits other than syscalls and lookups; returns false to stop the thread.
typedef void (*pinguin_fault_fn)(pinguin_ctx *ctx, uint32_t reason);
extern pinguin_fault_fn pinguin_fault_handler;
// Called after every exit back to the dispatcher, for signal delivery.
extern void (*pinguin_after_exit)(pinguin_ctx *ctx);
// Checked before entering code at a pc the cache has not seen: a false result raises PINGUIN_EXIT_BAD_PC.
extern _Bool (*pinguin_code_readable)(uint64_t pc);
// Set only in the serial mode (PINGUIN_NATIVE_SERIAL): called before a thread counts itself into translated code and
// after it has counted itself out, so that one thread of a process at a time runs it.
extern void (*pinguin_guest_enter)(pinguin_ctx *ctx);
extern void (*pinguin_guest_leave)(pinguin_ctx *ctx);

uint32_t pinguin_enter(pinguin_ctx *ctx, void *rx_entry);
// Runs FEX's own code at ctx->pc as it is (core/jitpool.c) with every register the context holds: x16 and x17
// included, which pinguin_enter uses to reach the entry. When trampoline_rx is non-NULL, it jumps through a per-thread
// 3-instruction stub in the JIT pool (no fault); otherwise pinguin_native_resume_trap faults on purpose as a fallback.
uint32_t pinguin_native_resume(pinguin_ctx *ctx, void *trampoline_rx);
void pinguin_native_resume_trap(void);

// Optional host hook (vk/host_vk.c) called by pinguin_native_set_paused to pause/resume GPU work alongside guest CPU.
extern void (*pinguin_on_pause)(int paused);
int pinguin_native_is_paused(void);
void pinguin_pause_park(pinguin_ctx *ctx);
void pinguin_pause_wake(void);

// resets_space and resets_map split resets by cause (translation cache full, block map full); the invalidation
// counts are pages whose translations a guest write or unmap discarded, and the blocks discarded with them.
struct pinguin_stats {
    uint64_t lookup_exits, syscall_exits, blocks_translated, chains, resets;
    uint64_t resets_space, resets_map, pages_invalidated, blocks_invalidated, pages_checked, stale_exits, checked_blocks;
    _Atomic uint64_t translate_ns;  // time threads spent in pinguin_translate, waiting for its lock included
    uint64_t far_chains;            // chains to blocks beyond a direct branch's reach (counted in chains too)
    uint64_t cache_init_ms;         // reserving the translation cache (on iOS, the debugger prepares its pages)
    // Within translate_ns and chaining: waiting for the translator's lock, translating under it, and of that,
    // write-protecting the source pages.
    _Atomic uint64_t lock_wait_ns, emit_ns, watch_ns;
    uint64_t reset_at_ms;  // CLOCK_MONOTONIC of the last translation cache reset, for fault reports
    uint64_t reset_wait_us;  // how long the last reset waited for every thread to leave translated code, and took
    // Writes into pages holding translated code: how many, and the time inside their handling (not the fault itself).
    _Atomic uint64_t write_faults, write_fault_ns;
    uint64_t remade;  // blocks translated again from the same instructions as before
    uint64_t x18_insns;  // guest instructions that use x18, each emulated with borrowed registers (x18_begin)
    // Blocks given a check entry that borrows a register dead on entry (emit_fast_check), and guest addresses made with
    // adrp from the translation (near) or with a mov sequence (far).
    uint64_t fast_checks, near_addresses, far_addresses;
    // Cache lines a program that keeps its own instruction cache coherent said it wrote (ic ivau), and the
    // translations that retired.
    _Atomic uint64_t ic_lines, ic_blocks;
    // Write faults FEX gets in memory it write-protected to see code change: on the page it protected, and on a
    // neighbour that shares the host page with it (reported to FEX as a write to its page, 4 KiB in 16).
    _Atomic uint64_t smc_faults, smc_neighbour_faults;
    _Atomic uint64_t smc_in_place;  // of the neighbours, stores done in place instead (pinguin_store_in_place)
    // Host exceptions the layer handled (Darwin's exception thread), and its time handling them, the reply included.
    _Atomic uint64_t exceptions, exception_ns;
    // Faults handed to the guest whose handler returned (rt_sigreturn), and the time from each fault to that return.
    _Atomic uint64_t fault_returns, fault_return_ns;
    // Of that time, the handlers' system calls: futex waits (FEX's code invalidation lock), and the others.
    _Atomic uint64_t fault_return_futex_ns, fault_return_syscall_ns, fault_return_syscalls;
    // Lookup exits by kind: an indirect branch the fast table missed; a direct branch's exit, chained then or not; any
    // other (a retired block's own exit). And of the dispatcher's lookups, those that had to translate.
    uint64_t exits_indirect, exits_chained, exits_unchained, exits_other, dispatch_translated;
    uint64_t forwards;  // retired blocks made to jump to their pc's new translation
    // FEX's code run as it is (core/jitpool.c): entries at a call or return (registers from pinguin_enter), entries with
    // every register (pinguin_native_resume, split into fast trampoline vs trap fallback), exits it was made to take (a
    // request to leave, or a jump out of FEX's code that no bridge took), and faults in it.
    uint64_t native_calls, native_resumes, native_resumes_fast, native_resumes_trap;
    _Atomic uint64_t native_exits, native_kicks, native_faults;
    // Guest memory: bytes mremap moved and, of them, the bytes it copied (pages never written are not); bytes madvise
    // gave back (MADV_DONTNEED, MADV_FREE).
    _Atomic uint64_t mremap_bytes, mremap_copied, madvise_freed;
    // Anonymous memory the guest mapped (and of it, at a fixed address) and unmapped; what MADV_DONTNEED/MADV_FREE asked
    // to give back; zeros the layer wrote for the guest into host pages shared by several ranges.
    _Atomic uint64_t mmap_anon, mmap_anon_fixed, munmap_bytes, madvise_asked, zeros_written;
};
extern struct pinguin_stats pinguin_stats;
extern int pinguin_x18_raw;
// Number of threads with ctx->exit_request nonzero; checked in a single load by fast return lookup.
extern uint32_t pinguin_exit_pending;

static inline void pinguin_request_thread_exit(pinguin_ctx *ctx) {
    if (!__atomic_exchange_n(&ctx->exit_request, 1, __ATOMIC_ACQ_REL))
        __atomic_fetch_add(&pinguin_exit_pending, 1, __ATOMIC_RELEASE);
}
