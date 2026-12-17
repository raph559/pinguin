// FEX's code memory, given by the layer: the private system call PINGUIN_SYS_JIT (0x4d46), which Pinguin's FEX
// (FEXCore/Utils/JITMemory.h in github.com/raph559/FEX) makes before it emits any code.
//   0x4d46(0, &delta)     the modes below; writes the distance from where code runs to where it is written
//   0x4d46(1, size)       code memory: its address, where the code runs; or -errno
//   0x4d46(2, addr, size) gives it back; -EINVAL for memory the layer did not give
//   0x4d46(3, function)   where code FEX emitted calls one of FEX's functions
//   0x4d46(4, stats)      registers FEX's compiler counters (pinguin_jit_compiler_report)
//   0x4d46(5, &base)      the host base of the emulated low 4 GiB aperture (or ENOSYS)
//   0x4d46(6, addr, size) grows memory it gave in place, or -errno
//   0x4d46(7, addr, name) writes the file and offset of a host address into name (256 bytes), or -ENOENT
// PINGUIN_NATIVE_FEX_JIT chooses the mode; without it the call fails with ENOSYS and FEX allocates as anywhere.
//   dual:   the memory is mapped twice, written through one view and read through the other, which is read-only; the
//           layer still translates the code. On the PC this tests what iOS needs before FEX code runs natively.
//   native: the layer runs FEX's code as it is, in memory the host can execute (on iOS, the debugger-authorised
//           region, written through its second view). Only FEX's own C++ is translated. Ways between the two:
//           - translated code jumping into the pool (a call or a return) goes through pinguin_lookup, whose table maps a
//             pool address to itself;
//           - FEX's calls to its functions go through thunks (0x4d46(3)) that enter pinguin_lookup;
//           - any other jump out of the pool faults (the guest's code is never host-executable) and leaves with
//             every register saved, as a fault in the pool does (the host fault handlers);
//           - a thread asked to leave guest code while it runs in the pool is made to (pinguin_host_kick), since the pool
//             never looks at exit_request; it comes back with pinguin_native_resume.
// PINGUIN_NATIVE_FEX_JIT_MB sizes the memory (256 MiB by default).
#pragma once
#include "dispatch.h"
#include "host.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PINGUIN_SYS_JIT 0x4d46

struct pinguin_proc;

// The pool's executable range while the native mode runs (0, 0 otherwise).
extern uint64_t pinguin_native_lo, pinguin_native_hi;
static inline bool pinguin_jit_native(uint64_t pc) { return pc - pinguin_native_lo < pinguin_native_hi - pinguin_native_lo; }

// The size of FEX's code memory when it runs as it is (0 otherwise), and that memory: the end of the translator's
// region (pinguin_cache_init), since iOS's debugger authorises a single region per launch.
size_t pinguin_jit_pool_bytes(void);
void pinguin_jit_adopt(const pinguin_jit_region *r);

// Bytes of FEX's code memory the layer itself wrote (a fork's parent put back as it was): the processor must not run
// what its instruction cache still holds from before. Any address may be given.
void pinguin_jit_written(uint64_t addr, size_t len);
// A family switch exchanged [addr, addr + len) of FEX's code memory where it is written (core/family.c): what runs
// there runs the new bytes.
void pinguin_jit_exchanged(uint64_t addr, size_t len);
// Two chunks of the pool for the family probe (core/family.c): the first free one and the last, kept from FEX until
// pinguin_jit_probe_give_back; where each runs (rx) and where it is written (rw), and their size. false where no pool
// was set aside or no chunk is free.
// Code memory pid `from` was given ([start, end) where it is written) now belongs to `to`, a member of its family
// that still runs code from its own copy of it (core/family.c, a member leaving): no other process gets it meanwhile.
void pinguin_jit_hand_over(struct pinguin_proc *from, uint64_t start, uint64_t end, struct pinguin_proc *to);
bool pinguin_jit_probe_take(uint64_t rx[2], uint64_t rw[2], uint64_t *len);
void pinguin_jit_probe_give_back(const uint64_t rx[2]);
// Whether addr is in FEX's code memory, either view: always writable where it is written, so a fork's restore must not
// re-protect it (on Linux the one view is also where it runs).
bool pinguin_jit_pool_page(uint64_t addr);
// "FEX code of pid N, +offset of a S KiB allocation" for an address in FEX's code memory; false elsewhere.
bool pinguin_jit_describe(uint64_t addr, char *out, size_t cap);
// The offset of addr into the allocation of FEX's code memory that holds it, and that allocation's size; false when it
// is in none, or when the pool's lock is held (callers may hold a process's lock). FEX's dispatcher is an allocation of
// its own, so its x87 and other helpers show as fixed offsets.
bool pinguin_jit_offset(uint64_t addr, uint64_t *offset, uint64_t *size);
// Whether pc in FEX's code run as it is follows a call (bl, blr): a return lands there, after which x16/x17 hold
// nothing, so pinguin_lookup's table may enter it. Any other place is entered with every register exact: FEX's code
// (translated, in memory of its own once the layer's is full) jumps and returns to its dispatcher with x86
// registers in x16/x17.
bool pinguin_jit_return_site(uint64_t pc);

long pinguin_jit_syscall(pinguin_ctx *ctx);
// Gives back everything p was given (it ended, or replaced its image).
void pinguin_jit_release_proc(struct pinguin_proc *p);
// Before p's memory goes (it ends, or replaces its image): what FEX's counters there gained since the last report go
// into the next one (pinguin_jit_compiler_report).
void pinguin_jit_settle_proc(struct pinguin_proc *p);
// One line of counts for the periodic report, empty when the mode is off. It first gives back to the system the pages
// of free chunks not given back yet (FEX may take and return none for the rest of a session).
void pinguin_jit_report(char *out, size_t cap);
// What FEX's compiler did since the last call, from the counters each FEX process registered (0x4d46(4, &stats)).
void pinguin_jit_compiler_report(char *out, size_t cap);
// The x86 blocks FEX compiled so far for the living processes of session sid, from the same counters.
uint64_t pinguin_jit_compiled_in_session(int sid);
void pinguin_jit_trace_compiler(bool enabled);
void pinguin_jit_sample_compiler(void);  // bounds changes of FEX's cache-clear counter on the profiler sampler
// Threads were asked to leave guest code (pinguin_request_exits): those running FEX's code or translated loops are made to.
void pinguin_jit_start_kicker(void);
void pinguin_jit_kick_request(void);

// Per-thread 3-instruction resume trampoline inside the JIT pool: restores x1 and x0 then branches directly to ctx->pc
// without triggering a host exception. Returns NULL when no trampoline reaches ctx->pc (caller falls back to trap).
void *pinguin_jit_prepare_resume(pinguin_ctx *ctx);
void pinguin_jit_release_resume_slot(int slot);
// True while pc is inside a resume trampoline chunk (x0/x1 still hold ctx/trampoline; pinguin_host_kick must not interrupt).
bool pinguin_jit_in_trampoline(uint64_t pc);
