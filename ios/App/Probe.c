#include "Probe.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

enum { THREADS = 6, SECONDS = 3 };

static uint64_t read_tpidr(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}

static void write_tpidr(uint64_t v) { __asm__ volatile("msr tpidr_el0, %0" : : "r"(v)); }

struct worker { uint64_t initial, sentinel, lost_value; atomic_uint lost; };

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static void *work(void *arg) {
    struct worker *w = arg;
    w->initial = read_tpidr();
    uint64_t saved = w->initial;
    write_tpidr(w->sentinel);
    double end = now() + SECONDS;
    volatile uint64_t spin = 0;
    for (unsigned round = 0; now() < end; round++) {
        for (int i = 0; i < 20000; i++) spin += (uint64_t)i;
        if (round % 4 == 0) sched_yield();
        if (round % 16 == 0) usleep(200);
        uint64_t v = read_tpidr();
        if (v != w->sentinel) {
            atomic_fetch_add(&w->lost, 1);
            w->lost_value = v;
            write_tpidr(w->sentinel);
        }
    }
    write_tpidr(saved);
    return NULL;
}

void pinguin_probe_tpidr(char *out, size_t cap) {
    struct worker workers[THREADS] = {{0}};
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
        workers[i].sentinel = 0x5049474e00000000ull | (uint64_t)(i + 1);  // "PIGN" + index
        pthread_create(&threads[i], NULL, work, &workers[i]);
    }
    unsigned lost = 0, nonzero = 0;
    uint64_t initial = 0, lost_value = 0;
    for (int i = 0; i < THREADS; i++) {
        pthread_join(threads[i], NULL);
        lost += atomic_load(&workers[i].lost);
        if (workers[i].initial) { nonzero++; initial = workers[i].initial; }
        if (workers[i].lost_value) lost_value = workers[i].lost_value;
    }
    snprintf(out, cap,
             "TPIDR_EL0 probe: %d threads for %d s, initial value %s (0x%llx on %u threads), written value %s "
             "(lost %u times, last seen 0x%llx)",
             THREADS, SECONDS, nonzero ? "nonzero" : "zero", (unsigned long long)initial, nonzero,
             lost ? "NOT preserved" : "preserved", lost, (unsigned long long)lost_value);
}
