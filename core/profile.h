#pragma once
#include <stdint.h>
// Sampling profiler for guest threads (core/profile.c), driven by md_native_thread_report.
struct md_proc;
struct md_thread;

// Starts the sampling thread, once.
void md_profile_start(void);
// Logs where thread t of p was found since the last report and starts over; called with p->lock held.
void md_profile_report(struct md_proc *p, struct md_thread *t);
// Logs what p's sampled threads did over the last `waited` nanoseconds, a frame t waited that long for.
void md_profile_stall(struct md_proc *p, struct md_thread *t, uint64_t waited);
