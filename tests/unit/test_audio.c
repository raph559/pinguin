#include "pinguin_test.h"
#include "devices.h"
#include "pinguin.h"
#include "sound.h"
#include "../../ios/Engine/AudioRaw.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

// Simulate the mix clock running for 50 ms without a socket reader. At the old
// 8192-byte socket limit some of these writes failed even with room in AudioOut.
PINGUIN_TEST(audio_burst_and_tail) {
    struct audio_ring ring = {0};
    int16_t block[240][2];
    float left[480], right[480];
    for (int tick = 0; tick < 10; tick++) {
        for (int i = 0; i < 240; i++) {
            block[i][0] = tick * 240 + i;
            block[i][1] = -block[i][0];
        }
        audio_write(&ring, block, 240);
    }
    for (int call = 0; call < 5; call++) {
        PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 480, false), 480);
        for (int i = 0; i < 480; i++) {
            PINGUIN_EXPECT(left[i] == (call * 480 + i) / 32768.0f);
            PINGUIN_EXPECT(right[i] == -left[i]);
        }
    }
    PINGUIN_EXPECT_EQ(ring.dropped, 0);
    PINGUIN_EXPECT_EQ(ring.played, 2400);
    audio_write(&ring, block, 16);
    audio_write(&ring, NULL, 0);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 480, false), 16);
    PINGUIN_EXPECT(left[15] != 0 && left[16] == 0 && right[479] == 0);
    PINGUIN_EXPECT_EQ(ring.underruns, 0);
}

PINGUIN_TEST(audio_reserve_and_recovery) {
    struct audio_ring ring = {0};
    int16_t block[4096][2] = {{0}};
    float left[1024], right[1024];
    audio_write(&ring, block, 1439);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 1024, false), 0);
    PINGUIN_EXPECT_EQ(ring.missing, 0);
    audio_write(&ring, block, 1);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 1024, false), 1024);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 1024, false), 416);
    audio_write(&ring, block, 1024);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 1024, false), 0);
    PINGUIN_EXPECT_EQ(ring.underruns, 1);
    PINGUIN_EXPECT_EQ(ring.missing, 608 + 1024);
    audio_write(&ring, block, 4096);
    PINGUIN_EXPECT_EQ(ring.dropped, 1024);
    PINGUIN_EXPECT_EQ(audio_space(&ring), 0);
    PINGUIN_EXPECT_EQ(audio_render(&ring, left, right, 1024, false), 1024);
    PINGUIN_EXPECT_EQ(audio_space(&ring), 1024);
    PINGUIN_EXPECT_EQ(ring.missing, 1632);
}

PINGUIN_TEST(audio_independent_clocks) {
    // At -100 ppm an uncorrected 30 ms reserve ran out during this 310 s stream.
    int16_t block[240][2];
    for (int i = 0; i < 240; i++) {
        block[i][0] = 16384;
        block[i][1] = -16384;
    }
    for (int ppm = -100; ppm <= 100; ppm += 100) {
        struct audio_ring ring = {0};
        float left[480], right[480];
        for (int tick = 0; tick < 31000; tick++) {
            uint64_t due = (uint64_t)tick * 480 * (1000000 + ppm) / 1000000 / 240 * 240;
            while (ring.written + ring.dropped < due) audio_write(&ring, block, 240);
            unsigned n = audio_render(&ring, left, right, 480, false);
            if (n) {
                PINGUIN_EXPECT(left[0] == 0.5f && right[n - 1] == -0.5f);
                PINGUIN_EXPECT(left[n - 1] == 0.5f && right[0] == -0.5f);
            }
        }
        PINGUIN_EXPECT_EQ(ring.underruns, 0);
        PINGUIN_EXPECT_EQ(ring.missing, 0);
        PINGUIN_EXPECT_EQ(ring.dropped, 0);
        PINGUIN_EXPECT((ring.stretched > 0) == (ppm < 0));
        PINGUIN_EXPECT((ring.shortened > 0) == (ppm > 0));
        PINGUIN_EXPECT_EQ(ring.played + ring.stretched - ring.shortened, (31000 - (ppm < 0 ? 4 : 3)) * 480);
    }
}

