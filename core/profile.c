// A sampling profiler for guest threads. pinguin_native_thread_report marks the threads that used the processor most as hot;
// a host thread then stops each of them for a moment about 250 times a second to read where it runs, and the next
// report gives, per hot thread, how its samples split between kinds of code and the places it was found most.
#include "profile.h"
#include "family.h"
#include "host.h"
#include "jitpool.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "translate.h"
#include "syscall.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

enum { SLOTS = 512, TOP = 8, RECENT = 1024, X86_CHUNKS = 64, X86_FILES = 12, X86_SPOTS = 256, X86_TOP = 12 };  // RECENT: about 4 s of samples
enum { KIND_GUEST = 1, KIND_HOST = 2 };  // in a key's low bits: a guest pc (translated code) or a host pc

struct pinguin_profile {
    struct { uint64_t at_ns, key, callers[3]; } recent[RECENT];  // the last samples, for stalls (pinguin_profile_stall); kept by reports
    uint32_t recent_at;
    uint32_t samples, dropped;
    uint32_t fex_output;      // samples in translated code with no file behind it: FEX's output
    uint64_t fex_added;       // of those, the translator's own words (thousandths, pinguin_cache_added_share)
    uint32_t from_files;      // samples in translated code from files: FEX's C++ (its compiler) and libraries
    uint64_t files_added;     // of those, the translator's own words (thousandths)
    uint64_t files_added_by[PINGUIN_ADDED_KINDS];  // the same split by what the words translate (pinguin_cache_added_where)
    uint64_t pool_x28;        // x28 at the last sample in FEX's code run as it is: FEX's x86 state
    // Samples in FEX's code run as it is, by the x86 address of the instruction their block was running (2 MiB chunks,
    // each with an address seen in it), for which x86 file the time goes to.
    struct { uint64_t chunk, rip; uint32_t n; } x86[X86_CHUNKS];
    uint32_t x86_native, x86_unread;
    uint32_t x86_exact;       // of those, samples whose x86 address came from the block FEX was running (fex_block_rip)
    uint32_t x86_own;         // and those in no block: FEX's own code, its dispatcher
    uint64_t fex_last;        // the last block found around a sample's pc (fex_block_holding)
    struct { uint64_t spot; uint32_t n; } x86_spot[X86_SPOTS];  // exact x86 addresses, by 64 bytes
    uint32_t x86_spot_lost;
    struct { uint64_t key; uint32_t n; } slot[SLOTS];
};

static atomic_bool pc_sampling = true;
static pthread_mutex_t pc_sampling_lock = PTHREAD_MUTEX_INITIALIZER;

bool pinguin_profile_pc_sampling(void) {
    return atomic_load_explicit(&pc_sampling, memory_order_relaxed);
}

static void discard_pc_samples(struct pinguin_proc *p, void *arg) {
    (void)arg;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        free(t->profile);
        t->profile = NULL;
    }
    pthread_mutex_unlock(&p->lock);
}

void pinguin_profile_set_pc_sampling(bool enabled) {
    pthread_mutex_lock(&pc_sampling_lock);
    if (pinguin_profile_pc_sampling() && !enabled) pinguin_procs_for_each(discard_pc_samples, NULL);
    atomic_store_explicit(&pc_sampling, enabled, memory_order_relaxed);
    pthread_mutex_unlock(&pc_sampling_lock);
}

