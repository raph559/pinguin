#pragma once
#include "dispatch.h"
#include "proc.h"

typedef long (*md_sys_handler)(md_ctx *, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5);

void md_sys_register(unsigned nr, const char *name, md_sys_handler h);
long md_syscall(md_ctx *ctx);
void md_sys_init_all(void);

void md_sys_init_misc(void);
void md_sys_init_signal(void);
void md_sys_init_fs(void);
void md_sys_init_mm(void);
void md_sys_init_thread(void);
void md_sys_init_proc(void);
void md_sys_init_poll(void);
void md_sys_init_timer(void);
void md_sys_init_net(void);
void md_sys_init_ipc(void);
void md_sys_init_timerfd(void);

#define SYS(name) static long sys_##name(md_ctx *ctx, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, \
                                        uint64_t a4, uint64_t a5)
#define REG(nr, name) md_sys_register(nr, #name, sys_##name)
#define PROC(ctx) ((ctx)->thread->proc)
#define UNUSED_ARGS (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5
