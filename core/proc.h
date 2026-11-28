#pragma once
#include "dispatch.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

enum { MD_MAX_FDS = 1024, MD_MAX_MAPS = 8192, MD_NSIG = 64, MD_PATH_MAX = 4096 };

struct md_mapping {
    uint64_t start, end;  // guest-visible range, page-rounded to the host page size
    int prot, flags;
    bool code_translated;
};

struct md_linux_sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct md_file;
struct md_fdtable;

struct md_proc {
    int pid, ppid, pgid, sid;
    int root_fd;                // host directory fd of the guest root
    char cwd[MD_PATH_MAX];      // guest path
    char exe[MD_PATH_MAX];      // guest path of the running image
    uint32_t umask;
    struct md_fdtable *fds;
    struct md_mapping *maps;
    size_t nmaps;
    pthread_mutex_t lock;
    uint64_t brk_start, brk_cur, brk_end;
    struct md_linux_sigaction actions[MD_NSIG + 1];
    uint64_t pending;           // process-directed signals
    int exit_status;            // wait status once the process ended
    int state;
    struct md_proc *parent;
    struct md_thread *threads;  // linked through md_thread.next
    int nthreads;
    int log_fd;
    int exiting;                // set by exit_group: every thread stops at its next exit
    struct md_thread *main_thread;
    pthread_cond_t ended_cv;
    bool ended;
};

struct md_thread {
    md_ctx ctx;
    struct md_proc *proc;
    int tid;
    uint64_t clear_child_tid;
    uint64_t sigmask;
    uint64_t pending;
    uint64_t altstack_sp, altstack_size;
    struct md_thread *next;
    pthread_t host;
    int exit_code;
};

static inline struct md_thread *md_current(md_ctx *ctx) { return ctx->thread; }

int md_next_pid(void);
void md_log(struct md_proc *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
