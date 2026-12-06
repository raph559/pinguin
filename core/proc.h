#pragma once
#include "dispatch.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

// MD_MAX_MAPS: Linux's default vm.max_map_count. Chromium's allocator splits its memory into thousands of regions.
// The table is calloc'd, so unused entries cost address space only.
#define MD_BRK_ROOM (64u << 10)
enum { MD_MAX_FDS = 4096, MD_MAX_MAPS = 65536, MD_NSIG = 64, MD_PATH_MAX = 4096 };
enum { MD_PROC_RUNNING = 0, MD_PROC_FROZEN = 1, MD_PROC_ZOMBIE = 2 };

struct md_snapshot;
struct md_timer;

struct md_mapping {
    uint64_t start, end;  // guest-visible range, page-rounded to the host page size
    int prot, flags;
    bool code_translated;
    bool inherited;  // a fork child's view of its frozen parent's memory: never unmapped or re-protected by the child
    bool wx;         // has been writable and executable at once: where a program writes the code it runs
    bool pool;       // FEX's code memory from the layer (core/jitpool.c): never unmapped, re-protected or replaced
    uint64_t shm_dev, shm_ino, shm_off;  // non-zero shm_ino for file-backed MAP_SHARED (cross-process futex key)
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
    unsigned references;
    int pid, ppid, pgid, sid;
    int nice;                   // POSIX nice value in [-20, 19], accessed atomically
    int root_fd;                // host directory fd of the guest root
    char root_path[MD_PATH_MAX]; // host path of the guest root, for Unix socket addresses
    char cwd[MD_PATH_MAX];      // guest path
    char exe[MD_PATH_MAX];      // guest path of the running image
    uint32_t umask;
    uint32_t persona;           // personality(2): kept and reported; nothing behaves differently
    struct md_fdtable *fds;
    struct md_mapping *maps;
    size_t nmaps;
    pthread_mutex_t lock;
    uint64_t brk_start, brk_cur, brk_end;
    // [brk_start, brk_start + MD_BRK_ROOM) is held free after the program image (see map_image), and is this
    // process's to release (a fork child only borrows its parent's).
    bool brk_room;
    // 4 GiB-aligned host PROT_NONE aperture backing guest addresses in [0x10000, 4 GiB) on hosts that keep
    // [0, 4 GiB) unmapped (iOS, or Linux with MD_NATIVE_EMULATE_LOW4G=1). 0 until first needed.
    uint64_t low_base;
    bool low_inherited;  // borrowed from a frozen fork parent: never munmap(low_base, 4 GiB) in the child
    struct md_linux_sigaction actions[MD_NSIG + 1];
    uint64_t pending;           // process-directed signals
    int siginfo_code[MD_NSIG + 1], siginfo_pid[MD_NSIG + 1];
    int exit_status;            // wait status once the process ended
    int state;
    struct md_proc *parent;
    struct md_thread *threads;  // linked through md_thread.next
    int nthreads;
    int log_fd;
    int fault_reports;          // faults reported in the log so far (signal.c)
    int alignment_reports;      // the same for unaligned accesses
    int undefined_reports;      // undefined instructions reported (native.c)
    int large_refusals;         // refused large mappings reported (sys_mm.c)
    int exiting;                // set by exit_group: every thread stops at its next exit
    struct md_thread *main_thread;
    pthread_cond_t ended_cv;
    bool ended;
    struct md_proc *children, *next_child;  // children list and sibling link, under the process table lock
    struct md_proc *frozen_parent;          // set while this fork child runs in its parent's memory
    bool released;                          // a frozen parent may resume
    bool shares_memory;                     // this fork child's writes are meant for its parent (CLONE_VM)
    struct md_opened *opened;               // host pages opened for a fork child, as they were before
    size_t nopened, opened_cap;
    int freezing;                           // its other threads stop at their next safe point (fork, model B)
    struct md_thread *freezer;              // the forking thread, which keeps running
    int parked;                             // threads stopped for freezing
    struct md_snapshot *snapshot;           // the parent's writable memory while it is frozen
    size_t nsnapshot, snapshot_cap;
    struct md_untouched *untouched;         // anonymous ranges of which only the pages holding something were saved
    size_t nuntouched, untouched_cap;
    int64_t snapshot_ms;        // how long the last fork took to save this memory
    bool runner_owned;  // md_native_run reads the process after it ends and frees it itself
    struct md_timer *real_timer;  // setitimer(ITIMER_REAL)
    struct md_serial *serial;     // MD_NATIVE_SERIAL: which of its threads runs translated code (native.c)
};

// Whether the process keeps its instruction cache coherent itself (ic ivau), so its code pages need no watch (native.c).
bool md_proc_trusts_ic(const struct md_proc *p);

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
    int64_t blocked_since;  // ms, for deadlock detection
    uint64_t orig_x0;       // x0 at syscall entry, to restart an interrupted syscall
    bool syscall_interrupted;
    bool restart_always;    // restart it even under a handler without SA_RESTART
    int fault_pending, fault_code;  // synchronous fault being delivered
    uint64_t fault_addr;
    uint64_t faults_delivered;  // synchronous faults handed to the guest, for thread dumps
    uint64_t fault_host_code, fault_host_pc;
    uint64_t orig_x[3];  // a syscall's first arguments as it entered (MD_NATIVE_TRACE_ERRORS)  // the host's exception code and faulting host pc, for crash logs
    bool suspend_mask_active;  // rt_sigsuspend: the frame must save the caller's mask, not the suspend mask
    uint64_t suspend_saved_mask;
    bool waiting;           // inside an untimed wait in the layer
    int in_syscall;         // syscall number + 1 while a handler runs, for md_native_dump
    bool parked;            // stopped while its process forks
    uint64_t robust_head, robust_len;  // set_robust_list, read back by get_robust_list
    char name[16];          // prctl(PR_SET_NAME): Java names its threads ("Server thread")
    uint64_t cpu_ns_seen;   // its host thread's processor time at the last md_native_thread_report
    bool profile_hot;       // busy at the last report: the profiler samples where it runs (core/profile.c)
    struct md_profile *profile;
    int resume_slot;        // per-thread JIT trampoline slot in core/jitpool.c (-1 when unassigned)
    int applied_nice;       // last md_proc.nice applied via md_host_set_thread_nice on this host thread
};

static inline struct md_thread *md_current(md_ctx *ctx) { return ctx->thread; }

int md_next_pid(void);
// Asks every thread of p to leave translated code at its next check (signals, exit_group).
void md_request_exits(struct md_proc *p);
struct md_proc *md_proc_new(int log_fd);
struct md_proc *md_proc_ref(struct md_proc *p);
void md_proc_unref(struct md_proc *p);
static inline void md_proc_drop(struct md_proc **p) { md_proc_unref(*p); }
void md_log(struct md_proc *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