static void add(struct pinguin_profile *prof, uint64_t key) {
    prof->samples++;
    size_t i = (size_t)((key >> 6) * 0x9e3779b97f4a7c15ull >> 55) & (SLOTS - 1);
    for (size_t probe = 0; probe < SLOTS; probe++, i = (i + 1) & (SLOTS - 1)) {
        if (prof->slot[i].key == key) { prof->slot[i].n++; return; }
        if (!prof->slot[i].key) { prof->slot[i].key = key; prof->slot[i].n = 1; return; }
    }
    prof->dropped++;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// FEX's CpuStateFrame starts with its CPUState, whose rip follows InlineJITBlockHeader, DeferredSignalRefCount, pf_raw
// and af_raw (FEXCore/include/FEXCore/Core/CoreState.h; the fill after a call loads gregs from x28 + 0x20). It holds the
// x86 address the thread last looked up in FEX's dispatcher (exits linked to their block do not store it): for a thread
// that went from there into a loop on HotSpot's `jmp $` (eb fe), the jump's address. Other bytes there now mean the
// rewrite never reached FEX's code.
enum { FEX_STATE_RIP = 0x18 };

// Whether the host may read [addr, addr + len) of p's memory: the program's map says so, and so does the host page (a
// page the layer protects for a neighbour must not be read from here).
static bool host_readable(struct pinguin_proc *p, uint64_t addr, uint64_t len) {
    if (!pinguin_mm_readable_locked(p, addr, len)) return false;
    int a = pinguin_host_page_protection(addr), b = pinguin_host_page_protection(addr + len - 1);
    return a >= 0 && b >= 0 && (a & PROT_READ) && (b & PROT_READ);
}

// [addr, addr + len) of p's memory into out where the host may read it, wherever a family member's memory is now: in
// its views aside while another member's is in place (core/family.c), as for a thread sampled just before it gave the
// memory up. Caller holds p->lock.
static bool copy_from(struct pinguin_proc *p, uint64_t addr, void *out, uint64_t len) {
    if (!pinguin_mm_readable_locked(p, addr, len)) return false;
    int r = pinguin_family_copy(p, addr, out, len, PINGUIN_FAMILY_WAIT | PINGUIN_FAMILY_CHECK);
    if (r != -2) return r == 1;
    if (!host_readable(p, addr, len)) return false;
    memcpy(out, (const void *)(uintptr_t)addr, (size_t)len);
    return true;
}

static void note_x86(struct pinguin_profile *prof, uint64_t rip) {
    uint64_t chunk = (rip >> 21) + 1;
    size_t i = (size_t)(chunk * 0x9e3779b97f4a7c15ull >> 58) & (X86_CHUNKS - 1);
    for (size_t probe = 0; probe < X86_CHUNKS; probe++, i = (i + 1) & (X86_CHUNKS - 1)) {
        if (prof->x86[i].chunk == chunk) { prof->x86[i].n++; return; }
        if (!prof->x86[i].chunk) { prof->x86[i].chunk = chunk; prof->x86[i].rip = rip; prof->x86[i].n = 1; return; }
    }
    prof->x86_unread++;
}

// FEX's code blocks start with a JITCodeHeader {uint32 OffsetToBlockTail} and end with a JITCodeTail; each block stores
// its start in CPUState.InlineJITBlockHeader (x28 + 0) when it is entered (FEXCore/Source/Interface/Core/CPUBackend.h,
// JIT.cpp EmitEntryPoint). The tail's RIP entries are pairs of host and x86 distances, encoded as vl64pair
// (FEXCore/Source/Utils/variable_length_integer.h); walking them up to pc gives the x86 instruction the sample is in, as
// ContextImpl::RestoreRIPFromHostPC does.
struct fex_tail { uint64_t size, rip, guest_size; uint32_t entries, entries_at; };

static bool in_pool(uint64_t addr, uint64_t len) { return pinguin_jit_native(addr) && pinguin_jit_native(addr + len - 1); }

// The tail of the block that starts at begin, if that is a block of FEX's code holding pc.
static bool fex_block_tail(uint64_t begin, uint64_t pc, struct fex_tail *tail, uint64_t *at) {
    if (!in_pool(begin, 4)) return false;
    uint32_t to_tail = *(const uint32_t *)(uintptr_t)begin;
    *at = begin + to_tail;
    if (to_tail < 8 || (*at & 7) || *at <= pc || !in_pool(*at, sizeof(*tail))) return false;
    memcpy(tail, (const void *)(uintptr_t)*at, sizeof(*tail));
    return pc >= begin && pc - begin < tail->size && tail->size > to_tail && tail->size <= (64u << 20) &&
           tail->entries_at >= sizeof(*tail) && tail->entries_at <= 256 && !(tail->entries_at & 3) &&
           tail->entries && tail->entries < 65536;
}

// The block holding a pc that the block x28 names does not hold: FEX writes its blocks one after another, so it is the
// nearest header before pc whose tail lies past pc and whose size reaches past it. FEX_SCAN bytes back at most, and
// not past the start of pc's code allocation. 0 when none: FEX's own code, its dispatcher (Dispatcher.cpp, the
// lookup of each indirect jump's block) and the like.
enum { FEX_SCAN = 128 * 1024 };

static uint64_t fex_block_holding(uint64_t pc) {
    uint64_t offset, size, lowest = pc > FEX_SCAN ? pc - FEX_SCAN : 0;
    if (pinguin_jit_offset(pc, &offset, &size) && pc - offset > lowest) lowest = pc - offset;
    struct fex_tail tail;
    uint64_t at;
    for (uint64_t c = pc & ~3ull; c >= lowest && c >= 4; c -= 4)
        if (fex_block_tail(c, pc, &tail, &at)) return c;
    return 0;
}

// The x86 instruction a sample at pc in FEX's code run as it is was in: from the block x28 says the thread entered
// last, else from the block found around pc (a thread that left its block without entering another one: a call's
// return, FEX's helpers), the last one found first. False for a pc in no block.
static bool fex_block_rip(struct pinguin_proc *p, struct pinguin_profile *prof, uint64_t pc, uint64_t x28, uint64_t *rip) {
    uint64_t begin = 0;
    struct fex_tail tail;
    uint64_t at;
    if (x28 && p && !copy_from(p, x28, &begin, 8)) begin = 0;
    if (!begin || !fex_block_tail(begin, pc, &tail, &at)) {
        begin = prof && prof->fex_last && fex_block_tail(prof->fex_last, pc, &tail, &at) ? prof->fex_last
                                                                                       : fex_block_holding(pc);
        if (!begin || !fex_block_tail(begin, pc, &tail, &at)) return false;
        if (prof) prof->fex_last = begin;
    }
    uint64_t entry = at + tail.entries_at, host = begin, x86 = tail.rip;
    for (uint32_t i = 0; i < tail.entries && i < 65536; i++) {
        if (!in_pool(entry, 1)) return false;
        const uint8_t *b = (const uint8_t *)(uintptr_t)entry;
        int64_t dh, dx;
        size_t size;
        if (!(b[0] & 0x80)) {  // vl8: host (4 bits, in words, minus one), x86 (3 bits, minus one), type 0
            dh = (int64_t)(((b[0] & 15) + 1) << 2);
            dx = ((b[0] >> 4) & 7) + 1;
            size = 1;
        } else if ((b[0] >> 6) == 2) {  // vl16: x86 (signed 6 bits), type 0b10; then host in words (signed byte)
            if (!in_pool(entry, 2)) return false;
            dx = (int64_t)((int8_t)(uint8_t)(b[0] << 2) >> 2);
            dh = (int64_t)(int8_t)b[1] * 4;
            size = 2;
        } else if (b[0] == 0xc0) {  // vl32: type byte, two signed 32-bit values
            if (!in_pool(entry, 9)) return false;
            int32_t h, x;
            memcpy(&h, b + 1, 4);
            memcpy(&x, b + 5, 4);
            dh = h;
            dx = x;
            size = 9;
        } else {  // vl64
            if (!in_pool(entry, 17)) return false;
            memcpy(&dh, b + 1, 8);
            memcpy(&dx, b + 9, 8);
            size = 17;
        }
        entry += size;
        if (pc < host + (uint64_t)dh) break;
        host += (uint64_t)dh;
        x86 += (uint64_t)dx;
    }
    *rip = x86;
    return true;
}

bool pinguin_profile_fex_rip(uint64_t pc, uint64_t *rip) { return fex_block_rip(NULL, NULL, pc, 0, rip); }

static void note_x86_spot(struct pinguin_profile *prof, uint64_t rip) {
    uint64_t spot = (rip & ~63ull) | 1;
    size_t i = (size_t)((spot >> 6) * 0x9e3779b97f4a7c15ull >> 56) & (X86_SPOTS - 1);
    for (size_t probe = 0; probe < X86_SPOTS; probe++, i = (i + 1) & (X86_SPOTS - 1)) {
        if (prof->x86_spot[i].spot == spot) { prof->x86_spot[i].n++; return; }
        if (!prof->x86_spot[i].spot) { prof->x86_spot[i].spot = spot; prof->x86_spot[i].n = 1; return; }
    }
    prof->x86_spot_lost++;
}

static void sample_proc(struct pinguin_proc *p, void *arg) {
    (void)arg;
    pthread_mutex_lock(&p->lock);
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        if (!t->profile_hot || !t->host) continue;
        uint64_t x28, callers[3];
        uint64_t pc = pinguin_host_sample_pc(t->host, &x28, callers);
        if (!pc) continue;
        bool translated = pinguin_cache_contains(pc);
        uint64_t key = translated ? (pinguin_cache_guest_pc(pc) & ~63ull) | KIND_GUEST : (pc & ~63ull) | KIND_HOST;
        if (!t->profile) t->profile = calloc(1, sizeof(*t->profile));
        if (!t->profile) continue;
        add(t->profile, key);
        if (pinguin_jit_native(pc)) {
            t->profile->pool_x28 = x28;
            t->profile->x86_native++;
            uint64_t rip;
            if (fex_block_rip(p, t->profile, pc, x28, &rip)) {
                t->profile->x86_exact++;
                note_x86(t->profile, rip);
                note_x86_spot(t->profile, rip);
            } else {
                // The x86 address in FEX's state is the last one it stored, which can be far behind (the RIP of
                // build 355's Tomb Raider spin was a function the loop was not in): not counted for any file.
                t->profile->x86_own++;
            }
        }
        t->profile->recent[t->profile->recent_at % RECENT].at_ns = now_ns();
        t->profile->recent[t->profile->recent_at % RECENT].key = key;
        memcpy(t->profile->recent[t->profile->recent_at % RECENT].callers, callers, sizeof(callers));
        t->profile->recent_at++;
        char where[8];
        if (translated && !(key & ~63ull)) continue;  // no guest PC, e.g. the return trampoline
        if (translated && !pinguin_mm_describe_pc(key & ~63ull, where, sizeof(where))) {
            t->profile->fex_output++;
            t->profile->fex_added += pinguin_cache_added_share(pc);
        } else if (translated) {
            unsigned share;
            enum pinguin_added_kind kind = pinguin_cache_added_where(pc, &share);
            t->profile->from_files++;
            t->profile->files_added += share;
            t->profile->files_added_by[kind] += share;
        }
    }
    pthread_mutex_unlock(&p->lock);
}

