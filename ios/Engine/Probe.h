#pragma once
#include <stddef.h>

// Whether TPIDR_EL0 could hold translator scratch on this host: its value on a fresh thread, and whether a
// value written to it survives several seconds of busy threads, yields and sleeps. Writes one line to out.
void pinguin_probe_tpidr(char *out, size_t cap);

// Whether anything can be mapped below 4 GiB, where fixed-address PC programs load: by Mach allocation and by a
// fixed mmap at a few addresses, with where the first region of the address space starts. Writes one line to out.
void pinguin_probe_low_memory(char *out, size_t cap);