PINGUIN_TEST(audio_mix_legacy_socket) {
    struct audio_ring raw = {0};
    float left[4] = {0.5f, -0.5f, 0.25f, -0.25f}, right[4] = {0};
    int16_t block[][2] = {{24576, -16384}, {-24576, 16384}};
    audio_write(&raw, block, 2);
    audio_write(&raw, NULL, 0);
    PINGUIN_EXPECT_EQ(audio_render(&raw, left, right, 4, true), 2);
    PINGUIN_EXPECT(left[0] == 1 && left[1] == -1 && left[2] == 0.25f && left[3] == -0.25f);
    PINGUIN_EXPECT(right[0] == -0.5f && right[1] == 0.5f && right[2] == 0 && right[3] == 0);
}

PINGUIN_TEST(audio_pause_both_sources) {
    struct audio_ring card = {0}, raw = {0};
    struct audio_gate gate = {0};
    int16_t block[1600][2];
    float left[128], right[128];
    unsigned extra;
    for (int i = 0; i < 1600; i++) block[i][0] = block[i][1] = 8192;
    for (int callbacks = 0; callbacks < 2; callbacks++) {
        audio_write(&card, block, 1600);
        audio_write(&raw, block, 1600);
        PINGUIN_EXPECT_EQ(audio_render_pair(&gate, &card, &raw, left, right, 128, &extra), 128);
        PINGUIN_EXPECT_EQ(extra, 128);
        PINGUIN_EXPECT(left[0] == 0.5f && right[127] == 0.5f);
        audio_pause(&gate, &card, &raw, true);
        if (callbacks) {
            PINGUIN_EXPECT_EQ(audio_render_pair(&gate, &card, &raw, left, right, 128, &extra), 0);
            PINGUIN_EXPECT_EQ(extra, 0);
            for (int i = 0; i < 128; i++) PINGUIN_EXPECT(!left[i] && !right[i]);
        }
        audio_write(&raw, block, 1600);
        audio_pause(&gate, &card, &raw, false);
        int16_t fresh[2] = {-8192, -16384};
        audio_write(&raw, fresh, 1);
        audio_write(&raw, NULL, 0);
        PINGUIN_EXPECT_EQ(audio_render_pair(&gate, &card, &raw, left, right, 128, &extra), 0);
        PINGUIN_EXPECT_EQ(extra, 1);
        PINGUIN_EXPECT(left[0] == -0.25f && right[0] == -0.5f && !right[1]);
    }
    PINGUIN_EXPECT_EQ(card.underruns + raw.underruns + card.dropped + raw.dropped, 0);
}

