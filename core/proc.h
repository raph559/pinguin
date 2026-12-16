#pragma once
#include "dispatch.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

// PINGUIN_MAX_MAPS: Linux's default vm.max_map_count. Chromium's allocator splits its memory into thousands of regions.
// The table is calloc'd, so unused entries cost address space only.
// The address space held after a program image for its break (map_image): pinguin_brk_room() in core/sys_mm.c.
uint64_t pinguin_brk_room(void);
enum { PINGUIN_MAX_FDS = 4096, PINGUIN_MAX_MAPS = 65536, PINGUIN_NSIG = 64, PINGUIN_PATH_MAX = 4096 };
enum { PINGUIN_PROC_RUNNING = 0, PINGUIN_PROC_FROZEN = 1, PINGUIN_PROC_ZOMBIE = 2 };

struct pinguin_snapshot;
struct pinguin_timer;
struct pinguin_family;
struct pinguin_dormant;

// A range of a frozen parent's memory held as two copy-on-write views of one file, the parent's and its fork child's:
// whichever runs has its view at start, the other's waits at its own address (procs.c, PINGUIN_NATIVE_FORK_VIEWS).
struct pinguin_fork_view { uint64_t start, len, parent_at, child_at; };
struct pinguin_fork_views {
    struct pinguin_fork_view *v;
    size_t n, cap;
    int fd;           // the file holding the parent's memory as it was at fork, when open
    bool open;
    bool child_live;  // the child's views are in place
    uint64_t size;    // of the file
    uint64_t copied;  // bytes written into it at fork
};

struct pinguin_fork_image {
    struct pinguin_fork_views views;
    struct pinguin_snapshot *snapshot;           // the parent's writable memory while it is frozen
    size_t nsnapshot, snapshot_cap;
    struct pinguin_untouched *untouched;         // anonymous ranges of which only the pages holding something were saved
    size_t nuntouched, untouched_cap;
    int64_t snapshot_ms;        // how long the last fork took to save this memory
};

struct pinguin_mapping {
    uint64_t start, end;  // guest-visible range, page-rounded to the host page size
    int prot, flags;
    bool code_translated;
    bool inherited;  // a fork child's view of its frozen parent's memory: never unmapped or re-protected by the child
    bool wx;         // has been writable and executable at once: where a program writes the code it runs
    bool pool;       // FEX's code memory from the layer (core/jitpool.c): never unmapped, re-protected or replaced
    uint16_t sysv;   // shmid + 1 for a SysV attachment, zero for ordinary mappings
    uint64_t shm_dev, shm_ino, shm_off;  // non-zero shm_ino for file-backed MAP_SHARED (cross-process futex key)
    bool viewed;     // held as a fork view once (procs.c): a private mapping of a file, whose absent pages are not zero
};

struct pinguin_range { uint64_t start, end; };

struct pinguin_linux_sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct pinguin_file;
struct pinguin_fdtable;

