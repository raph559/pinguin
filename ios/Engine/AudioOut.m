// The ALSA clock feeds the render ring directly. The legacy /dev/pinguin-audio
// socket keeps its own ring so a blocked reader cannot stall the card.
#import <AVFoundation/AVFoundation.h>
#import "AudioOut.h"
#include "AudioRaw.h"
#include <poll.h>
#include <fcntl.h>
#include <stdlib.h>
#include "pinguin.h"
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static struct audio_ring card, raw;
static struct audio_gate gate;
static pthread_mutex_t raw_lock = PTHREAD_MUTEX_INITIALIZER;
static struct audio_reader *readers;
static AVAudioEngine *engine;
static pthread_mutex_t reader_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t mixed, quiet, callbacks, requested, rendered, max_mix_gap, max_render_gap, max_count, jumps;
static uint64_t last_mix, last_render;  // mixer lock and render thread respectively

static void maximum(_Atomic uint64_t *peak, uint64_t value) {
    // One writer, one observer that can only reset to zero.
    if (value > atomic_load_explicit(peak, memory_order_relaxed)) atomic_store_explicit(peak, value, memory_order_relaxed);
}

static void mixed_frames(const int16_t *samples, size_t frames) {
    if (samples) {
        uint64_t now = mach_absolute_time();
        if (last_mix) maximum(&max_mix_gap, now - last_mix);
        last_mix = now;
        size_t zeros = 0;
        for (size_t i = 0; i < frames; i++) zeros += !(samples[2 * i] | samples[2 * i + 1]);
        atomic_fetch_add(&quiet, zeros);
        atomic_fetch_add(&mixed, frames);
    } else {
        last_mix = 0;
    }
    audio_write(&card, samples, frames);
}

static void pause_audio(int paused) {
    pthread_mutex_lock(&raw_lock);
    last_mix = 0;
    if (!paused && (atomic_load(&gate.epoch) & 1))
        for (struct audio_reader *r = readers; r; r = r->next) audio_raw_flush(r);
    audio_pause(&gate, &card, &raw, paused);
    pthread_mutex_unlock(&raw_lock);
}

