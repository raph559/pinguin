#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reads MD_NATIVE_SELFCHECK.
void md_watch_init(void);
// Called by the translator (as md_on_translated_page) for each guest page it translated code from. True when the page
// is left writable and what is translated from it must check its guest code on entry.
bool md_watch_page(uint64_t page);
// Handles a host write fault; true when it was a write to watched guest code and may be retried.
bool md_watch_write_fault(uint64_t addr);
// What is watched of the page holding addr, for crash logs.
void md_watch_describe(uint64_t addr, char *out, size_t cap);
// Keeps the watch consistent after the guest unmaps, replaces or re-protects memory.
void md_watch_range_changed(uint64_t start, uint64_t end, bool removed, int new_prot);
// The same for process p's memory, whichever thread calls it (one ending, whose context is gone).
struct md_proc;
void md_watch_range_changed_in(struct md_proc *p, uint64_t start, uint64_t end, bool removed, int new_prot);