PINGUIN_TEST(audio_raw_pause_partial_frame) {
    int fd[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) { PINGUIN_EXPECT(false); return; }
    struct audio_reader r = {.fd = fd[0]};
    struct audio_ring raw = {0};
    unsigned char data[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    PINGUIN_EXPECT_EQ(write(fd[1], data, 2), 2);
    PINGUIN_EXPECT(audio_raw_read(&r, &raw));
    PINGUIN_EXPECT_EQ(write(fd[1], data + 2, 3), 3);
    audio_raw_flush(&r);
    PINGUIN_EXPECT_EQ(write(fd[1], data + 5, 1), 1);
    PINGUIN_EXPECT(audio_raw_read(&r, &raw));
    audio_raw_flush(&r);
    PINGUIN_EXPECT_EQ(write(fd[1], data + 6, 6), 6);
    PINGUIN_EXPECT(audio_raw_read(&r, &raw));
    PINGUIN_EXPECT_EQ(raw.written, 1);
    PINGUIN_EXPECT_EQ(memcmp(raw.pcm, data + 8, 4), 0);
    close(fd[0]);
    close(fd[1]);
}

static int muted, transitions;
static void pause_mix(int paused) {
    muted = paused;
    transitions++;
}

static struct audio_ring mixed;

static void receive_mix(const int16_t *pcm, size_t frames) {
    audio_write(&mixed, pcm, frames);
}

// Exercise the real card clock through the ALSA ioctls, with no socket sink installed.
PINGUIN_TEST(audio_card_to_render) {
    struct pinguin_file *pcm = NULL;
    pinguin_native_set_pcm_sink(receive_mix);
    PINGUIN_EXPECT_EQ(pinguin_sound_open(PINGUIN_DEVICE_SND_PCM, 2, &pcm), 0);
    if (!pcm) {
        pinguin_native_set_pcm_sink(NULL);
        return;
    }
    // Same 48 kHz stereo S16_LE, 1024 x 4 buffer as tests/guest/devices.c.
    uint32_t hw[608 / 4] = {0}, *intervals = hw + 260 / 4;
    for (int i = 0; i < 3; i++) hw[1 + i * 8] = UINT32_MAX;
    for (int i = 0; i < 12; i++) intervals[i * 3 + 1] = UINT32_MAX;
    intervals[6] = intervals[7] = 2;
    intervals[9] = intervals[10] = 48000;
    intervals[15] = intervals[16] = 1024;
    intervals[21] = intervals[22] = 4;
    int16_t data[2400][2];
    for (int i = 0; i < 2400; i++) {
        data[i][0] = i;
        data[i][1] = -i;
    }
    struct { long result; uintptr_t address; size_t frames; } write = {0, (uintptr_t)data, 2400};
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0xc2604111u, hw), 0);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);
    pinguin_native_set_paused(1);
    pinguin_native_set_audio_pause_sink(pause_mix);
    pinguin_native_set_paused(1);
    PINGUIN_EXPECT(muted && transitions == 1);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    usleep(70000);
    PINGUIN_EXPECT_EQ(mixed.written, 0);
    pinguin_native_set_paused(0);
    pinguin_native_set_paused(0);
    PINGUIN_EXPECT(!muted && transitions == 2);
    pinguin_native_set_audio_pause_sink(NULL);
    usleep(70000);
    PINGUIN_EXPECT_EQ(mixed.written, 0);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    PINGUIN_EXPECT_EQ(write.result, 2400);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4144, NULL), 0);
    pinguin_file_unref(pcm);
    pinguin_native_set_pcm_sink(NULL);
    // The mixer hands out what its 48 kHz clock says is due: a stream that starts is led by silence to begin
    // CARRY_LEAD frames (1 ms) into a tick, and silence follows its last frame until it closes. Its data come through
    // whole and in order between the two; the ring's end is all that was handed out.
    size_t total = (size_t)mixed.written, first = 0;
    PINGUIN_EXPECT_EQ(mixed.end_at, mixed.written);
    PINGUIN_EXPECT_EQ(mixed.dropped, 0);
    while (first < total && !mixed.pcm[first][0] && !mixed.pcm[first][1]) first++;
    bool whole = first >= 1 && first - 1 + 2400 <= total;  // data[0] is silent itself
    PINGUIN_EXPECT(whole);
    if (whole) {
        PINGUIN_EXPECT_EQ(memcmp(mixed.pcm[first - 1], data, sizeof(data)), 0);
        size_t loud = 0;
        for (size_t i = first - 1 + 2400; i < total; i++) loud += mixed.pcm[i][0] || mixed.pcm[i][1];
        PINGUIN_EXPECT_EQ(loud, 0);
    }
}

