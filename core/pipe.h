#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

// In-layer pipe with an unbounded buffer: a writer never waits for a reader, so a parent frozen by fork
// cannot block its child's output.
struct md_pipe;

struct md_pipe *md_pipe_new(void);
ssize_t md_pipe_read(struct md_pipe *p, void *buf, size_t len, bool nonblock);
ssize_t md_pipe_write(struct md_pipe *p, const void *buf, size_t len);
void md_pipe_close_end(struct md_pipe *p, bool write_end);
void md_pipe_add_end(struct md_pipe *p, bool write_end);
// Bitmask of Linux POLLIN (1), POLLOUT (4), POLLHUP (16) for the given end.
int md_pipe_poll(struct md_pipe *p, bool write_end);
size_t md_pipe_available(struct md_pipe *p);

// Polled every 50 ms while a guest thread waits in the layer; a nonzero (negative errno) result aborts the wait.
extern int (*md_wait_interrupted)(void);
