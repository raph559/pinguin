#include "hostcall.h"
#include "dispatch.h"
#include "linux_abi.h"
#include "mdnative.h"
#include "proc.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(offsetof(struct md_call_frame, d) == 64, "frame d");
_Static_assert(offsetof(struct md_call_frame, stack) == 128, "frame stack");
_Static_assert(offsetof(struct md_call_frame, stack_bytes) == 384, "frame stack_bytes");

static unsigned arg_size(char t) {
    switch (t) {
    case 'c': case 'b': return 1;
    case 'h': case 'H': return 2;
    case 'i': case 'u': case 'f': return 4;
    default: return 8;
    }
}

// Darwin callees rely on the caller extending narrow integers to 32 bits.
static uint64_t extend(char t, uint64_t raw) {
    switch (t) {
    case 'c': return (uint32_t)(int32_t)(int8_t)raw;
    case 'b': return (uint8_t)raw;
    case 'h': return (uint32_t)(int32_t)(int16_t)raw;
    case 'H': return (uint16_t)raw;
    case 'i': case 'u': return (uint32_t)raw;
    default: return raw;
    }
}

int md_hostcall_frame(const char *sig, const uint64_t gx[8], const uint64_t gd[8], const uint8_t *guest_stack,
                      bool darwin, struct md_call_frame *out) {
    memset(out, 0, sizeof(*out));
    unsigned ngrn = 0, nsrn = 0;
    size_t goff = 0, hoff = 0;
    for (const char *t = sig + 1; *t; t++) {
        bool fp = *t == 'f' || *t == 'd';
        uint64_t value;
        if (fp && nsrn < 8) {
            out->d[nsrn] = *t == 'f' ? (uint32_t)gd[nsrn] : gd[nsrn];
            nsrn++;
            continue;
        }
        if (!fp && ngrn < 8) {
            out->x[ngrn] = extend(*t, gx[ngrn]);
            ngrn++;
            continue;
        }
        memcpy(&value, guest_stack + goff, 8);
        goff += 8;
        if (*t == 'f') value = (uint32_t)value;
        else if (!fp) value = extend(*t, value);
        unsigned size = darwin ? arg_size(*t) : 8;
        hoff = (hoff + size - 1) & ~(size_t)(size - 1);
        if (hoff + size > sizeof(out->stack)) return -1;
        memcpy(out->stack + hoff, &value, size);
        hoff += size;
    }
    out->stack_bytes = (hoff + 7) & ~(size_t)7;
    return 0;
}

static const md_native_hostcall *_Atomic table;
static _Atomic size_t table_count;

// Time spent in each host function since the last report (md_native_hostcall_report): a slow one stalls the guest
// thread that called it (a graphics pipeline compiled on first use is the usual stutter).
enum { TIMED = 4096 };
static struct { _Atomic uint64_t calls, ns, max_ns; } timing[TIMED];

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void md_native_hostcall_report(char *out, size_t cap, const char *(*name_of)(size_t index)) {
    struct { size_t index; uint64_t calls, ns, max_ns; } top[4] = {{0, 0, 0, 0}};
    for (size_t i = 0; i < TIMED; i++) {
        uint64_t ns = atomic_exchange(&timing[i].ns, 0);
        uint64_t calls = atomic_exchange(&timing[i].calls, 0), max_ns = atomic_exchange(&timing[i].max_ns, 0);
        if (!calls) continue;
        for (int k = 0; k < 4; k++) {
            if (ns <= top[k].ns) continue;
            memmove(&top[k + 1], &top[k], (3 - (size_t)k) * sizeof(top[0]));
            top[k].index = i;
            top[k].calls = calls;
            top[k].ns = ns;
            top[k].max_ns = max_ns;
            break;
        }
    }
    size_t n = 0;
    out[0] = 0;
    for (int k = 0; k < 4 && top[k].calls && n + 80 < cap; k++) {
        const char *name = name_of ? name_of(top[k].index) : NULL;
        char fallback[24];
        if (!name) {
            snprintf(fallback, sizeof(fallback), "call %zu", top[k].index);
            name = fallback;
        }
        n += (size_t)snprintf(out + n, cap - n, "%s%s %llu x, %.0f ms in all, longest %.0f ms", k ? "; " : "", name,
                              (unsigned long long)top[k].calls, top[k].ns / 1e6, top[k].max_ns / 1e6);
    }
}

void md_native_set_hostcalls(const md_native_hostcall *calls, size_t count) {
    atomic_store(&table_count, 0);
    atomic_store(&table, calls);
    atomic_store(&table_count, count);
}

long md_hostcall(md_ctx *ctx) {
    size_t index = ctx->x[16];
    const md_native_hostcall *calls = atomic_load(&table);
    if (!calls || index >= atomic_load(&table_count) || !calls[index].fn) return -MD_ENOSYS;
    uint64_t gd[8];
    for (int i = 0; i < 8; i++) gd[i] = (uint64_t)ctx->v[i];
    struct md_call_frame frame;
#ifdef __APPLE__
    bool darwin = true;
#else
    bool darwin = false;
#endif
    if (md_hostcall_frame(calls[index].sig, ctx->x, gd, (const uint8_t *)(uintptr_t)ctx->sp, darwin, &frame))
        return -MD_E2BIG;
    uint64_t ret[2];
    uint64_t began = now_ns();
    md_hostcall_invoke(calls[index].fn, &frame, ret);
    if (index < TIMED) {
        uint64_t took = now_ns() - began;
        atomic_fetch_add(&timing[index].calls, 1);
        atomic_fetch_add(&timing[index].ns, took);
        uint64_t max = atomic_load(&timing[index].max_ns);
        while (took > max && !atomic_compare_exchange_weak(&timing[index].max_ns, &max, took)) {}
    }
    // MD_NATIVE_TRACE_HOSTCALLS=1 in the host's environment logs every call, to find the last one before a crash.
    static int trace = -1;
    if (trace < 0) trace = getenv("MD_NATIVE_TRACE_HOSTCALLS") != NULL;
    if (trace)
        md_log(ctx->thread->proc, "hostcall %zu (0x%llx, 0x%llx) -> 0x%llx", index, (unsigned long long)ctx->x[0],
               (unsigned long long)ctx->x[1], (unsigned long long)ret[0]);
    char r = calls[index].sig[0];
    if (r == 'f') ctx->v[0] = (uint32_t)ret[1];
    else if (r == 'd') ctx->v[0] = ret[1];
    return (long)ret[0];
}
