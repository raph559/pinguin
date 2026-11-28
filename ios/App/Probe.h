#pragma once
#include <stddef.h>

// Whether TPIDR_EL0 could hold translator scratch on this host: its value on a fresh thread, and whether a
// value written to it survives several seconds of busy threads, yields and sleeps. Writes one line to out.
void pinguin_probe_tpidr(char *out, size_t cap);
