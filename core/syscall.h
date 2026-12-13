#pragma once
#include <stddef.h>
#include <stdint.h>
struct pinguin_proc;
struct pinguin_thread;
// What a thread blocked in a system call waits in, as " in futex(0x...) word W, owner if a mutex T from
// module+offset < ..." (empty when it runs). Caller holds p->lock.
void pinguin_thread_wait_where(struct pinguin_proc *p, struct pinguin_thread *t, char *out, size_t cap);
// What thread t's system calls of 0.1 ms or more since `since` (CLOCK_MONOTONIC ns) added up to, by call. Only for t
// itself: another thread's calls may be written meanwhile.
void pinguin_thread_recent_calls(struct pinguin_thread *t, uint64_t since, char *out, size_t cap);
#include "dispatch.h"
#include "proc.h"

typedef long (*pinguin_sys_handler)(pinguin_ctx *, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5);

void pinguin_sys_register(unsigned nr, const char *name, pinguin_sys_handler h);
long pinguin_syscall(pinguin_ctx *ctx);
// Counts a path a call opened or checked, for pinguin_native_path_report; result < 0 counts it as failed.
void pinguin_syscall_note_path(const char *path, long result);
void pinguin_sys_init_all(void);

void pinguin_sys_init_misc(void);
void pinguin_sys_init_signal(void);
void pinguin_sys_init_fs(void);
void pinguin_sys_init_mm(void);
void pinguin_sys_init_thread(void);
void pinguin_sys_init_proc(void);
void pinguin_sys_init_poll(void);
void pinguin_sys_init_timer(void);
void pinguin_sys_init_net(void);
void pinguin_sys_init_ipc(void);
void pinguin_sys_init_timerfd(void);

#define SYS(name) static long sys_##name(pinguin_ctx *ctx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, \
                                        uint64_t a4, uint64_t a5)
#define REG(nr, name) pinguin_sys_register(nr, #name, sys_##name)
#define PROC(ctx) ((ctx)->thread->proc)
// Samples the caller of an mmap (is_mmap) or munmap of len bytes for the 10 s report.
void pinguin_note_map_call(pinguin_ctx *ctx, int is_mmap, uint64_t len);
#define UNUSED_ARGS (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5
// The 10 s report's line on a process's sleeps and how far its clocks moved (core/sys_misc.c).
struct pinguin_proc;
void pinguin_sleep_report(struct pinguin_proc *p);