static void *sampler(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec t = {0, 4000000};
        nanosleep(&t, NULL);
        pinguin_jit_sample_compiler();
        pthread_mutex_lock(&pc_sampling_lock);
        if (pinguin_profile_pc_sampling()) pinguin_procs_for_each(sample_proc, NULL);
        pthread_mutex_unlock(&pc_sampling_lock);
    }
    return NULL;
}

static void start_sampler(void) {
    pthread_t thread;
    if (!pthread_create(&thread, NULL, sampler, NULL)) pthread_detach(thread);
}

void pinguin_profile_start(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_sampler);
}

// Kinds of code, as reported.
enum { X86, FEX, LIBS, PINGUIN, KERNEL, HOSTLIBS, KINDS };
static const char *const kind_name[KINDS] = {"x86 code (FEX's)", "FEX", "Linux libraries", "Pinguin", "iOS kernel",
                                             "other host code"};

// The start of this image's name as pinguin_host_describe_host_pc gives it ("Name+"): the engine is linked into the
// app, whatever the app is called.
static char own_image[96];

static void find_own_image(void) {
    char where[160];
    if (!pinguin_host_describe_host_pc((uint64_t)(uintptr_t)&find_own_image, where, sizeof(where))) return;
    char *plus = strchr(where, '+');
    if (plus && (size_t)(plus + 1 - where) < sizeof(own_image)) memcpy(own_image, where, (size_t)(plus + 1 - where));
}