struct pinguin_proc {
    unsigned references;
    int pid, ppid, pgid, sid;
    int nice;                   // POSIX nice value in [-20, 19], accessed atomically
    int root_fd;                // host directory fd of the guest root
    char root_path[PINGUIN_PATH_MAX]; // host path of the guest root, for Unix socket addresses
    char cwd[PINGUIN_PATH_MAX];      // guest path
    char exe[PINGUIN_PATH_MAX];      // guest path of the running image
    uint64_t file_bytes_read;   // what reads from files returned, added to atomically (pinguin_native_session_activity)
    uint32_t umask;
    uint32_t persona;           // personality(2): kept and reported; nothing behaves differently
    struct pinguin_fdtable *fds;
    struct pinguin_mapping *maps;
    size_t nmaps;
    // Host pages that recently had stores done in place beside code FEX protects (pinguin_mm_neighbour_write):
    // the page, the stores since `since` (CLOCK_MONOTONIC ns). Under the lock.
    struct { uint64_t page, stores, since; } in_place_bursts[4];
    pthread_mutex_t lock;
    // Who called munmap ([0]) and mmap ([1]), one call in 16 of each thread, for the 10 s report: each caller by its
    // return address and the two frames above it. Under the lock.
    struct { uint64_t pcs[3]; uint32_t calls; uint64_t bytes; } map_callers[2][8];
    uint64_t brk_start, brk_cur, brk_end;
    // [brk_start, brk_start + pinguin_brk_room()) is held free after the program image (see map_image), and is this
    // process's to release (a fork child only borrows its parent's).
    bool brk_room;
    // 4 GiB-aligned host PROT_NONE aperture backing guest addresses in [0x10000, 4 GiB) on hosts that keep
    // [0, 4 GiB) unmapped (iOS, or Linux with PINGUIN_NATIVE_EMULATE_LOW4G=1). 0 until first needed.
    uint64_t low_base;
    bool low_inherited;  // borrowed from a frozen fork parent: never munmap(low_base, 4 GiB) in the child
    // FEX running a 32-bit x86 program: /proc/<pid>/maps lists only what lies below 4 GiB, as a 32-bit kernel would.
    // FEX's own mappings above it once reached such a program (Tomb Raider read one into a 4 GiB page bitset).
    bool x86_32;
    struct pinguin_linux_sigaction actions[PINGUIN_NSIG + 1];
    uint64_t pending;           // process-directed signals
    int siginfo_code[PINGUIN_NSIG + 1], siginfo_pid[PINGUIN_NSIG + 1];
    int exit_status;            // wait status once the process ended
    int state;
    struct pinguin_proc *parent;
    struct pinguin_thread *threads;  // linked through pinguin_thread.next
    int nthreads;
    int log_fd;
    int fault_reports;          // faults reported in the log so far (signal.c)
    int alignment_reports;      // the same for unaligned accesses
    int unrepaired_reports;     // unaligned accesses the handler did not repair (signal.c)
    int thread_end_reports;     // threads whose end the log named (threads.c): the first 64, then one in 64
    // Sleeps since the last 10 s report (sys_misc.c, pinguin_sleep_report): how many by the time asked (under 1, 5, 20,
    // 50 and 100 ms, and more), relative or to a deadline, on which clock, the time asked and slept in all, and the
    // longest oversleep. Updated without a lock: a count a report reads while it changes is off by one.
    struct {
        uint64_t by_asked[6], relative, absolute, realtime, monotonic, asked_ns, slept_ns, over_ns, longest_over_ns;
        uint64_t clocks_at[3];  // CLOCK_REALTIME, CLOCK_MONOTONIC and gettimeofday at the last report, in ns
    } sleeps;
    unsigned ipc_reports;  // sample at most four thread reports with socket waits
    unsigned x11_connections, ipc_kills;  // bound optional connection and signal diagnostics
    unsigned ipc_shared;  // large low-address shared file placements reported
    int undefined_reports;      // undefined instructions reported (native.c)
    int large_refusals;         // refused large mappings reported (sys_mm.c)
    int exiting;                // set by exit_group: every thread stops at its next exit
    struct pinguin_thread *main_thread;
    pthread_cond_t ended_cv;
    bool ended;
    struct pinguin_proc *children, *next_child;  // children list and sibling link, under the process table lock
    struct pinguin_proc *frozen_parent;          // set while this fork child runs in its parent's memory
    bool released;                          // a frozen parent may resume
    bool fork_turn, allow_turn;              // under lock, a blocked child can let the forking thread run
    bool gave_turn, reported_threaded_turn, reported_busy_turn;
    // The syscall in which the forking thread last gave its turn back, for the deadlock report; -1 before any.
    int turn_yield_nr;
    const struct pinguin_fork_reader *fork_readers;  // owned by the child's blocked syscall
    bool shares_memory;                     // this fork child's writes are meant for its parent (CLONE_VM)
    struct pinguin_opened *opened;               // host pages opened for a fork child, as they were before
    size_t nopened, opened_cap;
    int freezing;                           // its other threads stop at their next safe point (fork, model B)
    struct pinguin_thread *freezer;              // the forking thread, which keeps running
    int parked;                             // threads stopped for freezing
    struct pinguin_fork_image saved;
    bool turn_reply_ready;  // a turn thread made a reply readable for the child: the turn may end
    uint64_t turn_seq;      // counts the turns given back, so a turn thread's note belongs to the turn it saw
    // What the image exchanges of this fork cost: exchanges, bytes compared and moved, time (ns) (procs.c).
    uint64_t swap_count, swap_compared, swap_moved, swap_ns, swap_view_moves, swap_retired;
    bool turn_paused;       // a sibling forked in the turn runs: the turn's threads stay parked meanwhile
    // What the parent waits for while its fork child borrows its memory, noted as each reply turn ends: streams another
    // process can answer, by open file identity, and when a sleep or timed wait of its ends (CLOCK_MONOTONIC). Any wait
    // of the child lends the parent a turn once one is due (procs.c).
    struct {
        int count, rescans;
        struct { int fd; uint64_t serial; } streams[8];
        uint64_t wake_ns;
    } turn_note;
    // Host ranges this process unmapped during a reply turn while its fork child still ran on them (sys_mm.c): they
    // go once the child stops borrowing. Under lock.
    struct pinguin_range *turn_dropped;
    size_t nturn_dropped, turn_dropped_cap;
    // Mappings this process made during a reply turn, marked taken in its child (sys_mm.c): the child never uses them,
    // so the parent may replace or free them. Under lock.
    struct pinguin_range *turn_lent;
    size_t nturn_lent, turn_lent_cap;
    bool runner_owned;  // pinguin_native_run reads the process after it ends and frees it itself
    // Forked and not exec'd since: a renderer or helper of the program that started it, whose share of FEX's code
    // memory gives way to that program's (core/jitpool.c).
    bool forked_no_exec;
    // The processes it shares memory with after fork without exec, and its place among them (core/family.c).
    struct pinguin_family *family;
    int family_slot;
    // The views it kept when its last family ended, with the files behind them, for its next fork (core/family.c).
    struct pinguin_dormant *family_dormant;
    // Its memory, for private futex keys: its pid, or for a child sharing its parent's memory (vfork) the parent's.
    int mm_id;
    struct pinguin_timer *real_timer;  // setitimer(ITIMER_REAL)
    struct pinguin_serial *serial;     // PINGUIN_NATIVE_SERIAL: which of its threads runs translated code (native.c)
};

