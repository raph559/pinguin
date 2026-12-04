#include "dispatch.h"
#include "translate.h"
#include "jitpool.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct md_stats md_stats;
extern uint64_t md_lookup_miss_rec[];
extern uint64_t md_lookup_exact_rec[];
int md_x18_raw;
md_fault_fn md_fault_handler;
void (*md_after_exit)(md_ctx *ctx);
bool (*md_code_readable)(uint64_t pc);
void (*md_guest_enter)(md_ctx *ctx);
void (*md_guest_leave)(md_ctx *ctx);

void md_run_thread(md_ctx *ctx, md_syscall_fn sys) {
    static int verify = -1;
    if (verify < 0) verify = getenv("MD_NATIVE_VERIFY") != NULL;
    // Whether the context holds every register as guest code left it: FEX's code run as it is is then entered with
    // all of them (md_native_resume), x16/x17 among them, where FEX keeps x86 registers.
    bool exact = true;
    while (!ctx->terminate) {
        // A request to leave translated code is served here: deliver what it was for before going back in.
        if (__atomic_exchange_n(&ctx->exit_request, 0, __ATOMIC_ACQ_REL) && md_after_exit) {
            uint64_t pc = ctx->pc;
            md_after_exit(ctx);
            if (ctx->pc != pc) exact = true;
            if (ctx->terminate) break;
        }
        if (md_native_is_paused()) {
            md_pause_park(ctx);
            if (ctx->terminate) break;
        }
        // Counted before looking the block up, so that a reset (which waits for this count to reach zero) cannot
        // reuse the cache during the lookup or between it and the entry. Most lookups find their block, without the
        // translator's lock: every thread used to take it here, hundreds of thousands of times a second.
        if (md_guest_enter) md_guest_enter(ctx);
        atomic_fetch_add(&md_in_guest, 1);
        if (atomic_load(&md_barrier)) {
            atomic_fetch_sub(&md_in_guest, 1);
            if (md_guest_leave) md_guest_leave(ctx);
            while (atomic_load(&md_barrier)) {
                struct timespec t = {0, 1000000};
                nanosleep(&t, NULL);
            }
            continue;
        }
        // FEX's code, run as it is (core/jitpool.c).
        bool native = md_jit_native(ctx->pc);
        void *entry = native ? (void *)(uintptr_t)ctx->pc : md_cache_lookup(ctx->pc);
        if (native && md_jit_return_site(ctx->pc)) md_cache_note_native(ctx->pc);
        if (!entry) {
            atomic_fetch_sub(&md_in_guest, 1);
            if (md_guest_leave) md_guest_leave(ctx);
            // Only a pc without a translation needs checking: one that has it was readable when translated, and losing
            // that retires it (core/codewatch.c). The check takes the process's lock, which every thread shares.
            if (md_code_readable && !md_code_readable(ctx->pc)) {
                if (md_fault_handler) md_fault_handler(ctx, MD_EXIT_BAD_PC);
                else ctx->terminate = 1;
                continue;
            }
            md_stats.dispatch_translated++;
            md_translate(ctx->pc);  // under the lock; it resets the cache when full
            continue;               // and the next lookup finds it, unless it was retired meanwhile
        }
        if (verify) md_cache_verify(ctx->pc, (uint64_t)(uintptr_t)entry);
        ctx->cache_gen = md_cache_generation();
        __atomic_store_n(&ctx->running, 1, __ATOMIC_RELEASE);
        uint32_t reason;
        if (native && exact) {
            void *trampoline = md_jit_prepare_resume(ctx);
            md_stats.native_resumes++;
            if (trampoline) md_stats.native_resumes_fast++;
            else md_stats.native_resumes_trap++;
            reason = md_native_resume(ctx, trampoline);
        } else {
            if (native) md_stats.native_calls++;
            reason = md_enter(ctx, entry);
        }
        __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
        // Every exit leaves the context exact (a lookup miss as well: translated code spilled x16/x17 there). Returns
        // into FEX's code run as it is come back through md_lookup's table after the first, without leaving.
        exact = true;
        atomic_fetch_sub(&md_in_guest, 1);
        if (md_guest_leave) md_guest_leave(ctx);
        switch (reason) {
        case MD_EXIT_SYSCALL:
            md_stats.syscall_exits++;
            ctx->x[0] = (uint64_t)sys(ctx);
            break;
        case MD_EXIT_LOOKUP: {
            md_stats.lookup_exits++;
            const uint64_t *rec = (const uint64_t *)(uintptr_t)ctx->exit_rec;
            if (rec == md_lookup_miss_rec || rec == md_lookup_exact_rec) md_stats.exits_indirect++;
            else if (!rec[3]) md_stats.exits_other++;
            else if (ctx->cache_gen == md_cache_generation() && md_chain(ctx->exit_rec, ctx->pc, ctx->cache_gen))
                md_stats.exits_chained++;
            else md_stats.exits_unchained++;
            break;
        }
        case MD_EXIT_NATIVE:
            atomic_fetch_add(&md_stats.native_exits, 1);
            break;
        case MD_EXIT_STALE: {
            uint64_t n = ++md_stats.stale_exits;
            const uint64_t *rec = (const uint64_t *)(uintptr_t)ctx->exit_rec;
            if (n <= 20 || !(n & (n - 1)))
                fprintf(stderr, "MD NATIVE stale exit %llu: guest pc 0x%llx\n", (unsigned long long)n,
                        (unsigned long long)rec[REC_SOURCE / 8]);
            md_cache_retire_stale(rec[REC_SOURCE / 8]);
            break;
        }
        default:
            if (md_fault_handler) md_fault_handler(ctx, reason);
            else ctx->terminate = 1;
        }
        if (md_after_exit && !ctx->terminate) {
            uint64_t pc = ctx->pc;
            md_after_exit(ctx);
            if (ctx->pc != pc) exact = true;
        }
    }
}