static int classify(uint64_t key, char *where, size_t cap) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_own_image);
    uint64_t pc = key & ~63ull;
    if ((key & 3) == KIND_GUEST) {
        if (!pc) {
            snprintf(where, cap, "translation cache (no guest PC)");
            return PINGUIN;
        }
        if (!pinguin_mm_describe_pc(pc, where, cap)) {
            snprintf(where, cap, "x86 0x%llx", (unsigned long long)pc);  // FEX's code buffer: no file
            return X86;
        }
        const char *slash = strrchr(where, '/');
        memmove(where, slash ? slash + 1 : where, strlen(slash ? slash + 1 : where) + 1);
        return !strncmp(where, "FEX+", 4) ? FEX : LIBS;
    }
    if (pinguin_jit_native(pc)) {
        // FEX's code run as it is; with its offset into the allocation that holds it (FEX's dispatcher is one of 16 KiB).
        uint64_t offset, size;
        if (pinguin_jit_offset(pc, &offset, &size))
            snprintf(where, cap, "FEX output 0x%llx (+0x%llx of %llu KiB)", (unsigned long long)pc,
                     (unsigned long long)offset, (unsigned long long)(size >> 10));
        else
            snprintf(where, cap, "FEX output 0x%llx", (unsigned long long)pc);
        return X86;
    }
    if (!pinguin_host_describe_host_pc(pc, where, cap)) {
        snprintf(where, cap, "host 0x%llx", (unsigned long long)pc);
        return HOSTLIBS;
    }
    if (own_image[0] && !strncmp(where, own_image, strlen(own_image))) return PINGUIN;
    if (!strncmp(where, "libsystem_kernel", 16)) return KERNEL;
    return HOSTLIBS;
}

