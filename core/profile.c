// A sampling profiler for guest threads. md_native_thread_report marks the threads that used the processor most as hot;
// a host thread then stops each of them for a moment about 250 times a second to read where it runs, and the next
// report gives, per hot thread, how its samples split between kinds of code and the places it was found most.
#include "profile.h"
#include "host.h"
#include "mm.h"
#include "proc.h"
#include "procs.h"
#include "translate.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { SLOTS = 512, TOP = 8 };
enum { KIND_GUEST = 1, KIND_HOST = 2 };  // in a key's low bits: a guest pc (translated code) or a host pc

struct md_profile {
    uint32_t samples, dropped;
    uint32_t fex_output;      // samples in translated code with no file behind it: FEX's output
    uint64_t fex_added;       // of those, the translator's own words (thousandths, md_cache_added_share)
    struct { uint64_t key; uint32_t n; } slot[SLOTS];
};

static void add(struct md_profile *prof, uint64_t key) {
    prof->samples++;
    size_t i = (size_t)((key >> 6) * 0x9e3779b97f4a7c15ull >> 55) & (SLOTS - 1);
    for (size_t probe = 0; probe < SLOTS; probe++, i = (i + 1) & (SLOTS - 1)) {
        if (prof->slot[i].key == key) { prof->slot[i].n++; return; }
        if (!prof->slot[i].key) { prof->slot[i].key = key; prof->slot[i].n = 1; return; }
    }
    prof->dropped++;
}

static void sample_proc(struct md_proc *p, void *arg) {
    (void)arg;
    pthread_mutex_lock(&p->lock);
    for (struct md_thread *t = p->threads; t; t = t->next) {
        if (!t->profile_hot || !t->host) continue;
        uint64_t pc = md_host_sample_pc(t->host);
        if (!pc) continue;
        bool translated = md_cache_contains(pc);
        uint64_t key = translated ? (md_cache_guest_pc(pc) & ~63ull) | KIND_GUEST : (pc & ~63ull) | KIND_HOST;
        if (!t->profile) t->profile = calloc(1, sizeof(*t->profile));
        if (!t->profile) continue;
        add(t->profile, key);
        char where[8];
        if (translated && !md_mm_describe_pc(key & ~63ull, where, sizeof(where))) {
            t->profile->fex_output++;
            t->profile->fex_added += md_cache_added_share(pc);
        }
    }
    pthread_mutex_unlock(&p->lock);
}

static void *sampler(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec t = {0, 4000000};
        nanosleep(&t, NULL);
        md_procs_for_each(sample_proc, NULL);
    }
    return NULL;
}

static void start_sampler(void) {
    pthread_t thread;
    if (!pthread_create(&thread, NULL, sampler, NULL)) pthread_detach(thread);
}

void md_profile_start(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_sampler);
}

// Kinds of code, as reported.
enum { X86, FEX, LIBS, PINGUIN, KERNEL, HOSTLIBS, KINDS };
static const char *const kind_name[KINDS] = {"x86 code (FEX's)", "FEX", "Linux libraries", "Pinguin", "iOS kernel",
                                             "other host code"};

static int classify(uint64_t key, char *where, size_t cap) {
    uint64_t pc = key & ~63ull;
    if ((key & 3) == KIND_GUEST) {
        if (!md_mm_describe_pc(pc, where, cap)) {
            snprintf(where, cap, "x86 0x%llx", (unsigned long long)pc);  // FEX's code buffer: no file
            return X86;
        }
        const char *slash = strrchr(where, '/');
        memmove(where, slash ? slash + 1 : where, strlen(slash ? slash + 1 : where) + 1);
        return !strncmp(where, "FEX+", 4) ? FEX : LIBS;
    }
    if (!md_host_describe_host_pc(pc, where, cap)) {
        snprintf(where, cap, "host 0x%llx", (unsigned long long)pc);
        return HOSTLIBS;
    }
    if (!strncmp(where, "Pinguin+", 8) || !strncmp(where, "mdlinux+", 8)) return PINGUIN;
    if (!strncmp(where, "libsystem_kernel", 16)) return KERNEL;
    return HOSTLIBS;
}

void md_profile_report(struct md_proc *p, struct md_thread *t) {
    struct md_profile *prof = t->profile;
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
    // How much running FEX's output costs here beyond the output itself: the words the translator added to it.
    if (prof->fex_output >= 20)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; in FEX's output, %u%% of the time on words the translator added",
                      (unsigned)(prof->fex_added / 10 / prof->fex_output));
    md_log(p, "%s", line);
    n = snprintf(line, sizeof(line), "profile tid %d top:", t->tid);
    for (int k = 0; k < TOP && top[k].n && n < (int)sizeof(line) - 80; k++) {
        char where[160];
        classify(top[k].key, where, sizeof(where));
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%%,", where, top[k].n * 100 / prof->samples);
    }
    if (line[n - 1] == ',') line[--n] = 0;
    md_log(p, "%s", line);
    memset(prof, 0, sizeof(*prof));
}
