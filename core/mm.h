#pragma once
#include "proc.h"

enum { MD_PROT_READ = 1, MD_PROT_WRITE = 2, MD_PROT_EXEC = 4 };
enum { MD_MAP_SHARED = 1, MD_MAP_PRIVATE = 2, MD_MAP_FIXED = 0x10, MD_MAP_ANONYMOUS = 0x20, MD_MAP_32BIT = 0x40,
       MD_MAP_GROWSDOWN = 0x100, MD_MAP_NORESERVE = 0x4000, MD_MAP_POPULATE = 0x8000, MD_MAP_STACK = 0x20000,
       MD_MAP_FIXED_NOREPLACE = 0x100000 };

// Virtual < 4 GiB aperture for hosts that keep [0, 4 GiB) unmapped (iOS, or Linux with MD_NATIVE_EMULATE_LOW4G=1).
// Guest addresses in [0x10000, 4 GiB) are backed at [p->low_base + 0x10000, p->low_base + 4 GiB), where p->low_base
// is 4 GiB-aligned so FEX translates them with a single movk (and [low_base, low_base + 0x10000) stays PROT_NONE).
bool md_mm_low_emulated(void);
uint64_t md_mm_ensure_low(struct md_proc *p);
void md_mm_release_low(uint64_t low_base, bool inherited);
static inline uint64_t md_mm_low_to_host(const struct md_proc *p, uint64_t addr) {
    return (p && p->low_base && addr >= (64u << 10) && addr < (1ull << 32)) ? p->low_base + addr : addr;
}
static inline uint64_t md_mm_host_to_low(const struct md_proc *p, uint64_t addr) {
    return (p && p->low_base && addr >= p->low_base && addr - p->low_base < (1ull << 32)) ? addr - p->low_base : addr;
}
static inline bool md_mm_in_low(const struct md_proc *p, uint64_t host_addr) {
    return p && p->low_base && host_addr >= p->low_base && host_addr - p->low_base < (1ull << 32);
}

// Maps guest memory and records it in the process map. Returns the address or -errno.
int64_t md_mm_map(struct md_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int host_fd, uint64_t offset);
int md_mm_unmap(struct md_proc *p, uint64_t addr, uint64_t len);
// Gives the host page the protection p's own ranges ask for, after a fork child had more.
void md_mm_reprotect(struct md_proc *p, uint64_t page);
int md_mm_protect(struct md_proc *p, uint64_t addr, uint64_t len, int prot);
// Records a range mapped by other means (the loader's stack, the guest image).
void md_mm_record(struct md_proc *p, uint64_t start, uint64_t end, int prot, int flags);
// Records memory the process uses but does not own (a SysV shared memory segment): fork snapshots skip it when
// flags has MD_MAP_SHARED, and unmapping it only forgets it.
void md_mm_record_borrowed(struct md_proc *p, uint64_t start, uint64_t end, int prot, int flags);
// Records, or forgets, a range of FEX's code memory from the layer (core/jitpool.c): the program cannot unmap,
// re-protect or replace it, and it is never unmapped with the process's memory.
void md_mm_record_pool(struct md_proc *p, uint64_t start, uint64_t end, int prot);
void md_mm_forget_pool(struct md_proc *p, uint64_t start, uint64_t end);
uint64_t md_mm_page(void);
// Where a fault on writing `addr` is to be reported to the program (see core/sys_mm.c).
uint64_t md_mm_write_fault_address(struct md_proc *p, uint64_t addr);
// Writes `data` to [addr, addr + len) in place when those bytes lie in writable guest pages FEX does not protect, in a
// host page that holds one it protects (so the write faulted only for that neighbour); false, writing nothing,
// otherwise. The check and the write hold the process lock that protection changes take.
bool md_mm_neighbour_write(struct md_proc *p, uint64_t addr, uint64_t len, const void *data, bool release);
// Releases an old map table after it has been detached from p, leaving inherited mappings alone.
void md_mm_release_mappings(struct md_proc *p, struct md_mapping *maps, size_t count);
// Unmaps everything the process owns (not memory borrowed from a frozen parent) and empties its map.
void md_mm_release_own(struct md_proc *p);
void md_mm_stats(int64_t *mapped, int64_t *peak);
// Names the executable file mapping that holds pc ("path+offset"), for crash logs.
bool md_mm_describe_pc(uint64_t pc, char *out, size_t cap);
// Records an executable file mapping (guest path, file offset of start) for md_mm_describe_pc.
void md_mm_note_code(uint64_t start, uint64_t len, uint64_t offset, const char *path);
// Names the guest mapping holding addr, or the mappings on either side of it, for crash logs.
// Lists into out what the host page holding addr is made of. True if addr itself is in memory the program may write:
// a refused access there means the host's protection disagrees with the program's.
bool md_mm_describe_page(struct md_proc *p, uint64_t addr, char *out, size_t cap);
bool md_mm_describe_page_locked(struct md_proc *p, uint64_t addr, char *out, size_t cap);  // caller holds p->lock
void md_mm_describe_addr(struct md_proc *p, uint64_t addr, char *out, size_t cap);
// Whether [addr, addr + len) lies in one readable or writable guest mapping of p.
bool md_mm_readable(struct md_proc *p, uint64_t addr, uint64_t len);
bool md_mm_readable_locked(struct md_proc *p, uint64_t addr, uint64_t len);  // caller holds p->lock through the read
bool md_mm_writable(struct md_proc *p, uint64_t addr, uint64_t len);
// Cross-process futex identity for host_addr: file-backed MAP_SHARED uses (dev, ino, file_offset) when shared=true.
struct md_futex_key;
struct md_futex_key md_mm_futex_key(struct md_proc *p, uint64_t host_addr, bool shared);
