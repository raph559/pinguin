#pragma once
#include <stdbool.h>
#include <stdint.h>

// Processes forked without exec keep running side by side, each on its own copy-on-write views of the memory they
// share by address: a family (core/family.c, PINGUIN_NATIVE_FAMILY=1). One member's views are in place at a time. A
// thread holds its process's memory while it runs guest code or touches guest memory, and releases it while it waits;
// the memory goes to a member with a thread that needs it once no thread of the member in place holds it, or once that
// member has had it a slice while another waited.

struct pinguin_proc;
struct pinguin_thread;

bool pinguin_family_enabled(void);
// The forking thread of p made child c: both belong to p's family from now on, c on views of p's memory as it is now.
// p's other threads must be stopped. False if the memory could not be viewed.
bool pinguin_family_fork(struct pinguin_proc *p, struct pinguin_proc *c);
// p stops sharing memory with its family (exec, end): its views go. No thread of p holds the memory any more.
void pinguin_family_leave(struct pinguin_proc *p);
// FEX's code memory p gives back (core/jitpool.c; [start, end) where it is written, as the family exchanges it): p
// keeps no bytes of it any longer. Returns whether p had some; *heir is a member that still has bytes there, which
// then owns that code memory, or NULL.
bool pinguin_family_pool_drop(struct pinguin_proc *p, uint64_t start, uint64_t end, struct pinguin_proc **heir);
// The calling thread t needs its process's memory in place; at once when it holds it or its process has no family.
// Never called with a lock held that a thread holding the memory may wait for.
void pinguin_family_hold(struct pinguin_thread *t);
// t waits for something and touches no guest memory until its next pinguin_family_hold.
void pinguin_family_release(struct pinguin_thread *t);
// Whether t's process's memory is in place now, held by t or not (a hint: it may move away right after).
bool pinguin_family_in_place(const struct pinguin_thread *t);
// Whether t may touch guest memory: it holds its process's memory, or the process has no family.
bool pinguin_family_held(const struct pinguin_thread *t);
// At a safe point in t's run: gives the memory up if another member has waited for it longer than a slice.
void pinguin_family_yield_point(struct pinguin_thread *t);
// Whether [start, end) holds memory p shares with its family: freed only as a placeholder, never unmapped.
bool pinguin_family_covers(struct pinguin_proc *p, uint64_t start, uint64_t end);
// Whether fork gives each member a view of its own of m; the rest is one host mapping for the whole family.
struct pinguin_mapping;
bool pinguin_family_viewed(const struct pinguin_mapping *m);
// Gives back the host pages [start, start + len) of p, a family member: what is p's alone goes (its view in place gives
// way to a placeholder), other members' memory there stays. 1: all of it was p's. 0: some of it is another member's,
// whose code watches stay. -1: p is in no family; the caller gives it back.
int pinguin_family_unmap(struct pinguin_proc *p, uint64_t start, uint64_t len);
// Whether [start, end) lies in p's own views, in place: p may map over it (mmap with MAP_FIXED).
bool pinguin_family_place(struct pinguin_proc *p, uint64_t start, uint64_t end);
// Whether p has a view of something in [start, end).
bool pinguin_family_has_view(struct pinguin_proc *p, uint64_t start, uint64_t end);
// p is about to give [start, end), now of protection old_prot, write access: what of it all members shared as one
// mapping becomes a view per member first (glibc grows a heap by giving its reservation write access, in any process).
void pinguin_family_open(struct pinguin_proc *p, uint64_t start, uint64_t end, bool anonymous, int old_prot);
// p is about to map [start, end) at a fixed address: what another member placed there since it joined, or a region p
// has no view of, becomes memory each keeps its own first (FEX places a 32-bit program's memory itself, at the same
// free addresses in every member).
void pinguin_family_claim(struct pinguin_proc *p, uint64_t start, uint64_t end);
// p mapped [start, end) at a fixed address, or unmapped it.
void pinguin_family_placed(struct pinguin_proc *p, uint64_t start, uint64_t end);
void pinguin_family_unplaced(struct pinguin_proc *p, uint64_t start, uint64_t end);
// p's mappings of [start, end) changed outside a family: a view kept from its last family no longer holds there.
void pinguin_family_forget_dormant(struct pinguin_proc *p, uint64_t start, uint64_t end);
// p execs or ends: the views kept from its last family go.
void pinguin_family_drop_dormant(struct pinguin_proc *p);
// Checks, on pages of its own, the host primitives a family relies on: copy-on-write copies of anonymous, shared-file
// and private-file memory written both ways, successive moves of two members' views and who owns what after them,
// release, and the cost of copies and switches over a topology like a 32-bit game's. Logs each result through p
// (stderr without one) and returns whether all passed. Runs once per engine; later calls return the first result.
bool pinguin_family_probe(struct pinguin_proc *p);
// At the start of the engine's first program: the probe when PINGUIN_NATIVE_FAMILY_PROBE=1 asks for it, and on Darwin
// when PINGUIN_NATIVE_FAMILY=1 asks for a family (which it then allows only if the probe passed).
void pinguin_family_startup(struct pinguin_proc *p);
// The 32-bit word p has at addr, wherever p's memory is now: in place, or in its view aside while another member's is
// in place (a futex waiter whose process no thread brings back in place). false where p has nothing to read there.
bool pinguin_family_load_u32(struct pinguin_proc *p, uint64_t addr, uint32_t *value);
// Where c's byte at addr is now: in its view aside while another member's is in place (a fork writing the child's tid).
uint64_t pinguin_family_address_in(struct pinguin_proc *c, uint64_t addr);
// For the host's own threads, which read or write a process's memory while another member's may be in place (FEX's
// counters, a dump, process_vm_readv): copies len bytes between buf and p's memory at addr (into p's with
// PINGUIN_FAMILY_WRITE), wherever p's memory is now, in place or in its views aside (FEX's code memory: the bytes it
// keeps aside). PINGUIN_FAMILY_WAIT waits for the family's lock, which a caller holding a lock the family takes under
// its own (core/jitpool.c's) must not do: without it, -1 while another thread holds it. PINGUIN_FAMILY_CHECK also has
// the host say that each page may be read (or written) where it is now. 1: copied. 0: some of it is not p's to touch
// there (what it unmapped, a region it has no view of) or the host refuses a page; part may have been copied. -2: p is
// in no family, and the caller touches its memory itself.
enum { PINGUIN_FAMILY_WRITE = 1, PINGUIN_FAMILY_WAIT = 2, PINGUIN_FAMILY_CHECK = 4 };
int pinguin_family_copy(struct pinguin_proc *p, uint64_t addr, void *buf, uint64_t len, unsigned flags);
