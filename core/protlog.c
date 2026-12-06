#include "protlog.h"
#include "pinguin_signal.h"
#include "proc.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>

enum { ENTRIES = 16384, SHOWN = 5 };
static struct entry { uint64_t start, end; int prot, error, pid; const char *site; } entries[ENTRIES];
static atomic_uint_fast64_t written;

void pinguin_prot_note(const void *at, size_t len, int prot, int error, const char *site) {
    if (prot && !error) return;
    pinguin_ctx *ctx = pinguin_current_ctx();
    uint64_t n = atomic_fetch_add_explicit(&written, 1, memory_order_relaxed);
    entries[n % ENTRIES] = (struct entry){(uintptr_t)at, (uintptr_t)at + len, prot, error,
                                          ctx && ctx->thread ? ctx->thread->proc->pid : 0, site};
}

int pinguin_mprotect_at(void *at, size_t len, int prot, const char *site) {
    int r = mprotect(at, len, prot);
    int error = r ? errno : 0;
    pinguin_prot_note(at, len, prot, error, site);
    if (r) errno = error;
    return r;
}

void pinguin_prot_describe(uint64_t addr, char *out, size_t cap) {
    uint64_t end = atomic_load(&written), first = end > ENTRIES ? end - ENTRIES : 0;
    size_t n = 0;
    int shown = 0;
    out[0] = 0;
    for (uint64_t i = end; i > first && shown < SHOWN && n < cap; i--) {
        const struct entry *e = &entries[(i - 1) % ENTRIES];
        if (addr < e->start || addr >= e->end) continue;
        n += (size_t)snprintf(out + n, cap - n, " [%s, pid %d: 0x%llx-0x%llx to %d, error %d, %llu records ago]",
                              e->site, e->pid, (unsigned long long)e->start, (unsigned long long)e->end, e->prot,
                              e->error, (unsigned long long)(end - i));
        shown++;
    }
    if (!shown) snprintf(out, cap, " nothing in %llu records", (unsigned long long)(end - first));
}
