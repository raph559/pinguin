#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Guest anonymous memory kept in files (core/filemem.c). iOS limits what a process may hold by its anonymous memory
// (phys_footprint); the pages of a file it maps do not count there, and the system writes them back to the file and
// drops them when memory runs short. Large private anonymous guest mappings are therefore mapped shared from unlinked
// sparse files (capped at 256 MiB each so XNU's per-vnode dirty cluster map does not fill up and push dirty pages to
// disk inside write faults), each at file offsets never used again. When a file loses its last mapping it is closed at
// once; partial frees discard resident pages in RAM (on Darwin) and punch only blocks that reached the disk.
// New mappings go to the file when the app has less than PINGUIN_NATIVE_FILE_MEMORY_BELOW_MB (2048) left,
// or sooner if growth would use the rest within 15 s. Return to RAM above the floor with at least 20 s left.
// A single large allocation may use the file early without changing the trend for the next one.
// Below the floor, a mapping that only takes back the anonymous memory the guest gave back in the last 10 s stays in
// RAM, and anonymous memory given back in place (madvise) stays where it is: a buffer freed and allocated again each
// frame would otherwise move to the file, where every first touch of a page is a read through the file system and its
// writes go to flash. Memory the file gave back may come back in RAM the same way while more is left than the
// largest fall of available memory seen within 10 s.
// PINGUIN_NATIVE_FILE_MEMORY=always forces the file, =0 turns it off. PINGUIN_NATIVE_FILE_MEMORY_DIR names
// the folder (default $TMPDIR, /tmp).

// Recent available memory at half-second intervals. One history per host process.
struct pinguin_memory_trend {
    struct { uint64_t ns, left; } samples[5];
    unsigned next, count;
    bool using_file;
};
bool pinguin_filemem_pressure(struct pinguin_memory_trend *trend, uint64_t ns, uint64_t left, uint64_t floor,
                              uint64_t *bytes_per_second);
bool pinguin_filemem_bulk(uint64_t size, uint64_t left, uint64_t floor);
// Whether a mapping of `size` bytes may stay anonymous memory although the file is wanted, because it only takes back
// what the guest gave back of its anonymous memory (`given_back` bytes it had written, recently): the footprint
// returns to where it was. Not when that would leave less than a quarter of the floor, or if the trend (`rate` bytes
// a second) would take the app there within 5 s.
bool pinguin_filemem_reuse(uint64_t size, uint64_t given_back, uint64_t left, uint64_t floor, uint64_t rate);
// The same with the margin given: what must stay left after taking `size`.
bool pinguin_filemem_reuse_above(uint64_t size, uint64_t given_back, uint64_t left, uint64_t margin, uint64_t rate);
// The largest fall of available memory within 10 s seen so far, `left` sampled at `ns`: a burst the app has made, of
// memory that cannot go to the file (the GPU's) included. Memory the file gave back comes back in RAM only above it.
struct pinguin_memory_falls {
    struct { uint64_t second, most; } recent[10];  // the most available in each of the last ten seconds
    uint64_t largest;
};
uint64_t pinguin_filemem_fall(struct pinguin_memory_falls *falls, uint64_t ns, uint64_t left);

// Whether a new private anonymous mapping of `size` bytes should be kept in the file.
bool pinguin_filemem_wanted(uint64_t size);
// Whether memory the guest gives back in place (madvise) should be fresh file pages rather than fresh anonymous memory.
// Anonymous memory stays anonymous unless that would leave too little under the limit (pinguin_filemem_reuse); memory
// kept in the file (`from_file`) comes back in RAM too while more than the largest fall seen stays left.
bool pinguin_filemem_wanted_in_place(uint64_t size, bool from_file);
// Whether new mappings go to the file now: then what the guest gives back of its anonymous memory is worth counting.
bool pinguin_filemem_recycling(void);
// The guest gave back `bytes` of anonymous memory it had written, or of memory kept in the file (`from_file`): new
// mappings may take that much again in RAM, under the margins above.
void pinguin_filemem_recycled(uint64_t bytes, bool from_file);
// Maps fresh memory that reads as zero over [at, at + size), host-page aligned, from the file, with host protection
// `prot`; what was at those addresses is forgotten first. False if the file cannot back it: the range then holds fresh
// anonymous memory instead.
bool pinguin_filemem_map(uint64_t at, uint64_t size, int prot);
// The host pages [at, at + size) are about to be unmapped or replaced: what the file held for them is punched out.
void pinguin_filemem_forget(uint64_t at, uint64_t size);
// Whether any of [at, at + size) is memory kept in the file.
bool pinguin_filemem_backs(uint64_t at, uint64_t size);
// pinguin_host_page_presence, and also present: a page of the file that the system wrote back and dropped, which still
// holds what was written. Pages of anonymous memory hold something only while in memory or compressed.
int pinguin_mm_presence(const void *addr, size_t len, unsigned char *present);
struct pinguin_filemem_stats {
    uint64_t mapped;          // address space mapped from the files now, reservations never touched included
    uint64_t files;           // unlinked backing files currently open
    uint64_t on_disk;         // what the files take on their disk: what was written back and not punched out
    uint64_t punched;         // bytes given back since the start
    uint64_t punch_skipped;   // given-back bytes freed without F_PUNCHHOLE (closed file or nothing on disk)
    uint64_t punch_failures;  // punches the file system refused
    uint64_t punch_ms;        // time spent punching (by a thread of its own, not the guest's)
    uint64_t punch_waiting;   // bytes given back and not punched out yet
    uint64_t punches, punch_longest_ms;
    uint64_t rescued;         // pages reported absent that still held data in the file (pinguin_filemem_rescued)
    uint64_t page_ins;        // the process's major faults: on iOS also the first touch of each page of the file
    uint64_t found_on_disk;   // pages out of memory that pinguin_mm_presence found holding data in the file
    uint64_t refused;         // mappings left anonymous because the file could not take them
    uint64_t reused;          // bytes kept in RAM although the file was wanted: they took back memory given back
    const char *where;        // the file's folder, "unused" or "off"
};
void pinguin_filemem_stats(struct pinguin_filemem_stats *s);
// A copy found `pages` pages that pinguin_mm_presence called absent but that held data: the file system's SEEK_DATA
// missed them.
void pinguin_filemem_rescued(uint64_t pages);
