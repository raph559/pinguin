// Guest audio. The engine hands over a socket per sound stream (Pinguin's sound card, core/sound.c, sends 48 kHz stereo
// as its clock plays it; /dev/pinguin-audio sends what is written to it); a thread reads it into a small ring that the
// audio engine plays from. Playing starts, and starts again after the ring ran dry, once 30 ms are in hand: the card
// delivers every 5 ms and the engine takes 10 to 20 ms at a time.
#import <AVFoundation/AVFoundation.h>
#import "AudioOut.h"
#include "pinguin.h"
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

enum { RING_FRAMES = 4096, CHANNELS = 2, RESERVE_FRAMES = 1440 };  // about 85 ms; 30 ms

static int16_t ring[RING_FRAMES * CHANNELS];
static _Atomic uint64_t written, played;  // frames
static AVAudioEngine *engine;
static bool waiting = true;  // for the reserve; render thread only
static pthread_mutex_t reader_lock = PTHREAD_MUTEX_INITIALIZER;  // one guest stream fills the ring at a time

static void *read_stream(void *argument) {
    int fd = (int)(intptr_t)argument;
    pthread_mutex_lock(&reader_lock);
    uint8_t chunk[1024 * CHANNELS * 2];
    size_t have = 0;
    for (;;) {
        uint64_t space = RING_FRAMES - (atomic_load(&written) - atomic_load(&played));
        if (space < 256) {
            usleep(2000);
            continue;
        }
        size_t want = MIN(sizeof(chunk) - have, space * 4);
        ssize_t n = read(fd, chunk + have, want);
        if (n <= 0) break;
        have += (size_t)n;
        size_t frames = have / 4;
        uint64_t at = atomic_load(&written);
        for (size_t i = 0; i < frames; i++)
            memcpy(&ring[((at + i) % RING_FRAMES) * CHANNELS], chunk + i * 4, 4);
        atomic_store(&written, at + frames);
        memmove(chunk, chunk + frames * 4, have - frames * 4);
        have -= frames * 4;
    }
    close(fd);
    pthread_mutex_unlock(&reader_lock);
    return NULL;
}

static void stream_opened(int fd, void *context) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, read_stream, (void *)(intptr_t)fd)) {
        close(fd);
        return;
    }
    pthread_detach(thread);
}

void pinguin_audio_start(void) {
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
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:CHANNELS];
    AVAudioSourceNode *source = [[AVAudioSourceNode alloc]
        initWithFormat:format
           renderBlock:^OSStatus(BOOL *silence, const AudioTimeStamp *timestamp, AVAudioFrameCount count,
                                 AudioBufferList *output) {
               uint64_t from = atomic_load(&played), ready = atomic_load(&written) - from;
               if (waiting && ready < RESERVE_FRAMES) ready = 0;
               else waiting = false;
               AVAudioFrameCount n = (AVAudioFrameCount)MIN((uint64_t)count, ready);
               if (n < count) waiting = true;
               for (UInt32 c = 0; c < output->mNumberBuffers && c < CHANNELS; c++) {
                   float *out = output->mBuffers[c].mData;
                   for (AVAudioFrameCount i = 0; i < count; i++)
                       out[i] = i < n ? ring[((from + i) % RING_FRAMES) * CHANNELS + c] / 32768.0f : 0;
               }
               atomic_store(&played, from + n);
               *silence = n == 0;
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
