#pragma once
#include "proc.h"

enum { PINGUIN_PROT_READ = 1, PINGUIN_PROT_WRITE = 2, PINGUIN_PROT_EXEC = 4 };
enum { PINGUIN_MAP_SHARED = 1, PINGUIN_MAP_PRIVATE = 2, PINGUIN_MAP_FIXED = 0x10, PINGUIN_MAP_ANONYMOUS = 0x20, PINGUIN_MAP_32BIT = 0x40,
       PINGUIN_MAP_GROWSDOWN = 0x100, PINGUIN_MAP_NORESERVE = 0x4000, PINGUIN_MAP_POPULATE = 0x8000, PINGUIN_MAP_STACK = 0x20000,
       PINGUIN_MAP_FIXED_NOREPLACE = 0x100000 };

// Virtual < 4 GiB aperture for hosts that keep [0, 4 GiB) unmapped (iOS, or Linux with PINGUIN_NATIVE_EMULATE_LOW4G=1).
// Guest addresses in [0x10000, 4 GiB) are backed at [p->low_base + 0x10000, p->low_base + 4 GiB), where p->low_base
// is 4 GiB-aligned so FEX translates them with a single movk (and [low_base, low_base + 0x10000) stays PROT_NONE).
bool pinguin_mm_low_emulated(void);
uint64_t pinguin_mm_ensure_low(struct pinguin_proc *p);
void pinguin_mm_release_low(uint64_t low_base, bool inherited);
// Reserves an aperture for the next process that needs one, if none is kept yet (pinguin_native_run calls it first).
void pinguin_mm_keep_spare_low(void);
static inline uint64_t pinguin_mm_low_to_host(const struct pinguin_proc *p, uint64_t addr) {
    return (p && p->low_base && addr >= (64u << 10) && addr < (1ull << 32)) ? p->low_base + addr : addr;
}
static inline uint64_t pinguin_mm_host_to_low(const struct pinguin_proc *p, uint64_t addr) {
    return (p && p->low_base && addr >= p->low_base && addr - p->low_base < (1ull << 32)) ? addr - p->low_base : addr;
}
static inline bool pinguin_mm_in_low(const struct pinguin_proc *p, uint64_t host_addr) {
    return p && p->low_base && host_addr >= p->low_base && host_addr - p->low_base < (1ull << 32);
}

// Where memory was given back lately (PINGUIN_SYS_ZEROS): host range [start, end) by process pid (0: the layer), as
// a munmap (0), a MADV_DONTNEED or MADV_FREE (1), a fixed mapping over it (2), or its file blocks punched out (3); and
// where a guest mmap placed a mapping (4), before which what was given back there was another mapping's.
void pinguin_mm_note_given(int pid, uint64_t start, uint64_t end, int kind);
// PINGUIN_SYS_ZEROS for ctx's thread: logs what was given back at the range it read zeros from, and what holds it.
long pinguin_mm_zeros_asked(struct pinguin_ctx *ctx);

