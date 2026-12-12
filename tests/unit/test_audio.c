#include "pinguin_test.h"
#include "devices.h"
#include "pinguin.h"
#include "sound.h"
#include "../../ios/Engine/AudioRing.h"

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
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x40184150u, &write), 0);
    PINGUIN_EXPECT_EQ(write.result, 2400);
    PINGUIN_EXPECT_EQ(pinguin_sound_pcm_ioctl(NULL, pcm, 0x4144, NULL), 0);
    pinguin_file_unref(pcm);
    pinguin_native_set_pcm_sink(NULL);
    PINGUIN_EXPECT_EQ(mixed.end_at, 2400);
    PINGUIN_EXPECT_EQ(mixed.written, 2400);
    PINGUIN_EXPECT_EQ(mixed.dropped, 0);
    PINGUIN_EXPECT_EQ(memcmp(mixed.pcm, data, sizeof(data)), 0);
}