// A stream with a small buffer, once its cushion grew to the most it takes, still shows its program what it has queued
// while the host holds frames of it. Tomb Raider's FMOD Ex (1024 frames, 21 ms) found its buffer empty as soon as the
// cushion (80 ms after a few underruns under load) held all it had written, took that for an underrun and prepared
// the stream again ~87 times a second, which dropped what was queued: 2.5 s played of every 10.
PINGUIN_TEST(audio_cushion_leaves_a_small_buffer_its_queue) {
    struct pinguin_file *pcm = NULL;
    pinguin_native_set_pcm_sink(receive_mix);
    PINGUIN_EXPECT_EQ(pinguin_sound_open(PINGUIN_DEVICE_SND_PCM, 2, &pcm), 0);
    if (!pcm) {
        pinguin_native_set_pcm_sink(NULL);
        return;
    }
    // 48 kHz stereo S16_LE, 2 periods of 512 frames.
    uint32_t hw[608 / 4] = {0}, *intervals = hw + 260 / 4;
    for (int i = 0; i < 3; i++) hw[1 + i * 8] = UINT32_MAX;
    for (int i = 0; i < 12; i++) intervals[i * 3 + 1] = UINT32_MAX;
    intervals[6] = intervals[7] = 2;
    intervals[9] = intervals[10] = 48000;
    intervals[15] = intervals[16] = 512;
    intervals[21] = intervals[22] = 2;
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0xc2604111u, hw), 0);
    static int16_t data[1024][2];
    struct { long result; uintptr_t address; size_t frames; } write = {0, (uintptr_t)data, 512};
    // Three underruns: each grows the cushion by 20 ms, from 20 to 80.
    for (int dry = 0; dry < 3; dry++) {
        PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);
        write.frames = 512;
        PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
        usleep(60000);
    }
    // The buffer full, 10 ms into playing it: frames are still queued, and the program sees some.
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);
    write.frames = 1024;
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    PINGUIN_EXPECT_EQ(write.result, 1024);
    // Two of the mixer's 5 ms ticks: about half of the 21 ms is left.
    usleep(10000);
    // struct snd_pcm_status: state, then at 64 bytes the frames the program may write (avail), at 56 its delay.
    uint64_t status[152 / 8] = {0};
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x80984120u, status), 0);
    int64_t delay = (int64_t)status[56 / 8];
    uint64_t avail = status[64 / 8];
    PINGUIN_EXPECT(delay > 0);
    PINGUIN_EXPECT(avail < 1024);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4143, NULL), 0);
    pinguin_file_unref(pcm);
    pinguin_native_set_pcm_sink(NULL);
}

// A tick of the mixer's clock that comes late is not time the card played. On iPad build 355 the clock waited up to
// 132 ms while every core compiled shaders, and Tomb Raider's FMOD Ex, whose 21 ms buffer it kept full, found it run
// dry when the clock came back with the whole delay due: 113 times in 10 s round a 2.1 s freeze, each time preparing
// the stream again, which dropped what it held. Here a program writes without a break, as FMOD does, while the clock
// is held 200 ms: its writes wait, and none is refused as an underrun.
PINGUIN_TEST(audio_late_clock_tick_does_not_dry_a_full_buffer) {
    struct pinguin_file *pcm = NULL;
    pinguin_native_set_pcm_sink(receive_mix);
    PINGUIN_EXPECT_EQ(pinguin_sound_open(PINGUIN_DEVICE_SND_PCM, 2, &pcm), 0);
    if (!pcm) {
        pinguin_native_set_pcm_sink(NULL);
        return;
    }
    // 48 kHz stereo S16_LE, 2 periods of 512 frames, as FMOD Ex asks.
    uint32_t hw[608 / 4] = {0}, *intervals = hw + 260 / 4;
    for (int i = 0; i < 3; i++) hw[1 + i * 8] = UINT32_MAX;
    for (int i = 0; i < 12; i++) intervals[i * 3 + 1] = UINT32_MAX;
    intervals[6] = intervals[7] = 2;
    intervals[9] = intervals[10] = 48000;
    intervals[15] = intervals[16] = 512;
    intervals[21] = intervals[22] = 2;
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0xc2604111u, hw), 0);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);
    static int16_t data[1024][2];
    struct { long result; uintptr_t address; size_t frames; } write = {0, (uintptr_t)data, 1024};
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    // 400 ms of writes of 256 frames, each waiting for room; the clock held 200 ms from the second.
    int refused = 0;
    for (int k = 0; k < 75; k++) {
        if (k == 1) pinguin_sound_hold_clock(200000000);
        write.frames = 256;
        if (pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write) < 0) {
            refused++;
            PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);  // prepared again, as FMOD does
        }
    }
    PINGUIN_EXPECT_EQ(refused, 0);
    uint64_t status[152 / 8] = {0};
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x80984120u, status), 0);
    PINGUIN_EXPECT_EQ((uint32_t)status[0], 3);  // SNDRV_PCM_STATE_RUNNING
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4143, NULL), 0);
    pinguin_file_unref(pcm);
    pinguin_native_set_pcm_sink(NULL);
}

