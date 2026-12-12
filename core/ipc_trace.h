#pragma once
#include "fdtable.h"

// Host option, fixed at engine initialization. No descriptor or message is retained.
extern bool pinguin_ipc_trace;
bool pinguin_ipc_wait(struct pinguin_thread *t);
void pinguin_ipc_io(pinguin_ctx *ctx, struct pinguin_file *f, bool send, long n, const void *buf);
void pinguin_ipc_close(struct pinguin_file *f);
bool pinguin_ipc_describe(struct pinguin_file *f, char *out, size_t cap);