void pinguin_profile_describe_x86(struct pinguin_proc *p, uint64_t x28, uint64_t pc, char *out, size_t cap) {
    uint64_t rip;
    const char *which = "x86 rip";
    if (pc && fex_block_rip(p, NULL, pc, x28, &rip)) {
        which = "x86 rip (of its block)";
    } else if (x28 && copy_from(p, x28 + FEX_STATE_RIP, &rip, 8)) {
        // The last x86 address FEX stored, which can be far behind the code that runs.
        which = "x86 rip (the last FEX stored, not of a block)";
    } else {
        snprintf(out, cap, "x86 state at 0x%llx, unreadable", (unsigned long long)x28);
        return;
    }
    uint64_t host_rip = pinguin_mm_low_to_host(p, rip);
    int n = snprintf(out, cap, "%s 0x%llx", which, (unsigned long long)rip);
    uint8_t b[16];
    if (copy_from(p, host_rip, b, sizeof(b))) {
        n += snprintf(out + n, cap - (size_t)n, ", bytes");
        for (int k = 0; k < 16 && n > 0 && (size_t)n < cap - 4; k++) n += snprintf(out + n, cap - (size_t)n, " %02x", b[k]);
    } else {
        n += snprintf(out + n, cap - (size_t)n, ", bytes unreadable");
    }
    char holds[256];
    pinguin_mm_describe_page_locked(p, host_rip, holds, sizeof(holds));
    if (n > 0 && (size_t)n < cap)
        snprintf(out + n, cap - (size_t)n, "; its host page holds%s, host protection %d", holds[0] ? holds : " nothing",
                 pinguin_host_page_protection(host_rip));
}

// What holds x86 address rip: its file's name, or the kind of memory. Caller holds p->lock.
static void x86_place(struct pinguin_proc *p, uint64_t rip, char *out, size_t cap) {
    uint64_t host = pinguin_mm_low_to_host(p, rip);
    char where[PINGUIN_PATH_MAX + 32];
    if (pinguin_mm_describe_pc(host, where, sizeof(where))) {
        char *off = strstr(where, "+0x"), *next;
        while (off && (next = strstr(off + 1, "+0x"))) off = next;
        if (off) *off = 0;
        const char *slash = strrchr(where, '/');
        snprintf(out, cap, "%s", slash ? slash + 1 : where);
        return;
    }
    for (size_t i = 0; i < p->nmaps; i++) {
        const struct pinguin_mapping *m = &p->maps[i];
        if (host < m->start || host >= m->end) continue;
        snprintf(out, cap, "%s", m->wx ? "code written at run time" : (m->prot & PINGUIN_PROT_EXEC) ? "other executable memory" : "memory not executable");
        return;
    }
    snprintf(out, cap, "unmapped");
}

// The x86 instruction at rip as "file+0xoffset", or the kind of memory and the address. Caller holds p->lock.
static void x86_spot_name(struct pinguin_proc *p, uint64_t rip, char *out, size_t cap) {
    uint64_t host = pinguin_mm_low_to_host(p, rip);
    char where[PINGUIN_PATH_MAX + 32];
    if (pinguin_mm_describe_pc(host, where, sizeof(where))) {
        const char *slash = strrchr(where, '/');
        snprintf(out, cap, "%s", slash ? slash + 1 : where);
        return;
    }
    char kind[64];
    x86_place(p, rip, kind, sizeof(kind));
    snprintf(out, cap, "%s 0x%llx", kind, (unsigned long long)rip);
}

