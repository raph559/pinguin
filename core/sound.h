#pragma once
// A sound card as Linux's ALSA drivers present one (core/sound.c): /dev/snd/controlC0 and /dev/snd/pcmC0D0p.
#include "fdtable.h"

// Opens MD_DEVICE_SND_CTL or MD_DEVICE_SND_PCM: 0 with *out set, or -errno.
struct md_proc;
int md_sound_open(int device, int flags, struct md_file **out);
// Their ioctls; -ENOTTY for what they do not know.
long md_sound_pcm_ioctl(struct md_proc *p, struct md_file *f, unsigned long request, void *arg);
long md_sound_ctl_ioctl(struct md_file *f, unsigned long request, void *arg);
