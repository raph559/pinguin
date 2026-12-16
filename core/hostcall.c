#include "hostcall.h"
#include "dispatch.h"
#include "linux_abi.h"
#include "pinguin.h"
#include "proc.h"
#include "pinguin_signal.h"
#include "syscall.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(offsetof(struct pinguin_call_frame, d) == 64, "frame d");
_Static_assert(offsetof(struct pinguin_call_frame, stack) == 128, "frame stack");
_Static_assert(offsetof(struct pinguin_call_frame, stack_bytes) == 384, "frame stack_bytes");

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

int pinguin_hostcall_frame(const char *sig, const uint64_t gx[8], const uint64_t gd[8], const uint8_t *guest_stack,
                      bool darwin, struct pinguin_call_frame *out) {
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

static const pinguin_native_hostcall *_Atomic table;
static _Atomic size_t table_count;

// Time spent in each host function since the last report (pinguin_native_hostcall_report): a slow one stalls the guest
// thread that called it (a graphics pipeline compiled on first use is the usual stutter).
enum { TIMED = 4096 };
static struct { _Atomic uint64_t calls, ns, max_ns; } timing[TIMED];

// Read by pinguin_fast_hostcall (entry_*.S), which makes a call marked fast from translated code: the table, its size, and
// a byte per call (nonzero: fast). It counts each call and the counter ticks it took (cntvct_el0) per index.
const pinguin_native_hostcall *pinguin_hostcall_table;
size_t pinguin_hostcall_count;
const uint8_t *pinguin_hostcall_fast;
uint64_t pinguin_fast_hostcall_stats[TIMED][2];
_Atomic uint8_t pinguin_fast_hostcall_timing = 1;
static uint8_t fast_flags[TIMED];
static _Atomic(const pinguin_native_hostcall_lifecycle *) lifecycle;

void pinguin_native_set_hostcall_lifecycle(const pinguin_native_hostcall_lifecycle *hooks) {
    atomic_store(&lifecycle, hooks);
}

int pinguin_native_hostcall_owner_pid(const void *owner) {
    return ((const struct pinguin_proc *)owner)->pid;
}

int pinguin_native_hostcall_caller_pid(void) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    return ctx && ctx->thread && ctx->thread->proc ? PROC(ctx)->pid : 0;
}

void pinguin_hostcall_release_owner(const void *owner) {
    const pinguin_native_hostcall_lifecycle *hooks = atomic_load(&lifecycle);
    if (hooks && hooks->ended) hooks->ended(owner);
}

void pinguin_native_set_fast_hostcall_timing(int enabled) {
    atomic_store_explicit(&pinguin_fast_hostcall_timing, enabled != 0, memory_order_relaxed);
}

// Arguments that travel the same way on Linux and Darwin: in registers, none narrower than 32 bits (a Darwin callee
// relies on its caller to extend those).
static bool simple_signature(const char *sig) {
    unsigned general = 0, fp = 0;
    if (!sig || !sig[0]) return false;
    for (const char *t = sig + 1; *t; t++) {
        if (*t == 'c' || *t == 'b' || *t == 'h' || *t == 'H') return false;
        if (*t == 'f' || *t == 'd') fp++;
        else general++;
    }
    return general <= 8 && fp <= 8;
}

void pinguin_native_set_fast_hostcalls(const uint8_t *fast, size_t count) {
    __atomic_store_n(&pinguin_hostcall_fast, NULL, __ATOMIC_RELEASE);
    const pinguin_native_hostcall *calls = atomic_load(&table);
    size_t n = atomic_load(&table_count);
    if (!fast || !calls) return;
    const pinguin_native_hostcall_lifecycle *hooks = atomic_load(&lifecycle);
    for (size_t i = 0; i < TIMED; i++)
        fast_flags[i] = i < count && i < n && fast[i] && simple_signature(calls[i].sig) &&
                        !(hooks && i < hooks->count && hooks->tracked[i]);
    __atomic_store_n(&pinguin_hostcall_fast, fast_flags, __ATOMIC_RELEASE);
}

// Each call's count over the window the last report closed (pinguin_native_hostcall_window_calls).
static uint64_t window_calls[TIMED];

uint64_t pinguin_native_hostcall_window_calls(size_t index) {
    return index < TIMED ? __atomic_load_n(&window_calls[index], __ATOMIC_RELAXED) : 0;
}

