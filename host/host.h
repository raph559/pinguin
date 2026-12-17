#pragma once
// Host backend interface. host_linux.c serves the build host's tests, host_darwin.c the app.
#include "linux_abi.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

typedef struct { void *rw; void *rx; size_t size; } pinguin_jit_region;

int pinguin_host_jit_reserve(size_t size, pinguin_jit_region *out);
// The same memory twice: written through rw, read through rx, which is read-only on Linux (FEX's code memory, tested on
// the PC as iOS lays it out: core/jitpool.c). On iOS, pinguin_host_jit_reserve.
int pinguin_host_jit_alias(size_t size, pinguin_jit_region *out);
void pinguin_host_jit_flush(void *rx, size_t len);
// Code memory left free gives its pages back to the system (core/jitpool.c). rw and rx are the two views of one range
// of a region from the calls above (the same address when there is one view), len a multiple of the host's page.
// pinguin_host_jit_can_discard says whether to give free code memory back there: 1 yes, 0 not yet (ask again later),
// -1 never; it may try on [rw, rw + len), which must be free, and writes what it found into why (on iOS, what its one
// trial can and cannot show: host_darwin.c).
int pinguin_host_jit_can_discard(void *rw, void *rx, size_t len, char *why, size_t cap);
// The pages stop counting as the app's memory; what is written there next starts from zeros (on iOS, from zeros or
// from what was there). 0 when done.
int pinguin_host_jit_discard(void *rw, void *rx, size_t len);
// Before writing again where pinguin_host_jit_discard gave the pages back.
void pinguin_host_jit_reuse(void *rw, void *rx, size_t len);
// Bytes of [addr, addr + len) held in written pages: resident ones on Linux, modified or compressed ones on iOS.
uint64_t pinguin_host_written_bytes(const void *addr, size_t len);
size_t pinguin_host_page_size(void);

int pinguin_host_errno_to_linux(int host_errno);
int pinguin_host_open_flags(int linux_flags);
void pinguin_host_stat_to_linux(const struct stat *host, struct pinguin_linux_stat *out);
void pinguin_host_stat_to_statx(const struct stat *host, struct pinguin_linux_statx *out);

// Waits while *addr == expected; returns 0, or -PINGUIN_ETIMEDOUT / -PINGUIN_EAGAIN / -PINGUIN_EINTR.
int pinguin_host_wait(_Atomic uint32_t *addr, uint32_t expected, const struct timespec *timeout);
int pinguin_host_wake(_Atomic uint32_t *addr, int count);

uint64_t pinguin_host_hwcap(void);
uint64_t pinguin_host_hwcap2(void);
// Value of an EL1 ID register the guest reads with MRS; sysreg is op0:op1:CRn:CRm:op2 (16 bits).
uint64_t pinguin_host_idreg(uint32_t sysreg);

// While guest code runs, [thread register + pinguin_host_ctx_offset] holds the guest context pointer.
extern size_t pinguin_host_ctx_offset;
// 1 when the translator reads TPIDRRO_EL0 (Darwin), 0 when it reads TPIDR_EL0 (Linux).
extern const int pinguin_host_ctx_register_ro;