// A tick late by less than the app's lead (the 30 ms its ring keeps queued before it plays, AudioRing.h) made no gap:
// the ring played what it held meanwhile, and the clock hands it all of that time when it comes back, which fills the
// ring up again. Skipping that time instead left the ring that much lower after each late tick, until it ran dry.
PINGUIN_TEST(audio_tick_late_within_the_apps_lead_is_made_up) {
    struct pinguin_file *pcm = NULL;
    pinguin_native_set_pcm_sink(receive_mix);
    PINGUIN_EXPECT_EQ(pinguin_sound_open(PINGUIN_DEVICE_SND_PCM, 2, &pcm), 0);
    if (!pcm) {
        pinguin_native_set_pcm_sink(NULL);
        return;
    }
    // 48 kHz stereo S16_LE, 2 periods of 1024 frames: enough queued to cover the late tick.
    uint32_t hw[608 / 4] = {0}, *intervals = hw + 260 / 4;
    for (int i = 0; i < 3; i++) hw[1 + i * 8] = UINT32_MAX;
    for (int i = 0; i < 12; i++) intervals[i * 3 + 1] = UINT32_MAX;
    intervals[6] = intervals[7] = 2;
    intervals[9] = intervals[10] = 48000;
    intervals[15] = intervals[16] = 1024;
    intervals[21] = intervals[22] = 2;
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0xc2604111u, hw), 0);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4140, NULL), 0);
    static int16_t data[2048][2];
    struct { long result; uintptr_t address; size_t frames; } write = {0, (uintptr_t)data, 2048};
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    uint64_t handed = 0, began = 0;
    for (int k = 0; k < 60; k++) {
        if (k == 10) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            began = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
            handed = mixed.written + mixed.dropped;
        }
        if (k == 12) pinguin_sound_hold_clock(25000000);
        write.frames = 256;
        PINGUIN_EXPECT(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write) >= 0);
    }
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t elapsed = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec - began;
    handed = mixed.written + mixed.dropped - handed;
    // All of the time went to the app, up to a tick and a half of the clock's own pace (7.5 ms, 360 frames).
    uint64_t due = elapsed * 48 / 1000000;
    PINGUIN_EXPECT(handed + 360 >= due);
    if (handed + 360 < due) fprintf(stderr, "handed %llu frames of %llu due\n", (unsigned long long)handed,
                                     (unsigned long long)due);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4143, NULL), 0);
    pinguin_file_unref(pcm);
    pinguin_native_set_pcm_sink(NULL);
}

// The sum alsamix "loud" plays: 480 and 750 Hz sines at 0.8 of full scale each, past full scale together by up to 1.6
// every 1/30 s; cos makes the first frame a peak of the sum.
static float loud_sum(int i, int cosine) {
    double a = 2 * M_PI * 480 * i / 48000, b = 2 * M_PI * 750 * i / 48000;
    return (float)(cosine ? 0.8 * cos(a) + 0.8 * cos(b) : 0.8 * sin(a) + 0.8 * sin(b));
}