static uint64_t counter_hz(void) {
    uint64_t hz = 0;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
#endif
    return hz ? hz : 1000000000u;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void pinguin_native_hostcall_report(char *out, size_t cap, const char *(*name_of)(size_t index)) {
    struct { size_t index; uint64_t calls, ns, max_ns; } top[4] = {{0, 0, 0, 0}};
    uint64_t hz = counter_hz();
    for (size_t i = 0; i < TIMED; i++) {
        uint64_t ns = atomic_exchange(&timing[i].ns, 0);
        uint64_t calls = atomic_exchange(&timing[i].calls, 0), max_ns = atomic_exchange(&timing[i].max_ns, 0);
        // Calls made fast count here too (pinguin_fast_hostcall), with no longest.
        calls += __atomic_exchange_n(&pinguin_fast_hostcall_stats[i][0], 0, __ATOMIC_RELAXED);
        ns += (uint64_t)((double)__atomic_exchange_n(&pinguin_fast_hostcall_stats[i][1], 0, __ATOMIC_RELAXED) * 1e9 / (double)hz);
        __atomic_store_n(&window_calls[i], calls, __ATOMIC_RELAXED);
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

void pinguin_native_set_hostcalls(const pinguin_native_hostcall *calls, size_t count) {
    __atomic_store_n(&pinguin_hostcall_fast, NULL, __ATOMIC_RELEASE);  // marks belong to a table
    __atomic_store_n(&pinguin_hostcall_count, 0, __ATOMIC_RELEASE);
    atomic_store(&table_count, 0);
    atomic_store(&table, calls);
    atomic_store(&table_count, count);
    __atomic_store_n(&pinguin_hostcall_table, calls, __ATOMIC_RELEASE);
    __atomic_store_n(&pinguin_hostcall_count, count < TIMED ? count : TIMED, __ATOMIC_RELEASE);
}

long pinguin_hostcall(pinguin_ctx *ctx) {
    size_t index = ctx->x[16];
    const pinguin_native_hostcall *calls = atomic_load(&table);
    if (!calls || index >= atomic_load(&table_count) || !calls[index].fn) return -PINGUIN_ENOSYS;
    uint64_t gd[8];
    for (int i = 0; i < 8; i++) gd[i] = (uint64_t)ctx->v[i];
    struct pinguin_call_frame frame;
#ifdef __APPLE__
    bool darwin = true;
#else
    bool darwin = false;
#endif
    if (pinguin_hostcall_frame(calls[index].sig, ctx->x, gd, (const uint8_t *)(uintptr_t)ctx->sp, darwin, &frame))
        return -PINGUIN_E2BIG;
    uint64_t ret[2];
    const pinguin_native_hostcall_lifecycle *hooks = atomic_load_explicit(&lifecycle, memory_order_acquire);
    bool tracked = hooks && index < hooks->count && hooks->tracked[index];
    if (tracked && hooks->before) hooks->before(ctx->thread->proc, index, frame.x);
    uint64_t began = now_ns();
    __atomic_add_fetch(&ctx->thread->in_hostcall, 1, __ATOMIC_ACQ_REL);
    pinguin_hostcall_invoke(calls[index].fn, &frame, ret);
    __atomic_sub_fetch(&ctx->thread->in_hostcall, 1, __ATOMIC_ACQ_REL);
    if (tracked && hooks->complete) hooks->complete(ctx->thread->proc, index, ctx->x, ret[0]);
    if (index < TIMED) {
        uint64_t took = now_ns() - began;
        atomic_fetch_add(&timing[index].calls, 1);
        atomic_fetch_add(&timing[index].ns, took);
        uint64_t max = atomic_load(&timing[index].max_ns);
        while (took > max && !atomic_compare_exchange_weak(&timing[index].max_ns, &max, took)) {}
    }
    // PINGUIN_NATIVE_TRACE_HOSTCALLS=1 in the host's environment logs every call, to find the last one before a crash.
    static int trace = -1;
    if (trace < 0) trace = getenv("PINGUIN_NATIVE_TRACE_HOSTCALLS") != NULL;
    if (trace)
        pinguin_log(ctx->thread->proc, "hostcall %zu (0x%llx, 0x%llx) -> 0x%llx", index, (unsigned long long)ctx->x[0],
               (unsigned long long)ctx->x[1], (unsigned long long)ret[0]);
    char r = calls[index].sig[0];
    if (r == 'f') ctx->v[0] = (uint32_t)ret[1];
    else if (r == 'd') ctx->v[0] = ret[1];
    return (long)ret[0];
}
