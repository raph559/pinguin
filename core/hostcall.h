#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pinguin_ctx;

// Guest code reaches host function `index` of the registered table with
//   mov x16, #index; mov x8, #PINGUIN_SYS_HOSTCALL; svc #0
#define PINGUIN_SYS_HOSTCALL 0x4d44
// A guest's frame came late: x0 is how long it waited (ns), ending now. The profiler says what the process's threads
// did meanwhile (core/profile.c, pinguin_profile_stall).
#define PINGUIN_SYS_STALL 0x4d45
// A guest read zeros where it expected data: x0 the address, x1 the length, x2 what it was (for a texture upload,
// width | height << 16 | level << 32). The layer says whether memory was given back there lately, and what holds it
// now (core/sys_mm.c, pinguin_mm_zeros_asked). 0x4d46 is FEX's code memory (core/jitpool.h).
#define PINGUIN_SYS_ZEROS 0x4d47

struct pinguin_call_frame {
    uint64_t x[8];
    uint64_t d[8];
    uint8_t stack[256];
    uint64_t stack_bytes;
};

// Lays out a call with signature `sig` from a Linux AArch64 caller's x0-x7, d0-d7 and stack, for a Darwin callee
// when `darwin` is set and for a Linux one otherwise. `sig` is the return type followed by one letter per argument:
// c/b int8/uint8, h/H int16/uint16, i/u int32/uint32, l/p 64-bit, f float, d double. Returns -1 when the stack
// arguments do not fit in the frame.
int pinguin_hostcall_frame(const char *sig, const uint64_t gx[8], const uint64_t gd[8], const uint8_t *guest_stack,
                      bool darwin, struct pinguin_call_frame *out);

// Calls fn with the frame's registers and stack; ret[0] receives x0 and ret[1] d0.
void pinguin_hostcall_invoke(const void *fn, const struct pinguin_call_frame *frame, uint64_t ret[2]);

// Serves PINGUIN_SYS_HOSTCALL for a guest thread.
long pinguin_hostcall(struct pinguin_ctx *ctx);
void pinguin_hostcall_release_owner(const void *owner);
