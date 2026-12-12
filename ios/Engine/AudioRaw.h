// Serialized with the pause hook. Poll outside the lock and only read nonblocking here.
#pragma once
#include "AudioRing.h"
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

struct audio_reader {
    struct audio_reader *next;
    int fd;
    unsigned have, skip;
    uint8_t bytes[4096];
};

// The socket may still contain audio even when no reader has run during the
// pause. Discard its backlog and any partial stereo frame across the boundary.
static inline void audio_raw_flush(struct audio_reader *r) {
    int pending = 0;
    if (ioctl(r->fd, FIONREAD, &pending) < 0) pending = 8192;
    while (pending > 0) {
        unsigned want = (unsigned)pending < sizeof(r->bytes) ? (unsigned)pending : sizeof(r->bytes);
        ssize_t n = recv(r->fd, r->bytes, want, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        r->have += (unsigned)n;
        pending -= (int)n;
    }
    r->skip = (r->skip - r->have) & 3;
    r->have = 0;
}

static inline bool audio_raw_read(struct audio_reader *r, struct audio_ring *raw) {
    size_t want = audio_space(raw) * 4;
    if (want > sizeof(r->bytes)) want = sizeof(r->bytes);
    if (want <= r->have) return true;
    ssize_t n = recv(r->fd, r->bytes + r->have, want - r->have, MSG_DONTWAIT);
    if (n < 0) return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
    if (!n) return false;
    r->have += (unsigned)n;
    unsigned skip = r->have < r->skip ? r->have : r->skip;
    r->skip -= skip;
    unsigned frames = (r->have - skip) / 4;
    if (frames) audio_write(raw, r->bytes + skip, frames);
    r->have -= skip + frames * 4;
    memmove(r->bytes, r->bytes + skip + frames * 4, r->have);
    return true;
}