// Installs the handler that routes host faults to pinguin_fault_from_host(); called once.
void pinguin_host_install_fault_handler(void);
// Raises the soft address-space and data limits to their hard values; returns a line saying what they are.
void pinguin_host_raise_limits(char *out, size_t cap);
// Describes the host address space for a failed large mapping: the process's virtual size, its highest usable
// address and the largest free range (where the host can tell).
void pinguin_host_address_space(char *out, size_t cap);
// Lists what holds the host address space: totals by kind of memory and the largest regions (where the host can tell).
void pinguin_host_address_map(char *out, size_t cap);
// Extended attributes of a host file, by path (a final symlink is not followed) or, with path NULL, by fd. Results
// are the system calls': a length or 0, or -1 with errno.
ssize_t pinguin_host_getxattr(const char *path, int fd, const char *name, void *value, size_t size);
int pinguin_host_setxattr(const char *path, int fd, const char *name, const void *value, size_t size, int linux_flags);
ssize_t pinguin_host_listxattr(const char *path, int fd, char *list, size_t size);
int pinguin_host_removexattr(const char *path, int fd, const char *name);
// 0 when `rel`, relative to `dirfd`, exists and none of its components is a symbolic link, with its status in *st
// (st may be NULL); otherwise -1 with errno (ELOOP for a link, or the lookup's error). Errors other than ENOENT may
// also mean the host cannot tell.
struct stat;
int pinguin_host_lookup_without_links(int dirfd, const char *rel, struct stat *st);
// Reports every host thread's position and callers (where the host can tell), one line each, for a deadlock inside
// the layer: addresses are given as image+offset, to be symbolized against the build.
void pinguin_host_dump_threads(void (*line)(const char *text, void *arg), void *arg);
// Calls fn for each region of the host address space with its written-or-compressed bytes, its kind (VM tag on
// Darwin) and whether a file backs it. Nothing where the host cannot tell.
void pinguin_host_regions(void (*fn)(uint64_t start, uint64_t size, uint64_t dirty, unsigned tag, bool file, void *arg),
                     void *arg);
// One past the highest address host mappings may use, and the lowest one: iOS reserves the low 4 GiB.
uint64_t pinguin_host_va_top(void);
// Linux: first in main. Above 47 bits of address space it may start the program again (pinguin_host_va_top).
void pinguin_host_start(char **argv);
// Linux: the ranges of [from, to) that no line of a /proc/self/maps text covers, in order, into out (at most max). One
// that reaches the main thread's stack ([stack]) ends `keep` bytes below it, so the stack can still grow. How many.
size_t pinguin_host_free_ranges(const char *maps, uint64_t from, uint64_t to, uint64_t keep, uint64_t (*out)[2],
                                size_t max);
