#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reads PINGUIN_NATIVE_SELFCHECK.
void pinguin_watch_init(void);
// Called by the translator (as pinguin_on_translated_page) for each guest page it translated code from. True when the page
// is left writable and what is translated from it must check its guest code on entry.
bool pinguin_watch_page(uint64_t page);
// Handles a host write fault; true when it was a write to watched guest code and may be retried.
bool pinguin_watch_write_fault(uint64_t addr);
// What is watched of the page holding addr, for crash logs.
void pinguin_watch_describe(uint64_t addr, char *out, size_t cap);
// Keeps the watch consistent after the guest unmaps, replaces or re-protects memory.
void pinguin_watch_range_changed(uint64_t start, uint64_t end, bool removed, int new_prot);
// The same for process p's memory, whichever thread calls it (one ending, whose context is gone).
struct pinguin_proc;
void pinguin_watch_range_changed_in(struct pinguin_proc *p, uint64_t start, uint64_t end, bool removed, int new_prot);
// The memory at [start, end) is about to be moved away and another process's put in its place (fork views,
// core/procs.c): what was translated from it is retired, and its watched pages are forgotten and writable again.
// Returns the translations retired.
uint64_t pinguin_watch_forget_range(uint64_t start, uint64_t end);
