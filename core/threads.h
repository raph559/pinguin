#pragma once
#include "proc.h"

// Adds a thread to p's list; the caller fills its context and starts it.
struct md_thread *md_thread_new(struct md_proc *p, int tid);
int md_thread_start(struct md_thread *t);
// Runs on the thread's host thread after its dispatcher loop returns.
void md_thread_finished(struct md_thread *t);
// Called once the last thread of a process has finished.
extern void (*md_proc_ended)(struct md_proc *p);

long md_clone_thread(md_ctx *ctx, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t tls,
                     uint64_t child_tid);