uint64_t pinguin_host_va_bottom(void);
// The free address space between those two: in all, and the largest range. Both 0 where the host cannot tell.
void pinguin_host_va_free(uint64_t *total, uint64_t *largest);
// Place a mapping with no exact address. If align is nonzero, prefer addresses congruent to residue modulo align.
void *pinguin_host_map_anywhere(size_t size, uint64_t align, uint64_t residue, int prot, int flags, int fd, off_t offset);
// How much more memory the process may use before the system kills it; UINT64_MAX where that is unknown.
uint64_t pinguin_host_memory_available(void);
// Memory budget and remaining bytes visible to guest programs.
void pinguin_host_memory_info(uint64_t *total, uint64_t *available);
// For each host page of [addr, addr + len), whether it holds anything, in memory or compressed: anonymous memory never
// written holds nothing. addr and len are multiples of pinguin_host_page_size(): the answer has len / that many bytes.
// Returns 0, or -1 where the host cannot tell.
int pinguin_host_page_presence(const void *addr, size_t len, unsigned char *present);
// Moves the pages of [from, from + len) to [to, to + len), replacing what was there; [from, from + len) stays mapped,
// holding nothing. Whole host pages. false if the host refused. Linux: mremap with MREMAP_DONTUNMAP. Darwin:
// mach_vm_remap over the destination, then a reservation over the source (core/family.c; not yet run on a device).
bool pinguin_host_move_pages(uint64_t from, uint64_t to, uint64_t len);
// A copy-on-write duplicate of [from, from + len), whole host pages, at a new address: the kernel's fork semantics for
// one range. 0 where the host has none (Linux) or refused. Darwin: mach_vm_remap with copy.
uint64_t pinguin_host_copy_pages(uint64_t from, uint64_t len);
// The memory the system counts against the process now, in bytes (Darwin: its footprint, compressed pages included;
// Linux: its resident set). 0 where the host cannot tell.
uint64_t pinguin_host_footprint(void);
// The protection (PROT_* bits) the host has on the page at addr, or -1 where it cannot tell. For crash logs.
int pinguin_host_page_protection(uint64_t addr);
// Per-thread setup (signal stack, exception port) for host threads that run guest code.
void pinguin_host_thread_init(void);
// Maps a guest process nice value ([-20, 19]) to host scheduling QoS on the calling thread.
void pinguin_host_set_thread_nice(int nice);
// What pinguin_host_set_thread_nice makes of a nice value, for logs ("user-interactive", "utility", "background").
const char *pinguin_host_nice_class(int nice);
// Real-time scheduling for the calling thread, which wakes every period_ns and works at most computation_ns each time
// (the sound card's clock): the host then runs it on time even when every core is busy. 0, or -1 where the host has
// no such policy or refused it.
int pinguin_host_set_thread_realtime(uint64_t period_ns, uint64_t computation_ns);
// Processor time a host thread has used, in ns (0 when the host cannot tell).
uint64_t pinguin_host_thread_cpu_ns(pthread_t thread);
// Where another host thread is running, for the profiler: its pc, read while it is stopped for a moment (0 when the
// host cannot tell), and its x28 into *x28 when x28 is not NULL (FEX's code keeps its x86 state there). callers, when
// not NULL, gets its return address and those of the two frame records above, read where they lie on the thread's own
// host stack (else 0): who called a wait in the kernel.
uint64_t pinguin_host_sample_pc(pthread_t thread, uint64_t *x28, uint64_t callers[3]);
// Names the host code at pc as "image+0xoffset" (the image's base name); false when it is in no loaded image.
bool pinguin_host_describe_host_pc(uint64_t pc, char *out, size_t cap);
// Releases per-thread state from pinguin_host_thread_init when a guest thread ends.
void pinguin_host_thread_exit(void);
// Makes ctx reachable through the thread register while this host thread runs guest code.
void pinguin_host_bind_ctx(void *ctx);
// Core entry for a host fault on addr; returns true when the faulting access may be retried.
bool pinguin_fault_from_host(uint64_t addr);
// Records a fault in guest code that the layer did not handle, for delivery as SIGSEGV/SIGBUS.
void pinguin_guest_fault(void *ctx, int sig, int code, uint64_t addr);
// Makes a thread that runs FEX's code as it is (core/jitpool.c) leave it: its registers go into its context and it
// takes the exit pinguin_fault_exit takes, with PINGUIN_EXIT_NATIVE. False when the thread was not found in that code;
// if it was running translated code, writes its host pc into *translated_pc (when non-NULL) so the kicker can arm
// that block's exit word outside the process lock.
bool pinguin_host_kick(pthread_t thread, void *ctx, uint64_t *translated_pc);
// Drains translated-code kick pcs recorded asynchronously by the host's kick signal handler (Linux); returns count.
size_t pinguin_host_take_kick_pcs(uint64_t *out, size_t cap);
// Adds the host's own view of that fault (Mach exception code or si_code, faulting host pc) for the crash log.
void pinguin_guest_fault_host(void *ctx, uint64_t host_code, uint64_t host_pc);
// Counts a host exception the exception thread handled, and the ns it took, the reply included.
void pinguin_exception_handled(uint64_t ns);
// A write fault at addr by the store `word` in translated code, with the registers it ran with (x0 to x30 and sp;
// v, the vector registers, may be NULL until pinguin_store_needs_vectors says they are needed). True when the store was
// done in place, the registers updated (pre- and post-indexing): the caller then resumes after the instruction.
bool pinguin_store_in_place(void *ctx, uint32_t word, uint64_t addr, uint64_t x[31], uint64_t *sp, const __uint128_t *v);
// Writes len bytes at addr through memory the guest has write-protected, without changing that protection.
// 0, or -1 when the host cannot.
int pinguin_host_write_through(uint64_t addr, const void *data, size_t len);
