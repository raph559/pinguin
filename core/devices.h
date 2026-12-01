// The layer's own devices: /dev/input/event0, a virtual Xbox 360 controller fed by md_native_set_gamepad(), and
// /dev/pinguin-audio, whose writes go to the sink md_native_set_audio_sink() registered.
#pragma once
#include "fdtable.h"
#include "linux_abi.h"
#include <stdbool.h>

enum { MD_DEVICE_GAMEPAD = 1, MD_DEVICE_AUDIO = 2, MD_DEVICE_SND_CTL = 3, MD_DEVICE_SND_PCM = 4 };

// The device at an absolute guest path, or 0. "/dev/input" and "/dev/snd" themselves are directories.
enum { MD_DEVICE_INPUT_DIR = -1, MD_DEVICE_SND_DIR = -2 };
int md_device_at(const char *abs);
// Opens it: 0 with *out set, or -errno.
int md_device_open(int device, const char *abs, int flags, struct md_file **out);
void md_device_stat(int device, struct md_linux_stat *st);
// The controller's ioctls; -ENOTTY for what it does not know.
long md_gamepad_ioctl(unsigned long request, void *argument);
// A new stream to the app's audio output (the sink registered by md_native_set_audio_sink), or -1 when there is none.
int md_device_audio_stream(void);