// The 64-byte stretches of x86 code the thread's samples in FEX's code fell in most (fex_block_rip).
static void report_x86_spots(struct pinguin_proc *p, struct pinguin_thread *t, struct pinguin_profile *prof) {
    struct { uint64_t spot; uint32_t n; } top[X86_TOP] = {{0, 0}};
    for (int i = 0; i < X86_SPOTS; i++) {
        if (!prof->x86_spot[i].n) continue;
        for (int k = 0; k < X86_TOP; k++) {
            if (prof->x86_spot[i].n <= top[k].n) continue;
            memmove(&top[k + 1], &top[k], (X86_TOP - 1 - (size_t)k) * sizeof(top[0]));
            top[k].n = prof->x86_spot[i].n;
            top[k].spot = prof->x86_spot[i].spot;
            break;
        }
    }
    char line[900];
    int n = snprintf(line, sizeof(line), "profile tid %d x86 code most run (64 bytes from):", t->tid);
    for (int k = 0; k < X86_TOP && top[k].n && n < (int)sizeof(line) - 100; k++) {
        char name[96];
        x86_spot_name(p, top[k].spot & ~63ull, name, sizeof(name));
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", name, top[k].n * 100 / prof->x86_native);
    }
    if (line[n - 1] == ',') line[--n] = 0;
    pinguin_log(p, "%s", line);
}

// Which x86 files FEX's code run as it is spent the thread's samples on: by the x86 instruction each sample was in when
// the block FEX ran tells it, else by the address FEX last looked up.
static void report_x86_files(struct pinguin_proc *p, struct pinguin_thread *t, struct pinguin_profile *prof) {
    struct { char name[64]; uint32_t n; } files[X86_FILES + 1];
    int count = 0;
    uint32_t other = 0;
    for (int i = 0; i < X86_CHUNKS; i++) {
        if (!prof->x86[i].n) continue;
        char name[64];
        x86_place(p, prof->x86[i].rip, name, sizeof(name));
        int k = 0;
        while (k < count && strcmp(files[k].name, name)) k++;
        if (k == count) {
            if (count == X86_FILES) { other += prof->x86[i].n; continue; }
            memcpy(files[count].name, name, sizeof(name));
            files[count++].n = 0;
        }
        files[k].n += prof->x86[i].n;
    }
    for (int i = 1; i < count; i++)
        for (int k = i; k > 0 && files[k].n > files[k - 1].n; k--) {
            files[X86_FILES] = files[k];
            files[k] = files[k - 1];
            files[k - 1] = files[X86_FILES];
        }
    char line[640];
    int n = snprintf(line, sizeof(line), "profile tid %d in FEX's code run as it is (%u%% of samples, %u%% of them placed "
                     "exactly, %u%% in FEX's own code: its dispatcher), by x86 file:", t->tid,
                     prof->x86_native * 100 / prof->samples, prof->x86_exact * 100 / prof->x86_native,
                     prof->x86_own * 100 / prof->x86_native);
    for (int k = 0; k < count && n < (int)sizeof(line) - 80; k++)
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", files[k].name, files[k].n * 100 / prof->x86_native);
    if (other && n < (int)sizeof(line) - 40) n += snprintf(line + n, sizeof(line) - (size_t)n, " others %u%%,", other * 100 / prof->x86_native);
    if (prof->x86_unread && n < (int)sizeof(line) - 40)
        n += snprintf(line + n, sizeof(line) - (size_t)n, " unread %u%%,", prof->x86_unread * 100 / prof->x86_native);
    if (line[n - 1] == ',') line[--n] = 0;
    pinguin_log(p, "%s", line);
}

