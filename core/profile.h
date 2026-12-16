#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
// Sampling profiler for guest threads (core/profile.c), driven by pinguin_native_thread_report.
struct pinguin_proc;
struct pinguin_thread;

// Starts the sampling thread, once.
void pinguin_profile_start(void);
// Disabling PC sampling drains the current sweep and discards its history. FEX counter tracing runs independently.
void pinguin_profile_set_pc_sampling(bool enabled);
bool pinguin_profile_pc_sampling(void);
// Logs where thread t of p was found since the last report and starts over; called with p->lock held.
void pinguin_profile_report(struct pinguin_proc *p, struct pinguin_thread *t);
// Logs what p's sampled threads did over the last `waited` nanoseconds, a frame t waited that long for.
void pinguin_profile_stall(struct pinguin_proc *p, struct pinguin_thread *t, uint64_t waited);
// For tests: the x86 address of the instruction at pc in FEX's code run as it is, from the block of FEX's code around
// pc, as for a sample outside the block x28 names; false for a pc in no block (FEX's own code, its dispatcher).
bool pinguin_profile_fex_rip(uint64_t pc, uint64_t *rip);
// For a thread found at pc in FEX's code run as it is, with x28 as it held there (FEX's x86 state): the x86 address of
// the instruction pc's block was running (else the last one FEX stored, which can lag far behind), the bytes there now
// and what the host page holding them is made of. Called with p->lock held.
void pinguin_profile_describe_x86(struct pinguin_proc *p, uint64_t x28, uint64_t pc, char *out, size_t cap);
