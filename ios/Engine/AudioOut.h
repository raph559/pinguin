// Plays the ALSA mix and /dev/pinguin-audio at 48 kHz.
#pragma once
#include <stddef.h>

// Routes the guest's audio to the iPhone's speaker. Safe to call again.
void pinguin_audio_start(void);
// Writes interval counters or an empty string when the mixer is idle.
void pinguin_audio_report(char *out, size_t capacity);