void pinguin_profile_report(struct pinguin_proc *p, struct pinguin_thread *t) {
    struct pinguin_profile *prof = t->profile;
    if (!prof || prof->samples < 20) return;
    uint32_t by_kind[KINDS] = {0};
    struct { uint32_t n; uint64_t key; } top[TOP] = {{0, 0}};
    for (size_t i = 0; i < SLOTS; i++) {
        if (!prof->slot[i].key) continue;
        char where[160];
        by_kind[classify(prof->slot[i].key, where, sizeof(where))] += prof->slot[i].n;
        for (int k = 0; k < TOP; k++) {
            if (prof->slot[i].n <= top[k].n) continue;
            memmove(&top[k + 1], &top[k], (TOP - 1 - (size_t)k) * sizeof(top[0]));
            top[k].n = prof->slot[i].n;
            top[k].key = prof->slot[i].key;
            break;
        }
    }
    char line[640];
    int n = snprintf(line, sizeof(line), "profile pid %d tid %d (%s): %u samples:", p->pid, t->tid,
                     t->name[0] ? t->name : "?", prof->samples);
    for (int k = 0; k < KINDS && n < (int)sizeof(line) - 40; k++)
        if (by_kind[k]) n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", kind_name[k], by_kind[k] * 100 / prof->samples);
    if (line[n - 1] == ',') line[--n] = 0;
    // This subset excludes the FEX code running directly in the native pool.
    if (prof->fex_output >= 20)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; translated anonymous code (%u samples), %u%% on added words",
                      prof->fex_output, (unsigned)(prof->fex_added / 10 / prof->fex_output));
    // The same for translated code from files (FEX's compiler, libraries): what translating C++ costs beyond itself.
    if (prof->from_files >= 20)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; in translated code from files, %u%% on added words",
                      (unsigned)(prof->files_added / 10 / prof->from_files));
    pinguin_log(p, "%s", line);
    // Which of the translator's patterns those added words belong to, in % of the time in translated code from files.
    if (prof->from_files >= 20) {
        n = snprintf(line, sizeof(line), "profile tid %d added words:", t->tid);
        for (int k = 1; k < PINGUIN_ADDED_KINDS && n < (int)sizeof(line) - 40; k++) {
            unsigned pct = (unsigned)(prof->files_added_by[k] / 10 / prof->from_files);
            if (pct) n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", pinguin_added_kind_name[k], pct);
        }
        if (line[n - 1] == ',') line[--n] = 0;
        if (line[n - 1] != ':') pinguin_log(p, "%s", line);
    }
    n = snprintf(line, sizeof(line), "profile tid %d top:", t->tid);
    for (int k = 0; k < TOP && top[k].n && n < (int)sizeof(line) - 80; k++) {
        char where[160];
        classify(top[k].key, where, sizeof(where));
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", where, top[k].n * 100 / prof->samples);
    }
    if (line[n - 1] == ',') line[--n] = 0;
    pinguin_log(p, "%s", line);
    if (prof->x86_native >= 20) report_x86_files(p, t, prof);
    if (prof->x86_exact >= 20) report_x86_spots(p, t, prof);
    // A thread that spends most of its time on one line of FEX's code run as it is spins there (a hang): its 16 words
    // tell what it waits on.
    uint64_t hot = top[0].key & ~63ull;
    if ((top[0].key & 3) == KIND_HOST && top[0].n * 2 >= prof->samples && pinguin_jit_native(hot) && pinguin_jit_native(hot + 63)) {
        const uint32_t *w = (const uint32_t *)(uintptr_t)hot;
        n = snprintf(line, sizeof(line), "profile tid %d spins in FEX's code at 0x%llx:", t->tid, (unsigned long long)hot);
        for (int k = 0; k < 16 && n < (int)sizeof(line) - 10; k++) n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", w[k]);
        pinguin_log(p, "%s", line);
        char x86[400];
        // The middle of the hottest 64 bytes: their start can lie in the block before.
        pinguin_profile_describe_x86(p, prof->pool_x28, hot + 32, x86, sizeof(x86));
        pinguin_log(p, "profile tid %d spins with %s", t->tid, x86);
    }
    prof->samples = prof->dropped = prof->fex_output = prof->from_files = 0;
    prof->x86_native = prof->x86_unread = prof->x86_exact = prof->x86_own = prof->x86_spot_lost = 0;
    memset(prof->x86, 0, sizeof(prof->x86));
    memset(prof->x86_spot, 0, sizeof(prof->x86_spot));
    prof->fex_added = prof->files_added = 0;
    memset(prof->files_added_by, 0, sizeof(prof->files_added_by));
    memset(prof->slot, 0, sizeof(prof->slot));
}

