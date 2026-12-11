#include "dispatch.h"
#include "translate.h"
#include "jitpool.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct pinguin_stats pinguin_stats;
extern uint64_t pinguin_lookup_miss_rec[];
extern uint64_t pinguin_lookup_exact_rec[];
int pinguin_x18_raw;
uint32_t pinguin_exit_pending;

static void clear_exit_pending(void) {
    uint32_t v = __atomic_load_n(&pinguin_exit_pending, __ATOMIC_ACQUIRE);
    while (v && !__atomic_compare_exchange_n(&pinguin_exit_pending, &v, v - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    if (v <= 1) pinguin_cache_disarm_kicks();
}
pinguin_fault_fn pinguin_fault_handler;
void (*pinguin_after_exit)(pinguin_ctx *ctx);
bool (*pinguin_code_readable)(uint64_t pc);
void (*pinguin_guest_enter)(pinguin_ctx *ctx);
void (*pinguin_guest_leave)(pinguin_ctx *ctx);

void pinguin_run_thread(pinguin_ctx *ctx, pinguin_syscall_fn sys) {
    static int verify = -1;
    if (verify < 0) verify = getenv("PINGUIN_NATIVE_VERIFY") != NULL;
    // Whether the context holds every register as guest code left it: FEX's code run as it is is then entered with
    // all of them (pinguin_native_resume), x16/x17 among them, where FEX keeps x86 registers.
    bool exact = true;
    while (!ctx->terminate) {
        // A request to leave translated code is served here: deliver what it was for before going back in.
        if (__atomic_exchange_n(&ctx->exit_request, 0, __ATOMIC_ACQ_REL)) {
            clear_exit_pending();
            if (pinguin_after_exit) {
                uint64_t pc = ctx->pc;
                pinguin_after_exit(ctx);
                if (ctx->pc != pc) exact = true;
                if (ctx->terminate) break;
            }
        }
        if (pinguin_native_is_paused()) {
            pinguin_pause_park(ctx);
            if (ctx->terminate) break;
        }
        // Counted before looking the block up, so that a reset (which waits for this count to reach zero) cannot
        // reuse the cache during the lookup or between it and the entry. Most lookups find their block, without the
        // translator's lock: every thread used to take it here, hundreds of thousands of times a second.
        if (pinguin_guest_enter) pinguin_guest_enter(ctx);
        atomic_fetch_add(&pinguin_in_guest, 1);
        if (atomic_load(&pinguin_barrier)) {
            atomic_fetch_sub(&pinguin_in_guest, 1);
            if (pinguin_guest_leave) pinguin_guest_leave(ctx);
            while (atomic_load(&pinguin_barrier)) {
                struct timespec t = {0, 1000000};
                nanosleep(&t, NULL);
            }
            continue;
        }
        // FEX's code, run as it is (core/jitpool.c).
        bool native = pinguin_jit_native(ctx->pc);
        void *entry = native ? (void *)(uintptr_t)ctx->pc : pinguin_cache_lookup(ctx->pc);
        if (native && pinguin_jit_return_site(ctx->pc)) pinguin_cache_note_native(ctx->pc);
        if (!entry) {
            atomic_fetch_sub(&pinguin_in_guest, 1);
            if (pinguin_guest_leave) pinguin_guest_leave(ctx);
            // Only a pc without a translation needs checking: one that has it was readable when translated, and losing
            // that retires it (core/codewatch.c). The check takes the process's lock, which every thread shares.
            if (pinguin_code_readable && !pinguin_code_readable(ctx->pc)) {
                if (pinguin_fault_handler) pinguin_fault_handler(ctx, PINGUIN_EXIT_BAD_PC);
                else ctx->terminate = 1;
                continue;
            }
            pinguin_stats.dispatch_translated++;
            pinguin_translate(ctx->pc);  // under the lock; it resets the cache when full
            continue;               // and the next lookup finds it, unless it was retired meanwhile
        }
        if (verify) pinguin_cache_verify(ctx->pc, (uint64_t)(uintptr_t)entry);
        ctx->cache_gen = pinguin_cache_generation();
        __atomic_store_n(&ctx->running, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(__atomic_load_n(&ctx->exit_request, __ATOMIC_SEQ_CST), 0)) {
            __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
            atomic_fetch_sub(&pinguin_in_guest, 1);
            if (pinguin_guest_leave) pinguin_guest_leave(ctx);
            continue;
        }
        uint32_t reason;
        if (native && exact) {
            void *trampoline = pinguin_jit_prepare_resume(ctx);
            pinguin_stats.native_resumes++;
            if (trampoline) pinguin_stats.native_resumes_fast++;
            else pinguin_stats.native_resumes_trap++;
            reason = pinguin_native_resume(ctx, trampoline);
        } else {
            if (native) pinguin_stats.native_calls++;
            reason = pinguin_enter(ctx, entry);
        }
        __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
        // Every exit leaves the context exact (a lookup miss as well: translated code spilled x16/x17 there). Returns
        // into FEX's code run as it is come back through pinguin_lookup's table after the first, without leaving.
        exact = true;
        atomic_fetch_sub(&pinguin_in_guest, 1);
        if (pinguin_guest_leave) pinguin_guest_leave(ctx);
        switch (reason) {
        case PINGUIN_EXIT_SYSCALL:
            pinguin_stats.syscall_exits++;
            ctx->x[0] = (uint64_t)sys(ctx);
            break;
        case PINGUIN_EXIT_LOOKUP: {
            pinguin_stats.lookup_exits++;
            const uint64_t *rec = (const uint64_t *)(uintptr_t)ctx->exit_rec;
            if (rec == pinguin_lookup_miss_rec || rec == pinguin_lookup_exact_rec) pinguin_stats.exits_indirect++;
            else if (!rec[3]) pinguin_stats.exits_other++;
            else if (ctx->cache_gen == pinguin_cache_generation() && pinguin_chain(ctx->exit_rec, ctx->pc, ctx->cache_gen))
                pinguin_stats.exits_chained++;
            else pinguin_stats.exits_unchained++;
            break;
        }
        case PINGUIN_EXIT_NATIVE:
            atomic_fetch_add(&pinguin_stats.native_exits, 1);
            break;
        case PINGUIN_EXIT_STALE: {
            uint64_t n = ++pinguin_stats.stale_exits;
            const uint64_t *rec = (const uint64_t *)(uintptr_t)ctx->exit_rec;
            if (n <= 20 || !(n & (n - 1)))
                fprintf(stderr, "PINGUIN stale exit %llu: guest pc 0x%llx\n", (unsigned long long)n,
                        (unsigned long long)rec[REC_SOURCE / 8]);
            pinguin_cache_retire_stale(rec[REC_SOURCE / 8]);
            break;
        }
        default:
            if (pinguin_fault_handler) pinguin_fault_handler(ctx, reason);
            else ctx->terminate = 1;
        }
        if (pinguin_after_exit && !ctx->terminate) {
            uint64_t pc = ctx->pc;
            pinguin_after_exit(ctx);
            if (ctx->pc != pc) exact = true;
        }
    }
    if (__atomic_exchange_n(&ctx->exit_request, 0, __ATOMIC_ACQ_REL)) clear_exit_pending();
}
