// The layer's own devices: /dev/input/event0, a virtual Xbox 360 controller fed by pinguin_native_set_gamepad(), and
// /dev/pinguin-audio, whose writes go to the sink pinguin_native_set_audio_sink() registered.
#pragma once
#include "fdtable.h"
#include "linux_abi.h"
#include <stdbool.h>

enum { PINGUIN_DEVICE_GAMEPAD = 1, PINGUIN_DEVICE_AUDIO = 2, PINGUIN_DEVICE_SND_CTL = 3, PINGUIN_DEVICE_SND_PCM = 4 };

// The device at an absolute guest path, or 0. "/dev/input" and "/dev/snd" themselves are directories.
enum { PINGUIN_DEVICE_INPUT_DIR = -1, PINGUIN_DEVICE_SND_DIR = -2 };
int pinguin_device_at(const char *abs);
// Opens it: 0 with *out set, or -errno.
int pinguin_device_open(int device, const char *abs, int flags, struct pinguin_file **out);
void pinguin_device_stat(int device, struct pinguin_linux_stat *st);
// The controller's ioctls on an open of it; -ENOTTY for what it does not know. value is the argument as the program
// passed it (EVIOCRMFF passes a number, not a pointer).
long pinguin_gamepad_ioctl(struct pinguin_file *f, unsigned long request, void *argument, uint64_t value);
// A program's write to the controller: force feedback events (EV_FF), which play, stop and scale effects.
long pinguin_gamepad_write(struct pinguin_file *f, const void *buffer, size_t length);
// A new stream to the app's audio output (the sink registered by pinguin_native_set_audio_sink), or -1 when there is none.
int pinguin_device_audio_stream(void);