// Maps guest memory and records it in the process map. Returns the address or -errno.
int64_t pinguin_mm_map(struct pinguin_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int host_fd, uint64_t offset);
int pinguin_mm_unmap(struct pinguin_proc *p, uint64_t addr, uint64_t len);
// Gives the host page the protection p's own ranges ask for, after a fork child had more.
void pinguin_mm_reprotect(struct pinguin_proc *p, uint64_t page);
int pinguin_mm_protect(struct pinguin_proc *p, uint64_t addr, uint64_t len, int prot);
// Records a range mapped by other means (the loader's stack, the guest image).
void pinguin_mm_record(struct pinguin_proc *p, uint64_t start, uint64_t end, int prot, int flags);
// Each mapped part of a SysV segment keeps the backing file alive, including in a fork child.
void pinguin_shm_ref(uint16_t slot);
void pinguin_shm_unref(uint16_t slot, int pid);
// Records, or forgets, a range of FEX's code memory from the layer (core/jitpool.c): the program cannot unmap,
// re-protect or replace it, and it is never unmapped with the process's memory.
void pinguin_mm_record_pool(struct pinguin_proc *p, uint64_t start, uint64_t end, int prot);
void pinguin_mm_forget_pool(struct pinguin_proc *p, uint64_t start, uint64_t end);
uint64_t pinguin_mm_page(void);
// Where a fault on writing `addr` is to be reported to the program (see core/sys_mm.c).
uint64_t pinguin_mm_write_fault_address(struct pinguin_proc *p, uint64_t addr);
// Writes `data` to [addr, addr + len) in place when those bytes lie in writable guest pages FEX does not protect, in a
// host page that holds one it protects (so the write faulted only for that neighbour); false, writing nothing,
// otherwise. The check and the write hold the process lock that protection changes take.
bool pinguin_mm_neighbour_write(struct pinguin_proc *p, uint64_t addr, uint64_t len, const void *data, bool release);
// Releases an old map table after it has been detached from p, leaving inherited mappings alone.
void pinguin_mm_release_mappings(struct pinguin_proc *p, struct pinguin_mapping *maps, size_t count);
// The same for a program image's table, and the room after the image (from room_start, when room): each host page once.
void pinguin_mm_release_image(struct pinguin_proc *p, struct pinguin_mapping *maps, size_t count, uint64_t room_start,
                              bool room);
// Whether a host page holding m stays unwritable for p whatever else it holds: code FEX protects to see it written,
// beside writable data whose writes are then made for it (core/sys_mm.c, page_holds).
struct pinguin_mapping;
bool pinguin_mm_keeps_unwritable(const struct pinguin_proc *p, const struct pinguin_mapping *m);
// Gives back host pages [start, start + len) of p's that nothing else uses: inside its low 4 GiB aperture or its
// break's room they become inaccessible and stay reserved, elsewhere they are unmapped.
void pinguin_mm_release_host(struct pinguin_proc *p, uint64_t start, uint64_t len);
// Tests: told after each host range pinguin_mm_release_host unmapped, as the host may place something there at once.
extern void (*pinguin_mm_released_hook)(uint64_t start, uint64_t len);
// Unmaps everything the process owns (not memory borrowed from a frozen parent) and empties its map.
void pinguin_mm_release_own(struct pinguin_proc *p);
// Frees the host ranges p dropped during reply turns, once its fork child no longer borrows them.
void pinguin_mm_release_dropped(struct pinguin_proc *p);
// Marks those ranges taken in c, a child forked during the turn, so that it places nothing of its own there.
void pinguin_mm_lend_dropped(struct pinguin_proc *p, struct pinguin_proc *c);
void pinguin_mm_stats(int64_t *mapped, int64_t *peak);
// Names the executable file mapping that holds pc ("path+offset"), for crash logs.
bool pinguin_mm_describe_pc(uint64_t pc, char *out, size_t cap);
// Records an executable file mapping (guest path, file offset of start) for pinguin_mm_describe_pc.
void pinguin_mm_note_code(uint64_t start, uint64_t len, uint64_t offset, const char *path);
// Names the guest mapping holding addr, or the mappings on either side of it, for crash logs.
// Lists into out what the host page holding addr is made of. True if addr itself is in memory the program may write:
// a refused access there means the host's protection disagrees with the program's.
bool pinguin_mm_describe_page(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap);
bool pinguin_mm_describe_page_locked(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap);  // caller holds p->lock
void pinguin_mm_describe_addr(struct pinguin_proc *p, uint64_t addr, char *out, size_t cap);
// Whether [addr, addr + len) lies in one readable or writable guest mapping of p.
bool pinguin_mm_readable(struct pinguin_proc *p, uint64_t addr, uint64_t len);
bool pinguin_mm_readable_locked(struct pinguin_proc *p, uint64_t addr, uint64_t len);  // caller holds p->lock through the read
bool pinguin_mm_writable(struct pinguin_proc *p, uint64_t addr, uint64_t len);
// Cross-process futex identity for host_addr: file-backed MAP_SHARED uses (dev, ino, file_offset) when shared=true.
struct pinguin_futex_key;
struct pinguin_futex_key pinguin_mm_futex_key(struct pinguin_proc *p, uint64_t host_addr, bool shared);
