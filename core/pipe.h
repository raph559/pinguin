#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// In-layer pipe. Writers wait once 64 KiB are buffered, except in a process that runs in a frozen parent's
// memory: that parent may be the reader, and cannot read until the child execs or exits.
struct md_pipe;

struct md_pipe *md_pipe_new(void);
ssize_t md_pipe_read(struct md_pipe *p, void *buf, size_t len, bool nonblock);
// bounded: at most 64 KiB buffered, the writer waits. Unbounded for a fork child whose frozen parent reads.
ssize_t md_pipe_write(struct md_pipe *p, const void *buf, size_t len, bool bounded, bool nonblock);
void md_pipe_close_end(struct md_pipe *p, bool write_end);
void md_pipe_add_end(struct md_pipe *p, bool write_end);
// Bitmask of Linux POLLIN (1), POLLOUT (4), POLLHUP (16) for the given end.
int md_pipe_poll(struct md_pipe *p, bool write_end);
size_t md_pipe_available(struct md_pipe *p);
// Largest amount ever buffered in one pipe, for diagnostics.
int64_t md_pipe_peak_bytes(void);

// Polled every 50 ms while a guest thread waits in the layer; a nonzero (negative errno) result aborts the wait.
extern int (*md_wait_interrupted)(void);