// The limiter held a sum whose peak came back every 33 ms at a gain of 0.98 / 1.6, but a tick with the peak asked for
// that same gain, not a lower one, and only a lower one renewed the 100 ms hold: the gain came back up after it (0.6125
// to 0.6245) and fell again when a tick began on a peak, in one step, a click. test_two_streams_mix_without_clicks saw
// one in 2 of 17 phone runs of the CI on 2026-12-16 (frame 122519 of a PC run: 0.6245 to 0.6146 at a tick's first
// frame). Ticks here are 249 to 254 frames, as the mixer's clock hands them out: after 0.2 s the gain stays put, and
// the output changes from frame to frame no more than the sum does.
PINGUIN_TEST(audio_limiter_holds_a_sum_whose_peaks_come_back) {
    enum { RATE = 48000, FRAMES = RATE * 3 };
    static float mix[FRAMES * 2];
    static int16_t out[FRAMES * 2];
    for (int i = 0; i < FRAMES; i++) mix[2 * i] = mix[2 * i + 1] = loud_sum(i, 0);
    double own = 0.8 * 32767 * (pow(2 * M_PI * 480 / RATE, 2) + pow(2 * M_PI * 750 / RATE, 2));
    int jumps = 0;
    float lowest = 10, highest = 0;
    for (uint32_t seed = 1; seed <= 8; seed++) {
        struct pinguin_limiter l = {1.0f, 0};
        uint32_t x = seed;
        for (size_t at = 0; at < FRAMES;) {
            x = x * 1664525u + 1013904223u;
            size_t n = 249 + (x >> 16) % 6;
            if (n > FRAMES - at) n = FRAMES - at;
            pinguin_sound_limit(&l, mix + at * 2, out + at * 2, n);
            at += n;
            if (at > RATE / 5) {
                if (l.gain < lowest) lowest = l.gain;
                if (l.gain > highest) highest = l.gain;
            }
        }
        for (int i = RATE / 10; i < FRAMES - 1; i++)
            jumps += fabs((double)out[2 * (i + 1)] - 2.0 * out[2 * i] + out[2 * (i - 1)]) > own * 2 + 8;
    }
    if (highest - lowest >= 0.001f) fprintf(stderr, "limiter gain %.4f to %.4f, %d jumps\n", lowest, highest, jumps);
    PINGUIN_EXPECT(highest - lowest < 0.001f);
    PINGUIN_EXPECT_EQ(jumps, 0);
}

// A tick that must lower the gain from its first frame, by less than the room between the limit (0.98) and full scale,
// lowers it over its first frames instead of in one step, and nothing goes past full scale.
PINGUIN_TEST(audio_limiter_lowers_the_gain_from_a_ticks_first_frame_without_a_step) {
    float mix[256 * 2];
    int16_t out[256 * 2];
    for (int i = 0; i < 256; i++) mix[2 * i] = mix[2 * i + 1] = loud_sum(i, 1);
    struct pinguin_limiter l = {0.6245f, 0};
    pinguin_sound_limit(&l, mix, out, 256);
    PINGUIN_EXPECT(fabsf(l.gain - 0.98f / mix[0]) < 0.0005f);
    float first = (float)out[0] / (mix[0] * 32767.0f);
    if (fabsf(first - 0.6245f) >= 0.001f) fprintf(stderr, "first frame's gain %.4f\n", first);
    PINGUIN_EXPECT(fabsf(first - 0.6245f) < 0.001f);
    int most = 0;
    for (int i = 0; i < 256 * 2; i++) most = abs(out[i]) > most ? abs(out[i]) : most;
    PINGUIN_EXPECT(most < 32767);
}

