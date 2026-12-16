#pragma once
#include "fdtable.h"

// Host option, fixed at engine initialization. No descriptor or message is retained.
extern bool pinguin_ipc_trace;
bool pinguin_ipc_wait(struct pinguin_thread *t);
void pinguin_ipc_io(pinguin_ctx *ctx, struct pinguin_file *f, bool send, long n, const void *buf);
void pinguin_ipc_close(struct pinguin_file *f);
// What a read gave of a guest's X connection (n > 0 bytes at buf): the server reading requests, or the client reading
// answers, whose RandR modes it changes in place (x11_modes.c). Always on; nothing for other sockets.
void pinguin_x11_read(pinguin_ctx *ctx, struct pinguin_file *f, void *buf, long n);
bool pinguin_ipc_describe(struct pinguin_file *f, char *out, size_t cap);