// Whether the process keeps its instruction cache coherent itself (ic ivau), so its code pages need no watch (native.c).
bool pinguin_proc_trusts_ic(const struct pinguin_proc *p);

struct pinguin_ppoll_trace {
    uint64_t began, total;
    unsigned count;
    struct { int fd; unsigned events; uint64_t serial; } watches[8];
};

struct pinguin_thread {
    pinguin_ctx ctx;
    struct pinguin_proc *proc;
    bool in_fork_turn;      // the forking thread, while it runs a reply turn for its child: owns the handshake
    // Started during its process's reply turn: runs only while a turn lasts and parks between turns (procs.c).
    bool turn_thread;
    uint64_t turn_hold_since;  // the forking thread: since when its waits keep the turn for its turn threads (ns)
    // A turn thread: when it last woke for a turn; when the timed wait it is in ends by itself (0: none); both
    // CLOCK_MONOTONIC ns.
    uint64_t turn_woke_ns, turn_wake_ns;
    // sched_yield: when this thread's current millisecond of yields began (CLOCK_MONOTONIC ns), and how many it has had.
    uint64_t yield_since;
    uint32_t yields;
    uint32_t map_calls_seen[2];  // munmap and mmap calls, to sample one in 16 of each (pinguin_note_map_call)
    int tid;
    uint64_t clear_child_tid;
    uint64_t sigmask;
    uint64_t pending;
    uint64_t altstack_sp, altstack_size;
    struct pinguin_thread *next;
    pthread_t host;
    int exit_code;
    bool reported_poll_peer, reported_parent_stream, reported_turn_server;
    struct pinguin_fork_wait *fork_wait;  // procs.h, set for the length of a blocking wait
    int64_t blocked_since;  // ms, for deadlock detection
    uint64_t orig_x0;       // x0 at syscall entry, to restart an interrupted syscall
    bool syscall_interrupted;
    bool restart_always;    // restart it even under a handler without SA_RESTART
    int fault_pending, fault_code;  // synchronous fault being delivered
    uint64_t fault_addr;
    uint64_t faults_delivered;  // synchronous faults handed to the guest, for thread dumps
    uint64_t fault_at_ns;       // CLOCK_MONOTONIC ns of the last such fault until its handler returns, else 0
    // Of that time, the system calls the handler made: futex waits, and the others with their count.
    uint64_t fault_futex_ns, fault_syscall_ns, fault_syscalls;
    uint64_t fault_host_code, fault_host_pc;
    // An unaligned access whose handler runs on the frame at frame (signal.c): pc, address, instruction.
    struct { uint64_t frame, pc, addr; uint32_t word; } unaligned;
    uint64_t orig_x[3];  // a syscall's first arguments as it entered (PINGUIN_NATIVE_TRACE_ERRORS)  // the host's exception code and faulting host pc, for crash logs
    bool suspend_mask_active;  // rt_sigsuspend: the frame must save the caller's mask, not the suspend mask
    uint64_t suspend_saved_mask;
    bool waiting;           // inside an untimed wait in the layer
    int in_syscall;         // syscall number + 1 while a handler runs, for pinguin_native_dump
    // Its last system calls of 0.1 ms or more, for the stall report: what a thread slow to show a frame waited in.
    struct { uint64_t began_ns, took_ns; uint32_t nr; } recent_calls[128];
    uint32_t recent_calls_at;
    // When the system call it is in began, and the start of the last long wait the thread report named (core/syscall.c).
    uint64_t syscall_began_ns, long_wait_told;
    // When the thread's current run of waits began and when its last wait ended (CLOCK_MONOTONIC ns): one wait going
    // straight into another, as Python waiting for its GIL in 5 ms steps, counts from the first (procs.c).
    uint64_t wait_since_ns, wait_ended_ns;
    struct pinguin_ppoll_trace ppoll_trace;  // host copy while fork switches the guest's pages
    uint64_t born_ns;       // when pinguin_thread_new made it, for the line its end writes
    // A nice value of its own (setpriority on this thread: who 0, or its tid), which its process's does not change, as
    // on Linux, where nice is a thread's; inherited by the threads it starts. has_own_nice false: the process's.
    bool has_own_nice;
    int own_nice;
    // Its system calls since the last thread report, by number: how many, and how long they took (core/syscall.c).
    uint32_t sys_calls[512];
    uint64_t sys_ns[512];
    // Its futex waits another thread woke since the last thread report: how many, how long from the wake until it ran
    // again in all and at most, and how many within 50 us (core/futex.c). A thread another one hands work to and waits
    // on (Feral's OpenGL dispatch thread) costs the waiter that long each time.
    uint32_t woken, woken_fast;
    uint64_t woken_ns, woken_max_ns;
    bool parked;           // stopped while its process forks
    int in_hostcall;       // host calls it is in (core/hostcall.c): it stops for a fork only when they return
    uint64_t robust_head, robust_len;  // set_robust_list, read back by get_robust_list
    char name[16];          // prctl(PR_SET_NAME): Java names its threads ("Server thread")
    uint64_t cpu_ns_seen;   // its host thread's processor time at the last pinguin_native_thread_report
    uint64_t cpu_ns_activity;  // the same at the last pinguin_native_session_activity
    bool profile_hot;       // busy at the last report: the profiler samples where it runs (core/profile.c)
    struct pinguin_profile *profile;
    int resume_slot;        // per-thread JIT trampoline slot in core/jitpool.c (-1 when unassigned)
    int applied_nice;       // last pinguin_proc.nice applied via pinguin_host_set_thread_nice on this host thread
    // The family whose memory this thread holds in place (core/family.c); held while it equals proc->family.
    struct pinguin_family *family_held;
};

static inline struct pinguin_thread *pinguin_current(pinguin_ctx *ctx) { return ctx->thread; }
// The nice value a thread runs at: its own, or its process's.
static inline int pinguin_thread_nice(const struct pinguin_thread *t) {
    return t->has_own_nice ? __atomic_load_n(&t->own_nice, __ATOMIC_RELAXED) : __atomic_load_n(&t->proc->nice, __ATOMIC_RELAXED);
}

int pinguin_next_pid(void);
// Asks every thread of p to leave translated code at its next check (signals, exit_group).
void pinguin_request_exits(struct pinguin_proc *p);
struct pinguin_proc *pinguin_proc_new(int log_fd);
struct pinguin_proc *pinguin_proc_ref(struct pinguin_proc *p);
void pinguin_proc_unref(struct pinguin_proc *p);
static inline void pinguin_proc_drop(struct pinguin_proc **p) { pinguin_proc_unref(*p); }
void pinguin_log(struct pinguin_proc *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
