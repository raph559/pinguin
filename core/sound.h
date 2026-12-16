#pragma once
// A sound card as Linux's ALSA drivers present one (core/sound.c): /dev/snd/controlC0 and /dev/snd/pcmC0D0p.
#include "fdtable.h"
#include <stddef.h>
#include <stdint.h>

// Opens PINGUIN_DEVICE_SND_CTL or PINGUIN_DEVICE_SND_PCM: 0 with *out set, or -errno.
struct pinguin_proc;
int pinguin_sound_open(int device, int flags, struct pinguin_file **out);
// Their ioctls; -ENOTTY for what they do not know.
long pinguin_sound_pcm_ioctl(struct pinguin_proc *p, struct pinguin_file *f, unsigned long request, void *arg);
long pinguin_sound_ctl_ioctl(struct pinguin_file *f, unsigned long request, void *arg);
// The 10 s report's lines: each stream used since the last one, what its program did with it and what came of it.
void pinguin_sound_report(void);
void pinguin_sound_pause(int paused);
// For tests: the mixer's limiter on one tick of `frames` stereo float frames, into 16-bit out, with a state of the test's
// own (gain 1 and hold 0 to start), as the mixer's clock runs it on each tick it hands out.
struct pinguin_limiter { float gain; unsigned hold; };
void pinguin_sound_limit(struct pinguin_limiter *l, const float *mix, int16_t *out, size_t frames);
// For tests: the clock's next tick comes this much later than asked, as when the host gives it no time (a freeze).
void pinguin_sound_hold_clock(uint64_t ns);
