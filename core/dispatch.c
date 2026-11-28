#include "dispatch.h"
#include "translate.h"
#include <stdbool.h>

struct md_stats md_stats;
int md_x18_raw;
md_fault_fn md_fault_handler;
void (*md_after_exit)(md_ctx *ctx);
bool (*md_code_readable)(uint64_t pc);

void md_run_thread(md_ctx *ctx, md_syscall_fn sys) {
    while (!ctx->terminate) {
        if (md_code_readable && !md_code_readable(ctx->pc)) {
            if (md_fault_handler) md_fault_handler(ctx, MD_EXIT_BAD_PC);
            else ctx->terminate = 1;
            continue;
        }
        void *entry = md_translate(ctx->pc);
        uint32_t reason = md_enter(ctx, entry);
        switch (reason) {
        case MD_EXIT_SYSCALL:
            md_stats.syscall_exits++;
            ctx->x[0] = (uint64_t)sys(ctx);
            break;
        case MD_EXIT_LOOKUP: {
            md_stats.lookup_exits++;
            const uint64_t *rec = (const uint64_t *)(uintptr_t)ctx->exit_rec;
            if (rec[3]) md_chain(ctx->exit_rec, ctx->pc);
            break;
        }
        default:
            if (md_fault_handler) md_fault_handler(ctx, reason);
            else ctx->terminate = 1;
        }
        if (md_after_exit && !ctx->terminate) md_after_exit(ctx);
    }
}