static void *read_stream(void *argument) {
    struct audio_reader *r = argument;
    struct pollfd p = {.fd = r->fd, .events = POLLIN};
    pthread_mutex_lock(&reader_lock);
    for (;;) {
        if (audio_space(&raw) < 256) {
            usleep(2000);
            continue;
        }
        if (poll(&p, 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_mutex_lock(&raw_lock);
        bool more = audio_raw_read(r, &raw);
        pthread_mutex_unlock(&raw_lock);
        if (!more) break;
    }
    pthread_mutex_lock(&raw_lock);
    struct audio_reader **link = &readers;
    while (*link != r) link = &(*link)->next;
    *link = r->next;
    audio_write(&raw, NULL, 0);
    pthread_mutex_unlock(&raw_lock);
    close(r->fd);
    free(r);
    pthread_mutex_unlock(&reader_lock);
    return NULL;
}

// Drain interval counters on the engine's reporting queue, never in the render block.
void pinguin_audio_report(char *out, size_t capacity) {
    uint64_t input = atomic_exchange(&mixed, 0), zeros = atomic_exchange(&quiet, 0);
    uint64_t output = atomic_exchange(&rendered, 0), demand = atomic_exchange(&requested, 0);
    uint64_t calls = atomic_exchange(&callbacks, 0), largest = atomic_exchange(&max_count, 0);
    uint64_t producer = atomic_exchange(&max_mix_gap, 0), consumer = atomic_exchange(&max_render_gap, 0);
    uint64_t gaps = atomic_exchange(&jumps, 0), lost = atomic_exchange(&card.dropped, 0);
    uint64_t dry = atomic_exchange(&card.underruns, 0), missing = atomic_exchange(&card.missing, 0);
    uint64_t longer = atomic_exchange(&card.stretched, 0), shorter = atomic_exchange(&card.shortened, 0);
    if (!input && !output && !missing && !lost) { out[0] = 0; return; }
    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    double ms = (double)scale.numer / scale.denom / 1e6;
    uint64_t played = atomic_load(&card.played), written = atomic_load(&card.written);
    snprintf(out, capacity, "audio out: %llu mixed (%llu zero), %llu dropped, %llu queued, %llu rendered, "
             "%llu dry, %llu silent frames on recovery, drift +%llu/-%llu, longest mix gap %.1f ms; "
             "AVAudioEngine %llu calls for %llu frames, max %llu, longest gap %.1f ms, %llu sample time jumps",
             input, zeros, lost, written - played, output, dry, missing, longer, shorter, producer * ms,
             calls, demand, largest, consumer * ms, gaps);
}

static void stream_opened(int fd, void *context) {
    struct audio_reader *r = calloc(1, sizeof(*r));
    if (!r || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        free(r);
        close(fd);
        return;
    }
    r->fd = fd;
    pthread_t thread;
    pthread_mutex_lock(&raw_lock);
    if (pthread_create(&thread, NULL, read_stream, r)) {
        free(r);
        close(fd);
    } else {
        r->next = readers;
        readers = r;
        pthread_detach(thread);
    }
    pthread_mutex_unlock(&raw_lock);
}

void pinguin_audio_start(void) {
    pinguin_native_set_audio_pause_sink(pause_audio);
    pinguin_native_set_pcm_sink(mixed_frames);
    pinguin_native_set_audio_sink(stream_opened, NULL);
    if (engine) {
        if (!engine.isRunning) [engine startAndReturnError:nil];
        return;
    }
    AVAudioSession *session = AVAudioSession.sharedInstance;
    [session setCategory:AVAudioSessionCategoryPlayback withOptions:AVAudioSessionCategoryOptionMixWithOthers error:nil];
    [session setPreferredSampleRate:48000 error:nil];
    [session setActive:YES error:nil];
    engine = [AVAudioEngine new];
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:2];
    AVAudioSourceNode *source = [[AVAudioSourceNode alloc]
        initWithFormat:format
           renderBlock:^OSStatus(BOOL *silence, const AudioTimeStamp *timestamp, AVAudioFrameCount count,
                                 AudioBufferList *output) {
               static double expected;
               static bool valid;
               uint64_t epoch = atomic_load(&gate.epoch);
               if (epoch != gate.seen || (epoch & 1)) {
                   valid = false;
                   last_render = 0;
               }
               uint64_t now = mach_absolute_time();
               if (last_render) maximum(&max_render_gap, now - last_render);
               last_render = now;
               bool timed = timestamp && (timestamp->mFlags & kAudioTimeStampSampleTimeValid);
               if (timed) {
                   if (valid && timestamp->mSampleTime != expected) atomic_fetch_add(&jumps, 1);
                   expected = timestamp->mSampleTime + count;
               }
               valid = timed;
               maximum(&max_count, count);
               atomic_fetch_add(&callbacks, 1);
               atomic_fetch_add(&requested, count);
               // The source format is non-interleaved stereo Float32.
               float *left = output->mBuffers[0].mData, *right = output->mBuffers[1].mData;
               unsigned extra;
               unsigned n = audio_render_pair(&gate, &card, &raw, left, right, count, &extra);
               atomic_fetch_add(&rendered, n);
               *silence = !n && !extra;
               return noErr;
           }];
    [engine attachNode:source];
    [engine connect:source to:engine.mainMixerNode format:format];
    [engine startAndReturnError:nil];
    // A phone call or another app's audio stops the engine; it resumes when the interruption ends.
    [NSNotificationCenter.defaultCenter addObserverForName:AVAudioSessionInterruptionNotification object:session
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
        if ([note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] ==
            AVAudioSessionInterruptionTypeEnded)
            [engine startAndReturnError:nil];
    }];
}
