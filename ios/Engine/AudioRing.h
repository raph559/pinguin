// One producer per ring and one render thread. No allocation, locks or logging while rendering.
#pragma once
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum { AUDIO_CAPACITY = 4096, AUDIO_RESERVE = 1440 };  // 85 ms of space, 30 ms to start at 48 kHz

struct audio_ring {
    int16_t pcm[AUDIO_CAPACITY][2];
    _Atomic uint64_t written, played;
    _Atomic uint64_t end_at;  // close drains even a short tail, until a new write advances the cursor
    bool running, recovering;  // render thread only
    int pressure;
    _Atomic uint64_t dropped, underruns, missing, stretched, shortened;
};

static inline size_t audio_space(struct audio_ring *r) {
    uint64_t at = atomic_load_explicit(&r->written, memory_order_relaxed);
    return AUDIO_CAPACITY - (at - atomic_load_explicit(&r->played, memory_order_acquire));
}

static inline void audio_write(struct audio_ring *r, const void *pcm, size_t frames) {
    if (!pcm) {
        atomic_store(&r->end_at, atomic_load(&r->written));
        return;
    }
    size_t space = audio_space(r);
    if (frames > space) {
        atomic_fetch_add(&r->dropped, frames - space);
        frames = space;
    }
    uint64_t at = atomic_load_explicit(&r->written, memory_order_relaxed);
    size_t start = at % AUDIO_CAPACITY, first = AUDIO_CAPACITY - start;
    if (first > frames) first = frames;
    memcpy(r->pcm[start], pcm, first * 4);
    if (frames > first) memcpy(r->pcm, (const uint8_t *)pcm + first * 4, (frames - first) * 4);
    atomic_store_explicit(&r->written, at + frames, memory_order_release);
}

// Render into two non-interleaved float channels. A second source can mix into the same output.
static inline unsigned audio_render(struct audio_ring *r, float *left, float *right, unsigned count, bool add) {
    uint64_t from = atomic_load_explicit(&r->played, memory_order_relaxed);
    uint64_t written = atomic_load_explicit(&r->written, memory_order_acquire);
    bool ended = atomic_load(&r->end_at) == written;
    unsigned ready = (unsigned)(written - from);
    unsigned reserve = count > AUDIO_RESERVE && count <= AUDIO_CAPACITY ? count : AUDIO_RESERVE;
    if (!r->running && !ended && ready < reserve) ready = 0;
    unsigned n = ready < count ? ready : count;
    if (n) r->running = true;
    if (n < count && !ended) {
        if (r->running) {
            atomic_fetch_add(&r->underruns, 1);
            r->recovering = true;
        }
        if (r->recovering) atomic_fetch_add(&r->missing, count - n);
    } else {
        r->recovering = false;
    }
    if (n < count || (ended && ready == count)) r->running = false;

    // Hardware and guest clocks drift independently. After 50 ms consistently near one
    // watermark, spread a one-frame correction over a callback. Leave short bursts alone.
    int adjust = 0;
    if (!r->running || ended || n < 2) r->pressure = 0;
    else if (ready - n < 240) r->pressure = (r->pressure < 0 ? r->pressure : 0) - (int)n;
    else if (ready - n > 1920 || ready > AUDIO_CAPACITY - 480) r->pressure = (r->pressure > 0 ? r->pressure : 0) + (int)n;
    else r->pressure = 0;
    if (r->pressure <= -2400 || r->pressure >= 2400) {
        adjust = r->pressure < 0 ? -1 : 1;
        atomic_fetch_add(adjust < 0 ? &r->stretched : &r->shortened, 1);
        r->pressure = 0;
    }

    float *output[] = {left, right};
    for (unsigned c = 0; c < 2; c++) {
        float *out = output[c];
        for (unsigned i = 0; i < n; i++) {
            uint64_t index = from + i;
            float v = r->pcm[index % AUDIO_CAPACITY][c];
            if (adjust && i) {
                float next = r->pcm[(index + adjust) % AUDIO_CAPACITY][c];
                v += (next - v) * ((float)i / (float)(n - 1));
            }
            v *= 1.0f / 32768.0f;
            if (add) {
                v += out[i];
                v = v < -1 ? -1 : v > 1 ? 1 : v;
            }
            out[i] = v;
        }
        if (!add && n < count) memset(out + n, 0, (count - n) * sizeof(float));
    }
    atomic_store_explicit(&r->played, from + n + adjust, memory_order_release);
    return n;
}

// Both producers are stopped when publishing a transition. Only the render
// thread advances played, even if iOS suspended callbacks throughout the pause.
struct audio_gate {
    _Atomic uint64_t epoch, card_end, raw_end;
    uint64_t seen;
};

static inline void audio_pause(struct audio_gate *g, struct audio_ring *card, struct audio_ring *raw, bool paused) {
    uint64_t epoch = atomic_load(&g->epoch);
    if ((epoch & 1) == paused) return;
    atomic_store(&g->card_end, atomic_load(&card->written));
    atomic_store(&g->raw_end, atomic_load(&raw->written));
    atomic_store(&g->epoch, epoch + 1);
}

static inline void audio_discard(struct audio_ring *ring, uint64_t through) {
    if (through > atomic_load(&ring->played)) atomic_store(&ring->played, through);
    ring->running = ring->recovering = false;
    ring->pressure = 0;
}

static inline unsigned audio_render_pair(struct audio_gate *g, struct audio_ring *card, struct audio_ring *raw,
                                         float *left, float *right, unsigned count, unsigned *extra) {
    uint64_t epoch = atomic_load(&g->epoch);
    if (g->seen != epoch) {
        audio_discard(card, atomic_load(&g->card_end));
        audio_discard(raw, atomic_load(&g->raw_end));
        g->seen = epoch;
    }
    if (!(epoch & 1)) {
        unsigned n = audio_render(card, left, right, count, false);
        *extra = audio_render(raw, left, right, count, true);
        if (epoch == atomic_load(&g->epoch)) return n;
    }
    memset(left, 0, count * sizeof(*left));
    memset(right, 0, count * sizeof(*right));
    *extra = 0;
    return 0;
}
