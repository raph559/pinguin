#define _GNU_SOURCE
#include "codewatch.h"
#include "md_signal.h"
#include "mm.h"
#include "translate.h"
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

// Guest pages with translated code are kept read-only on the host; a write retires their translations.
struct watched { uint64_t page; bool guest_writable; struct watched *next; };
enum { BUCKETS = 4096 };
static struct watched *table[BUCKETS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static inline size_t bucket(uint64_t page) { return (page / md_mm_page()) & (BUCKETS - 1); }

static bool page_writable(struct md_proc *p, uint64_t page) {
    bool w = false;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->nmaps; i++) {
        if (p->maps[i].start <= page && p->maps[i].end > page) { w = p->maps[i].prot & MD_PROT_WRITE; break; }
    }
    pthread_mutex_unlock(&p->lock);
    return w;
}

void md_watch_page(uint64_t page) {
    md_ctx *ctx = md_current_ctx();
    bool writable = ctx ? page_writable(ctx->thread->proc, page) : false;
    pthread_mutex_lock(&lock);
    for (struct watched *w = table[bucket(page)]; w; w = w->next) {
        if (w->page == page) { pthread_mutex_unlock(&lock); return; }
    }
    struct watched *w = malloc(sizeof(*w));
    if (w) {
        *w = (struct watched){page, writable, table[bucket(page)]};
        table[bucket(page)] = w;
    }
    pthread_mutex_unlock(&lock);
    if (writable) mprotect((void *)(uintptr_t)page, md_mm_page(), PROT_READ);
}

static struct watched *take(uint64_t page, bool only_writable) {
    pthread_mutex_lock(&lock);
    for (struct watched **at = &table[bucket(page)]; *at; at = &(*at)->next) {
        struct watched *w = *at;
        if (w->page != page) continue;
        if (only_writable && !w->guest_writable) break;
        *at = w->next;
        pthread_mutex_unlock(&lock);
        return w;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

bool md_watch_write_fault(uint64_t addr) {
    uint64_t page = addr & ~(md_mm_page() - 1);
    struct watched *w = take(page, true);
    if (!w) return false;
    free(w);
    mprotect((void *)(uintptr_t)page, md_mm_page(), PROT_READ | PROT_WRITE);
    md_cache_invalidate_page(page);
    return true;
}

void md_watch_range_changed(uint64_t start, uint64_t end, bool removed, int new_prot) {
    uint64_t pagesz = md_mm_page();
    for (uint64_t page = start & ~(pagesz - 1); page < end; page += pagesz) {
        if (removed) {
            struct watched *w = take(page, false);
            if (w) { free(w); md_cache_invalidate_page(page); }
            continue;
        }
        pthread_mutex_lock(&lock);
        bool found = false;
        for (struct watched *w = table[bucket(page)]; w; w = w->next) {
            if (w->page == page) { w->guest_writable = new_prot & MD_PROT_WRITE; found = true; break; }
        }
        pthread_mutex_unlock(&lock);
        if (found && (new_prot & MD_PROT_WRITE)) mprotect((void *)(uintptr_t)page, pagesz, PROT_READ);
    }
}
