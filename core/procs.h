#pragma once
#include "proc.h"

// Process table, fork with a frozen parent, exec, exit and wait (design model B).
void pinguin_procs_register(struct pinguin_proc *p);
struct pinguin_proc *pinguin_procs_find(int pid);  // returns a reference, or NULL
void pinguin_procs_for_each(void (*fn)(struct pinguin_proc *p, void *arg), void *arg);

// A fork child is about to get access to a host page its parent does not have open: keeps what the page holds, which
// the parent gets back when it resumes. `plain`: it is anonymous memory, so a page holding nothing reads as zero.
bool pinguin_fork_keep_page(struct pinguin_proc *parent, uint64_t page, bool plain);
long pinguin_proc_fork(pinguin_ctx *ctx, uint64_t flags, uint64_t child_tid, uint64_t stack, uint64_t tls);
// Only one side runs with its private memory installed. Collect poll interests before switching away from the
// child's copy of the poll array. No file or process lock may be held across the switch.
// One blocking wait of a fork child (a poll, select, epoll or read), on its host stack for the wait's length. While
// the child has the turn back, the parent may still wait for a server another process can answer: the streams it
// waits on are noted here, so the child can lend it another turn once one is readable.
struct pinguin_fork_wait {
    struct pinguin_thread *thread;
    struct pinguin_file *reader;  // a direct read's file; a poll rescans its own set instead
    struct pinguin_fork_wait *outer;
    int count, rescans;
    struct { int fd; uint64_t serial; } streams[4];  // the parent's, by open file identity
    uint64_t wake_ns;  // when the parent's sleep ends (CLOCK_MONOTONIC), 0 if it does not sleep
    // A poll's interests, as pinguin_poll_check reads them: a turn thread parked in its wait is answered through these.
    struct pinguin_fork_reader *(*readers)(struct pinguin_proc *, void *, bool parent_only);
    void *readers_arg;
};
void pinguin_fork_wait_begin(struct pinguin_fork_wait *w, pinguin_ctx *ctx, struct pinguin_file *reader);
void pinguin_fork_wait_end(struct pinguin_fork_wait *w);
#define PINGUIN_FORK_WAIT(name, ctx, reader)                                       \
    struct pinguin_fork_wait name __attribute__((cleanup(pinguin_fork_wait_end))); \
    pinguin_fork_wait_begin(&name, ctx, reader)
struct pinguin_fork_reader {
    struct pinguin_file *file;
    struct pinguin_fork_reader *next;
    struct pinguin_thread *waiter;  // direct blocking read, never a timed poll
    struct pinguin_fork_wait *wait;  // the child's wait, for the parent's server streams
    int fd;
};
// The one fork child that borrows p's memory, when p's thread running its reply turn may change p's mappings while
// keeping them apart from what the child uses (sys_mm.c); NULL otherwise.
struct pinguin_proc *pinguin_fork_turn_child(struct pinguin_proc *p);
// The lowest start of what p's fork snapshot keeps in [start, end) for the exchanges and the final restore; 0 if none.
uint64_t pinguin_fork_saved_from(struct pinguin_proc *p, uint64_t start, uint64_t end);
// Ends the caller's reply turn for good, before a change to memory its child still uses. A thread started in the turn
// leaves it instead and waits until the child no longer borrows the memory.
void pinguin_fork_turn_end(pinguin_ctx *ctx, const char *what);
// Whether t runs on memory its fork child borrows: the forking thread in a turn, or a thread started in one.
bool pinguin_fork_on_turn(const struct pinguin_thread *t);
// Marks t, about to start, as a thread of the caller's turn.
void pinguin_fork_turn_thread_begins(pinguin_ctx *ctx, struct pinguin_thread *t);
// Whether the forking thread, blocked, may give the turn back: no thread it started in the turn can still run.
bool pinguin_fork_turn_may_yield(pinguin_ctx *ctx);
// A turn thread's call returned: notes a reply that became readable for the child.
void pinguin_fork_turn_note_reply(pinguin_ctx *ctx);
// Gives the turn back for a sleep: the child lends it again once the sleep is over.
void pinguin_fork_yield_until(pinguin_ctx *ctx, uint64_t wake_ns);
bool pinguin_fork_has_writer(struct pinguin_proc *p, const struct pinguin_file *reader);
bool pinguin_fork_can_relay(struct pinguin_proc *child, const struct pinguin_file *reader);
bool pinguin_fork_wait_interrupted(struct pinguin_thread *waiter);
bool pinguin_fork_read(pinguin_ctx *ctx, struct pinguin_file *reader);
void pinguin_fork_watch(struct pinguin_proc *p, int fd, bool parent_only, struct pinguin_fork_reader **list);
typedef struct pinguin_fork_reader *(*pinguin_poll_readers)(struct pinguin_proc *, void *, bool parent_only);
// Positive to rescan after an exchange, zero to sleep, negative for a syscall error.
int pinguin_poll_check(pinguin_ctx *ctx, bool timed, bool guest_only, bool *tried, pinguin_poll_readers readers, void *arg);
// The parent's blocking read on f is about to give the turn back. False when f is readable already: read it instead.
bool pinguin_fork_yield_read(pinguin_ctx *ctx, struct pinguin_file *f);
// A child blocked in a read: lend the parent a turn when its server has answered. True after a turn.
bool pinguin_fork_lend_turn(pinguin_ctx *ctx);
void pinguin_fork_reply(pinguin_ctx *ctx);
void pinguin_fork_return(pinguin_ctx *ctx, bool final);
long pinguin_proc_execve(pinguin_ctx *ctx, const char *path, char *const argv[], char *const envp[]);
// Records that the last thread ended: releases a frozen parent, makes the process a zombie, notifies.
void pinguin_proc_on_ended(struct pinguin_proc *p);
long pinguin_proc_wait(pinguin_ctx *ctx, int pid, int *status, int options);

// Polled during untimed waits (pinguin_wait_interrupted): signals, then deadlock detection.
int pinguin_wait_check(void);
// Called after every syscall to leave the waiting state.
void pinguin_wait_done(pinguin_ctx *ctx);
// True while one of p's timers (setitimer, timer_create) is armed to raise a signal.
bool pinguin_timer_armed(struct pinguin_proc *p);
void pinguin_thread_running(int delta);
// Stops the calling guest thread while another thread of its process forks. Called where the thread cannot be
// changing guest memory: before it enters guest code and in every wait slice.
void pinguin_proc_park(pinguin_ctx *ctx);
// How much of [since, until] (CLOCK_MONOTONIC ns) the app had the guest paused (pinguin_native_set_paused).
uint64_t pinguin_paused_ns(uint64_t since, uint64_t until);
// Saves and unprotects a page of a forking parent's memory on its first write; false if addr is not such a page.
bool pinguin_snapshot_fault(uint64_t addr);
// True while p or one of its ancestors runs in the memory of a parent frozen by fork.
bool pinguin_proc_borrows_parent(struct pinguin_proc *p);
struct pinguin_pipe;
// True when a single-threaded fork child blocks reading an empty pipe whose every writer is frozen.
bool pinguin_proc_pipe_writers_frozen(struct pinguin_proc *p, struct pinguin_pipe *pipe);
// Stop and join timer workers before the process is freed. A successful exec keeps ITIMER_REAL.
void pinguin_timers_release(struct pinguin_proc *p, bool exec);