void pinguin_profile_stall(struct pinguin_proc *p, struct pinguin_thread *caller, uint64_t waited) {
    static _Atomic uint64_t last_ns;
    uint64_t now = now_ns(), since = now - waited;
    if (waited < 150000000u || now - atomic_load(&last_ns) < 250000000u) return;  // at most four a second
    atomic_store(&last_ns, now);
    // Time the app had the game paused (its menu) is no freeze of the game's: said as such, and nothing more when it
    // is most of the wait.
    uint64_t paused = pinguin_paused_ns(since, now);
    if (paused * 2 >= waited) {
        pinguin_log(p, "stall: tid %d waited %llu ms for a frame, %llu ms of it while the app paused the game",
                    caller->tid, (unsigned long long)(waited / 1000000), (unsigned long long)(paused / 1000000));
        return;
    }
    pthread_mutex_lock(&p->lock);
    char line[640];
    int n = paused ? snprintf(line, sizeof(line), "stall: tid %d waited %llu ms for a frame (%llu ms of it paused by the app);",
                              caller->tid, (unsigned long long)(waited / 1000000), (unsigned long long)(paused / 1000000))
                   : snprintf(line, sizeof(line), "stall: tid %d waited %llu ms for a frame;", caller->tid,
                              (unsigned long long)(waited / 1000000));
    for (struct pinguin_thread *t = p->threads; t && n < (int)sizeof(line) - 120; t = t->next) {
        struct pinguin_profile *prof = t->profile;
        if (!prof) continue;
        uint32_t by_kind[KINDS] = {0}, total = 0, best = 0;
        uint64_t best_key = 0;
        struct { uint64_t key; uint32_t n; } seen[16] = {{0, 0}};
        uint32_t count = prof->recent_at < RECENT ? prof->recent_at : RECENT;
        for (uint32_t i = 0; i < count; i++) {
            if (prof->recent[i].at_ns < since) continue;
            char where[160];
            by_kind[classify(prof->recent[i].key, where, sizeof(where))]++;
            total++;
            for (int k = 0; k < 16; k++) {
                if (seen[k].key && seen[k].key != prof->recent[i].key) continue;
                seen[k].key = prof->recent[i].key;
                if (++seen[k].n > best) { best = seen[k].n; best_key = seen[k].key; }
                break;
            }
        }
        if (total < 5) continue;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " tid %d%s:", t->tid, t == caller ? " (this one)" : "");
        for (int k = 0; k < KINDS; k++)
            if (by_kind[k] * 10 >= total)
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%", kind_name[k], by_kind[k] * 100 / total);
        char where[160];
        classify(best_key, where, sizeof(where));
        n += snprintf(line + n, sizeof(line) - (size_t)n, ", most at %s;", where);
    }
    pinguin_log(p, "%s", line);
    // Where the waiting thread's own time went: the dump below shows it in this report's call, not what it waited in.
    char calls[640];
    pinguin_thread_recent_calls(caller, since, calls, sizeof(calls));
    pinguin_log(p, "stall: tid %d over those %llu ms: %s", caller->tid, (unsigned long long)(waited / 1000000), calls);
    // A sampled thread that was mostly in a kernel wait outside any system call of the guest's: who called it there
    // (a lock of the layer's, the GPU driver, the system's), by the callers seen most with its commonest wait.
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        struct pinguin_profile *prof = t->profile;
        if (!prof) continue;
        uint32_t count = prof->recent_at < RECENT ? prof->recent_at : RECENT, kernel = 0, total = 0;
        struct { uint64_t callers[3]; uint32_t n; } seen[8];
        memset(seen, 0, sizeof(seen));
        for (uint32_t i = 0; i < count; i++) {
            if (prof->recent[i].at_ns < since) continue;
            total++;
            char where[160];
            if (classify(prof->recent[i].key, where, sizeof(where)) != KERNEL || !prof->recent[i].callers[0]) continue;
            kernel++;
            for (int k = 0; k < 8; k++) {
                if (seen[k].n && memcmp(seen[k].callers, prof->recent[i].callers, sizeof(seen[k].callers))) continue;
                memcpy(seen[k].callers, prof->recent[i].callers, sizeof(seen[k].callers));
                seen[k].n++;
                break;
            }
        }
        if (total < 5 || kernel * 2 < total) continue;
        int best = 0;
        for (int k = 1; k < 8; k++) if (seen[k].n > seen[best].n) best = k;
        char line[600];
        int n = snprintf(line, sizeof(line), "stall:   tid %d (%s) in the kernel %u%% of the time, %u%% of that from",
                         t->tid, t->name[0] ? t->name : "?", kernel * 100 / total, seen[best].n * 100 / kernel);
        for (int i = 0; i < 3 && seen[best].callers[i] && n < (int)sizeof(line) - 170; i++) {
            char where[160];
            if (!pinguin_host_describe_host_pc(seen[best].callers[i], where, sizeof(where)))
                snprintf(where, sizeof(where), "host 0x%llx", (unsigned long long)seen[best].callers[i]);
            n += snprintf(line + n, sizeof(line) - (size_t)n, "%s %s", i ? " <" : "", where);
        }
        pinguin_log(p, "%s", line);
    }
    // What every thread that is blocked now waits in, and who called: the thread a stalled one waits on shows here.
    for (struct pinguin_thread *t = p->threads; t; t = t->next) {
        char wait[400];
        pinguin_thread_wait_where(p, t, wait, sizeof(wait));
        if (wait[0]) pinguin_log(p, "stall:   tid %d (%s)%s", t->tid, t->name[0] ? t->name : "?", wait);
    }
    pthread_mutex_unlock(&p->lock);
}
