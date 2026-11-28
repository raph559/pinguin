#define _GNU_SOURCE
#include "mdnative.h"
#include "codewatch.h"
#include "dispatch.h"
#include "loader.h"
#include "fdtable.h"
#include "host.h"
#include "linux_abi.h"
#include "pipe.h"
#include "proc.h"
#include "md_signal.h"
#include "syscall.h"
#include "threads.h"
#include "translate.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int next_pid = 100;

int md_next_pid(void) { return atomic_fetch_add(&next_pid, 1); }

static void fault(md_ctx *ctx, uint32_t reason) {
    struct md_proc *p = ctx->thread->proc;
    if (reason == MD_EXIT_SYSREG) {
        uint32_t w = *(const uint32_t *)(uintptr_t)ctx->pc;
        unsigned rt = w & 31;
        if (rt != 31) ctx->x[rt] = md_host_idreg((w >> 5) & 0xffff);
        ctx->pc += 4;
        return;
    }
    md_log(p, "pid %d: undefined instruction 0x%08x at 0x%llx", p->pid, *(const uint32_t *)(uintptr_t)ctx->pc,
           (unsigned long long)ctx->pc);
    uint32_t w = *(const uint32_t *)(uintptr_t)ctx->pc;
    int sig = (w & 0xffe0001f) == 0xd4200000 ? MD_SIGTRAP : MD_SIGILL;
    md_signal_raise_thread(ctx, sig);
    md_signal_deliver_pending(ctx);
}

static void after_exit(md_ctx *ctx) {
    struct md_proc *p = ctx->thread->proc;
    if (__atomic_load_n(&p->exiting, __ATOMIC_ACQUIRE)) { ctx->terminate = 1; return; }
    if (ctx->thread->pending || p->pending) md_signal_deliver_pending(ctx);
}

extern void (*md_on_process_exit)(md_ctx *ctx, int wait_status);
extern void (*md_on_thread_exit)(md_ctx *ctx, int code);

static void process_exit(md_ctx *ctx, int wait_status) {
    struct md_proc *p = ctx->thread->proc;
    pthread_mutex_lock(&p->lock);
    if (!p->exiting) p->exit_status = wait_status;
    __atomic_store_n(&p->exiting, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->lock);
    ctx->terminate = 1;
}

static void thread_exit(md_ctx *ctx, int code) {
    ctx->thread->exit_code = code;
    ctx->terminate = 1;
}

static void proc_ended(struct md_proc *p) {
    pthread_mutex_lock(&p->lock);
    p->ended = true;
    pthread_cond_broadcast(&p->ended_cv);
    pthread_mutex_unlock(&p->lock);
}

struct md_proc *md_proc_new(int log_fd) {
    struct md_proc *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->maps = calloc(MD_MAX_MAPS, sizeof(*p->maps));
    p->fds = md_fdtable_new();
    if (!p->maps || !p->fds) { free(p->maps); free(p); return NULL; }
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&p->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    pthread_cond_init(&p->ended_cv, NULL);
    p->pid = p->pgid = p->sid = md_next_pid();
    p->umask = 022;
    p->log_fd = log_fd;
    strcpy(p->cwd, "/");
    return p;
}

int md_native_run(const md_native_config *cfg) {
    static bool initialized;
    if (!initialized) {
        md_sys_init_all();
        int r = md_cache_init(cfg->jit_bytes ? cfg->jit_bytes : (size_t)256 << 20);
        if (r) return 127 << 8;
        md_fault_handler = fault;
        md_wait_interrupted = md_signal_interrupt_check;
        md_after_exit = after_exit;
        md_on_translated_page = md_watch_page;
        md_on_process_exit = process_exit;
        md_on_thread_exit = thread_exit;
        md_proc_ended = proc_ended;
        md_host_install_fault_handler();
        initialized = true;
    }
    struct md_proc *p = md_proc_new(cfg->log_fd);
    if (!p) return 127 << 8;
    p->ppid = 1;
    p->root_fd = open(cfg->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (p->root_fd < 0) { md_log(p, "cannot open guest root %s", cfg->root); return 127 << 8; }
    if (cfg->cwd) snprintf(p->cwd, sizeof(p->cwd), "%s", cfg->cwd);
    for (int i = 0; i < 3; i++) {
        int fd = dup(cfg->stdio[i]);
        if (fd < 0) continue;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        struct md_file *f = md_file_host(fd, i == 0 ? 0 : 1, NULL);
        if (f) md_fd_install_at(p, f, i, false);
    }
    struct md_thread *t = md_thread_new(p, p->pid);
    if (!t) return 127 << 8;
    p->main_thread = t;
    uint64_t entry = 0, sp = 0;
    int r = md_elf_load(p, cfg->argv[0], cfg->argv, cfg->envp, &entry, &sp);
    if (r) {
        md_log(p, "cannot run %s: error %d", cfg->argv[0], -r);
        return (r == -MD_ENOENT ? 127 : 126) << 8;
    }
    t->ctx.pc = entry;
    t->ctx.sp = sp;
    md_signal_init_thread(&t->ctx);
    md_host_thread_init();
    md_run_thread(&t->ctx, md_syscall);
    md_thread_finished(t);
    pthread_mutex_lock(&p->lock);
    while (!p->ended) pthread_cond_wait(&p->ended_cv, &p->lock);
    pthread_mutex_unlock(&p->lock);
    return p->exit_status;
}

bool md_fault_from_host(uint64_t addr) {
    return md_watch_write_fault(addr);
}
