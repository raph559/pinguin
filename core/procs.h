#pragma once
#include "proc.h"

// Process table, fork with a frozen parent, exec, exit and wait (design model B).
void md_procs_register(struct md_proc *p);
struct md_proc *md_procs_find(int pid);  // returns a reference, or NULL
void md_procs_for_each(void (*fn)(struct md_proc *p, void *arg), void *arg);

// A fork child is about to get access to a host page its parent does not have open: keeps what the page holds, which
// the parent gets back when it resumes. `plain`: it is anonymous memory, so a page holding nothing reads as zero.
bool md_fork_keep_page(struct md_proc *parent, uint64_t page, bool plain);
long md_proc_fork(md_ctx *ctx, uint64_t flags, uint64_t child_tid, uint64_t stack, uint64_t tls);
long md_proc_execve(md_ctx *ctx, const char *path, char *const argv[], char *const envp[]);
// Records that the last thread ended: releases a frozen parent, makes the process a zombie, notifies.
void md_proc_on_ended(struct md_proc *p);
long md_proc_wait(md_ctx *ctx, int pid, int *status, int options);

// Polled during untimed waits (md_wait_interrupted): signals, then deadlock detection.
int md_wait_check(void);
// Called after every syscall to leave the waiting state.
void md_wait_done(md_ctx *ctx);
int md_proc_deadlock_check(md_ctx *ctx);
// True while one of p's timers (setitimer, timer_create) is armed to raise a signal.
bool md_timer_armed(struct md_proc *p);
void md_thread_running(int delta);
// Stops the calling guest thread while another thread of its process forks. Called where the thread cannot be
// changing guest memory: before it enters guest code and in every wait slice.
void md_proc_park(md_ctx *ctx);
// Saves and unprotects a page of a forking parent's memory on its first write; false if addr is not such a page.
bool md_snapshot_fault(uint64_t addr);
// True while p or one of its ancestors runs in the memory of a parent frozen by fork.
bool md_proc_borrows_parent(struct md_proc *p);
// Stop and join timer workers before the process is freed. A successful exec keeps ITIMER_REAL.
void md_timers_release(struct md_proc *p, bool exec);
