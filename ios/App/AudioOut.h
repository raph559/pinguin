// Plays what guest programs write to /dev/pinguin-audio: signed 16-bit little-endian stereo at 48 kHz.
#pragma once

// Routes the guest's audio to the iPhone's speaker. Safe to call again.
void pinguin_audio_start(void);
