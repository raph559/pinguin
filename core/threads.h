#pragma once
#include "proc.h"

// Adds a thread to p's list; the caller fills its context and starts it.
struct pinguin_thread *pinguin_thread_new(struct pinguin_proc *p, int tid);
int pinguin_thread_start(struct pinguin_thread *t);
// Runs on the thread's host thread after its dispatcher loop returns.
void pinguin_thread_finished(struct pinguin_thread *t);
// Called once the last thread of a process has finished.
extern void (*pinguin_proc_ended)(struct pinguin_proc *p);

// turn: the caller runs a fork reply turn, and the thread belongs to it (procs.c).
long pinguin_clone_thread(pinguin_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                     uint64_t child_tid, bool turn);
