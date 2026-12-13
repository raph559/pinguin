#pragma once
#include <stdbool.h>
// Set by the layer: before a pipe read or write touches guest memory after a wait (core/family.c).
extern void (*pinguin_memory_hold)(void);
extern bool (*pinguin_memory_held)(void);
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// In-layer pipe. Writers wait once 64 KiB are buffered, except in a process that runs in a frozen parent's
// memory: that parent may be the reader, and cannot read until the child execs or exits.
struct pinguin_pipe;

struct pinguin_pipe *pinguin_pipe_new(void);
ssize_t pinguin_pipe_read(struct pinguin_pipe *p, void *buf, size_t len, bool nonblock);
// bounded: at most 64 KiB buffered, the writer waits. Unbounded for a fork child whose frozen parent reads.
ssize_t pinguin_pipe_write(struct pinguin_pipe *p, const void *buf, size_t len, bool bounded, bool nonblock);
void pinguin_pipe_close_end(struct pinguin_pipe *p, bool write_end);
void pinguin_pipe_add_end(struct pinguin_pipe *p, bool write_end);
// Bitmask of Linux POLLIN (1), POLLOUT (4), POLLHUP (16) for the given end.
int pinguin_pipe_poll(struct pinguin_pipe *p, bool write_end);
// Monotonic sequence bumped when the opposite end changes the pipe's state (writes/reads/closes), for EPOLLET.
uint64_t pinguin_pipe_seq(struct pinguin_pipe *p, bool write_end);
size_t pinguin_pipe_available(struct pinguin_pipe *p);
// Largest amount ever buffered in one pipe, for diagnostics.
int64_t pinguin_pipe_peak_bytes(void);

// Polled every 50 ms while a guest thread waits in the layer; a nonzero (negative errno) result aborts the wait.
extern int (*pinguin_wait_interrupted)(void);
