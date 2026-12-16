// A sound card as Linux's ALSA drivers present one: /dev/snd/controlC0 and the playback device /dev/snd/pcmC0D0p, with
// the ioctls alsa-lib's "hw" plugin uses, so any program's alsa-lib (x86 under FEX or ARM) plays through it as on a PC.
//
// Pinguin's audio device used to be a pipe the app drained as it played, behind ALSA's "file" plugin. It had no clock:
// ALSA always reported room for a whole buffer, a program wrote all of it, and the write waited until the app had
// played what came before. OpenAL Soft writes under its device lock, so every other OpenAL call waited too, and
// Minecraft's render thread, waiting for its sound thread, drew almost nothing.
//
// Here each stream keeps its frames in a ring of the size the program chose, and a clock consumes them in real time
// (at each stream's rate, converted to the app's 48 kHz stereo, software-mixed across concurrent streams, and handed to
// its sink), so ALSA sees how much room there really is: a write waits only when the buffer is full, as with a real
// card, and poll() says when there is room. Any rate is played as it comes (the app converts), so ALSA's own rate
// converter, which goes wrong under FEX, is not needed. Up to MAX_STREAMS concurrent playback streams mix cleanly so
// background clients (e.g. Steam / steamwebhelper) and games can hold audio open simultaneously without EBUSY.
#include "sound.h"
#include "devices.h"
#include "host.h"
#include "linux_abi.h"
#include "mm.h"
#include "pipe.h"
#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// ---- Linux's ALSA interface (include/uapi/sound/asound.h), LP64 ----

struct snd_interval { uint32_t min, max, flags; };  // flags: openmin 1, openmax 2, integer 4, empty 8
enum { I_OPENMIN = 1, I_OPENMAX = 2, I_INTEGER = 4, I_EMPTY = 8 };
struct snd_mask { uint32_t bits[8]; };
struct snd_pcm_hw_params {
    uint32_t flags;
    struct snd_mask masks[3];  // access, format, subformat
    struct snd_mask mres[5];
    struct snd_interval intervals[12];
    struct snd_interval ires[9];
    uint32_t rmask, cmask, info, msbits, rate_num, rate_den;
    uint64_t fifo_size;
    unsigned char reserved[64];
};
_Static_assert(sizeof(struct snd_pcm_hw_params) == 608, "hw params");
enum { P_ACCESS, P_FORMAT, P_SUBFORMAT, P_FIRST_INTERVAL = 8 };
enum { SAMPLE_BITS, FRAME_BITS, CHANNELS, RATE, PERIOD_TIME, PERIOD_SIZE, PERIOD_BYTES, PERIODS, BUFFER_TIME,
       BUFFER_SIZE, BUFFER_BYTES, TICK_TIME, INTERVALS };
enum { ACCESS_RW_INTERLEAVED = 3, FORMAT_S16_LE = 2, FORMAT_FLOAT_LE = 14, SUBFORMAT_STD = 0 };
enum { INFO_INTERLEAVED = 0x100, INFO_BLOCK_TRANSFER = 0x10000, INFO_PAUSE = 0x80000 };

struct snd_pcm_sw_params {
    int32_t tstamp_mode;
    uint32_t period_step, sleep_min;
    uint64_t avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size, boundary;
    uint32_t proto, tstamp_type;
    unsigned char reserved[56];
};
_Static_assert(sizeof(struct snd_pcm_sw_params) == 136, "sw params");

struct linux_timespec { int64_t sec, nsec; };
struct snd_pcm_status {
    int32_t state, pad;
    struct linux_timespec trigger_tstamp, tstamp;
    uint64_t appl_ptr, hw_ptr;
    int64_t delay;
    uint64_t avail, avail_max, overrange;
    int32_t suspended_state;
    uint32_t audio_tstamp_data;
    struct linux_timespec audio_tstamp, driver_tstamp;
    uint32_t audio_tstamp_accuracy;
    unsigned char reserved[20];
};
_Static_assert(sizeof(struct snd_pcm_status) == 152, "status");

struct snd_pcm_mmap_status {
    int32_t state, pad1;
    uint64_t hw_ptr;
    struct linux_timespec tstamp;
    int32_t suspended_state, pad2;
    struct linux_timespec audio_tstamp;
};
struct snd_pcm_mmap_control { uint64_t appl_ptr, avail_min; };
struct snd_pcm_sync_ptr {
    uint32_t flags, pad;
    union { struct snd_pcm_mmap_status status; unsigned char reserved[64]; } s;
    union { struct snd_pcm_mmap_control control; unsigned char reserved[64]; } c;
};
_Static_assert(sizeof(struct snd_pcm_sync_ptr) == 136, "sync ptr");
enum { SYNC_PTR_HWSYNC = 1, SYNC_PTR_APPL = 2, SYNC_PTR_AVAIL_MIN = 4 };

struct snd_xferi { int64_t result; uint64_t buf; uint64_t frames; };
struct snd_pcm_channel_info { uint32_t channel, pad; int64_t offset; uint32_t first, step; };

struct snd_pcm_info {
    uint32_t device, subdevice;
    int32_t stream, card;
    unsigned char id[64], name[80], subname[32];
    int32_t dev_class, dev_subclass;
    uint32_t subdevices_count, subdevices_avail;
    unsigned char sync[16];
    unsigned char reserved[64];
};
_Static_assert(sizeof(struct snd_pcm_info) == 288, "pcm info");

struct snd_ctl_card_info {
    int32_t card, pad;
    unsigned char id[16], driver[16], name[32], longname[80], reserved_[16], mixername[80], components[128];
};
_Static_assert(sizeof(struct snd_ctl_card_info) == 376, "card info");

struct snd_ctl_elem_list {
    uint32_t offset, space, used, count;
    uint64_t pids;
    unsigned char reserved[50];
};

enum { STATE_OPEN, STATE_SETUP, STATE_PREPARED, STATE_RUNNING, STATE_XRUN, STATE_DRAINING, STATE_PAUSED };

#define IOC(dir, type, nr, size) (((unsigned)(dir) << 30) | ((unsigned)(size) << 16) | ((unsigned)(type) << 8) | (nr))
enum { IOC_NONE = 0, IOC_W = 1, IOC_R = 2, IOC_RW = 3 };
#define PCM_IOCTL(dir, nr, size) IOC(dir, 'A', nr, size)
#define CTL_IOCTL(dir, nr, size) IOC(dir, 'U', nr, size)

// ---- interval arithmetic, as the kernel's (sound/core/pcm_lib.c) ----

static bool i_empty(const struct snd_interval *i) { return i->flags & I_EMPTY; }
static void i_none(struct snd_interval *i) { i->flags |= I_EMPTY; }
static bool i_single(const struct snd_interval *i) {
    return !i_empty(i) && (i->min == i->max || (i->min + 1 == i->max && (i->flags & (I_OPENMIN | I_OPENMAX))));
}
static uint32_t i_value(const struct snd_interval *i) { return (i->flags & I_OPENMIN) ? i->max : i->min; }

static uint32_t div32(uint32_t a, uint32_t b, uint32_t *r) {
    if (!b) { *r = 0; return UINT32_MAX; }
    *r = a % b;
    return a / b;
}
static uint32_t mul32(uint32_t a, uint32_t b) {
    if (!b) return 0;
    return UINT32_MAX / b < a ? UINT32_MAX : a * b;
}
static uint32_t muldiv32(uint32_t a, uint32_t b, uint32_t c, uint32_t *r) {
    uint64_t n = (uint64_t)a * b;
    if (!c) { *r = 0; return UINT32_MAX; }
    uint64_t q = n / c;
    if (q >= UINT32_MAX) { *r = 0; return UINT32_MAX; }
    *r = (uint32_t)(n % c);
    return (uint32_t)q;
}

// Narrows i to v; 1 when it changed, 0 when not, -1 when nothing is left.
static int i_refine(struct snd_interval *i, const struct snd_interval *v) {
    int changed = 0;
    if (i_empty(i)) return -1;
    if (i->min < v->min) { i->min = v->min; i->flags = (i->flags & ~I_OPENMIN) | (v->flags & I_OPENMIN); changed = 1; }
    else if (i->min == v->min && !(i->flags & I_OPENMIN) && (v->flags & I_OPENMIN)) { i->flags |= I_OPENMIN; changed = 1; }
    if (i->max > v->max) { i->max = v->max; i->flags = (i->flags & ~I_OPENMAX) | (v->flags & I_OPENMAX); changed = 1; }
    else if (i->max == v->max && !(i->flags & I_OPENMAX) && (v->flags & I_OPENMAX)) { i->flags |= I_OPENMAX; changed = 1; }
    if (!(i->flags & I_INTEGER) && (v->flags & I_INTEGER)) { i->flags |= I_INTEGER; changed = 1; }
    if (i->flags & I_INTEGER) {
        if (i->flags & I_OPENMIN) { i->min++; i->flags &= ~I_OPENMIN; }
        if (i->flags & I_OPENMAX) { i->max--; i->flags &= ~I_OPENMAX; }
    } else if (!(i->flags & (I_OPENMIN | I_OPENMAX)) && i->min == i->max) {
        i->flags |= I_INTEGER;
    }
    if (i->min > i->max || (i->min == i->max && (i->flags & (I_OPENMIN | I_OPENMAX)))) { i_none(i); return -1; }
    return changed;
}

static struct snd_interval i_make(uint32_t min, uint32_t max, bool integer) {
    return (struct snd_interval){min, max, integer ? I_INTEGER : 0};
}

static void i_mul(const struct snd_interval *a, const struct snd_interval *b, struct snd_interval *c) {
    if (i_empty(a) || i_empty(b)) { i_none(c); return; }
    c->min = mul32(a->min, b->min);
    c->max = mul32(a->max, b->max);
    c->flags = ((a->flags | b->flags) & I_OPENMIN) | ((a->flags | b->flags) & I_OPENMAX) |
               ((a->flags & b->flags) & I_INTEGER);
}

static void i_div(const struct snd_interval *a, const struct snd_interval *b, struct snd_interval *c) {
    uint32_t r;
    if (i_empty(a) || i_empty(b)) { i_none(c); return; }
    c->flags = 0;
    c->min = div32(a->min, b->max, &r);
    if (r || (a->flags & I_OPENMIN) || (b->flags & I_OPENMAX)) c->flags |= I_OPENMIN;
    if (b->min > 0) {
        c->max = div32(a->max, b->min, &r);
        if (r) { c->max++; c->flags |= I_OPENMAX; }
        else if ((a->flags & I_OPENMAX) || (b->flags & I_OPENMIN)) c->flags |= I_OPENMAX;
    } else {
        c->max = UINT32_MAX;
    }
}

static void i_muldivk(const struct snd_interval *a, const struct snd_interval *b, uint32_t k, struct snd_interval *c) {
    uint32_t r;
    if (i_empty(a) || i_empty(b)) { i_none(c); return; }
    c->flags = 0;
    c->min = muldiv32(a->min, b->min, k, &r);
    if (r || ((a->flags | b->flags) & I_OPENMIN)) c->flags |= I_OPENMIN;
    c->max = muldiv32(a->max, b->max, k, &r);
    if (r) { c->max++; c->flags |= I_OPENMAX; }
    else if ((a->flags | b->flags) & I_OPENMAX) c->flags |= I_OPENMAX;
}

static void i_mulkdiv(const struct snd_interval *a, uint32_t k, const struct snd_interval *b, struct snd_interval *c) {
    uint32_t r;
    if (i_empty(a) || i_empty(b)) { i_none(c); return; }
    c->flags = 0;
    c->min = muldiv32(a->min, k, b->max, &r);
    if (r || (a->flags & I_OPENMIN) || (b->flags & I_OPENMAX)) c->flags |= I_OPENMIN;
    if (b->min > 0) {
        c->max = muldiv32(a->max, k, b->min, &r);
        if (r) { c->max++; c->flags |= I_OPENMAX; }
        else if ((a->flags & I_OPENMAX) || (b->flags & I_OPENMIN)) c->flags |= I_OPENMAX;
    } else {
        c->max = UINT32_MAX;
    }
}

static bool m_test(const struct snd_mask *m, unsigned bit) { return bit < 256 && (m->bits[bit >> 5] >> (bit & 31)) & 1; }
static bool m_empty(const struct snd_mask *m) {
    for (int i = 0; i < 8; i++) if (m->bits[i]) return false;
    return true;
}
static int m_refine(struct snd_mask *m, const struct snd_mask *v) {
    int changed = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t n = m->bits[i] & v->bits[i];
        if (n != m->bits[i]) changed = 1;
        m->bits[i] = n;
    }
    return m_empty(m) ? -1 : changed;
}
static unsigned m_first(const struct snd_mask *m) {
    for (unsigned b = 0; b < 256; b++) if (m_test(m, b)) return b;
    return 0;
}
static void m_set_only(struct snd_mask *m, unsigned bit) {
    memset(m, 0, sizeof(*m));
    m->bits[bit >> 5] = 1u << (bit & 31);
}

static unsigned format_bits(unsigned format) {
    return format == FORMAT_S16_LE ? 16 : format == FORMAT_FLOAT_LE ? 32 : 0;
}

// The card's limits, and the relations between parameters the kernel keeps (snd_pcm_hw_constraints_init). Returns
// the parameters changed as a bit mask (cmask), or -1 when the request cannot be met.
static int refine(struct snd_pcm_hw_params *p) {
    uint32_t changed = 0;
    struct snd_mask access = {{0}}, format = {{0}}, subformat = {{0}};
    access.bits[0] = 1u << ACCESS_RW_INTERLEAVED;
    format.bits[0] = 1u << FORMAT_S16_LE | 1u << FORMAT_FLOAT_LE;
    subformat.bits[0] = 1u << SUBFORMAT_STD;
    const struct snd_mask *limits[3] = {&access, &format, &subformat};
    for (int k = 0; k < 3; k++) {
        int r = m_refine(&p->masks[k], limits[k]);
        if (r < 0) return -1;
        if (r) changed |= 1u << k;
    }
    const struct snd_interval hw[INTERVALS] = {
        [SAMPLE_BITS] = i_make(16, 32, true), [FRAME_BITS] = i_make(16, 64, true), [CHANNELS] = i_make(1, 2, true),
        [RATE] = i_make(8000, 192000, true), [PERIOD_TIME] = i_make(0, UINT32_MAX, false),
        [PERIOD_SIZE] = i_make(16, 16384, true), [PERIOD_BYTES] = i_make(32, 16384 * 8, true),
        [PERIODS] = i_make(2, 64, true), [BUFFER_TIME] = i_make(0, UINT32_MAX, false),
        [BUFFER_SIZE] = i_make(32, 65536, true), [BUFFER_BYTES] = i_make(64, 65536 * 8, true),
        [TICK_TIME] = i_make(0, UINT32_MAX, false),
    };
    struct snd_interval *in = p->intervals;
    for (int k = 0; k < INTERVALS; k++) {
        int r = i_refine(&in[k], &hw[k]);
        if (r < 0) return -1;
        if (r) changed |= 1u << (P_FIRST_INTERVAL + k);
    }
    for (int round = 0; round < 32; round++) {
        uint32_t before = changed;
        struct snd_interval t;
        int r;
#define APPLY(target, expr)                                                                                            \
    do {                                                                                                               \
        expr;                                                                                                          \
        r = i_refine(&in[target], &t);                                                                                 \
        if (r < 0) return -1;                                                                                          \
        if (r) changed |= 1u << (P_FIRST_INTERVAL + (target));                                                         \
    } while (0)
        // Sample bits from the formats left, and formats from the sample bits.
        uint32_t lo = UINT32_MAX, hi = 0;
        for (unsigned f = 0; f < 32; f++) {
            if (!m_test(&p->masks[P_FORMAT], f)) continue;
            unsigned bits = format_bits(f);
            if (bits < in[SAMPLE_BITS].min || bits > in[SAMPLE_BITS].max) {
                p->masks[P_FORMAT].bits[0] &= ~(1u << f);
                changed |= 1u << P_FORMAT;
                continue;
            }
            if (bits < lo) lo = bits;
            if (bits > hi) hi = bits;
        }
        if (m_empty(&p->masks[P_FORMAT])) return -1;
        APPLY(SAMPLE_BITS, t = i_make(lo, hi, true));
        APPLY(SAMPLE_BITS, i_div(&in[FRAME_BITS], &in[CHANNELS], &t));
        APPLY(FRAME_BITS, i_mul(&in[SAMPLE_BITS], &in[CHANNELS], &t));
        APPLY(FRAME_BITS, i_mulkdiv(&in[PERIOD_BYTES], 8, &in[PERIOD_SIZE], &t));
        APPLY(FRAME_BITS, i_mulkdiv(&in[BUFFER_BYTES], 8, &in[BUFFER_SIZE], &t));
        APPLY(CHANNELS, i_div(&in[FRAME_BITS], &in[SAMPLE_BITS], &t));
        APPLY(RATE, i_mulkdiv(&in[PERIOD_SIZE], 1000000, &in[PERIOD_TIME], &t));
        APPLY(RATE, i_mulkdiv(&in[BUFFER_SIZE], 1000000, &in[BUFFER_TIME], &t));
        APPLY(PERIODS, i_div(&in[BUFFER_SIZE], &in[PERIOD_SIZE], &t));
        APPLY(PERIOD_SIZE, i_div(&in[BUFFER_SIZE], &in[PERIODS], &t));
        APPLY(PERIOD_SIZE, i_mulkdiv(&in[PERIOD_BYTES], 8, &in[FRAME_BITS], &t));
        APPLY(PERIOD_SIZE, i_muldivk(&in[PERIOD_TIME], &in[RATE], 1000000, &t));
        APPLY(BUFFER_SIZE, i_mul(&in[PERIOD_SIZE], &in[PERIODS], &t));
        APPLY(BUFFER_SIZE, i_mulkdiv(&in[BUFFER_BYTES], 8, &in[FRAME_BITS], &t));
        APPLY(BUFFER_SIZE, i_muldivk(&in[BUFFER_TIME], &in[RATE], 1000000, &t));
        APPLY(PERIOD_BYTES, i_muldivk(&in[PERIOD_SIZE], &in[FRAME_BITS], 8, &t));
        APPLY(BUFFER_BYTES, i_muldivk(&in[BUFFER_SIZE], &in[FRAME_BITS], 8, &t));
        APPLY(PERIOD_TIME, i_mulkdiv(&in[PERIOD_SIZE], 1000000, &in[RATE], &t));
        APPLY(BUFFER_TIME, i_mulkdiv(&in[BUFFER_SIZE], 1000000, &in[RATE], &t));
#undef APPLY
        if (changed == before) break;
    }
    p->info = INFO_INTERLEAVED | INFO_BLOCK_TRANSFER | INFO_PAUSE;
    if (i_single(&in[SAMPLE_BITS])) p->msbits = i_value(&in[SAMPLE_BITS]);
    if (i_single(&in[RATE])) { p->rate_num = i_value(&in[RATE]); p->rate_den = 1; }
    p->fifo_size = 0;
    return (int)changed;
}

// ---- streams ----

enum { MIX_MAX_FRAMES = 2048, MIX_CARRY_FRAMES = MIX_MAX_FRAMES, CARRY_LEAD = 48 };

struct stream {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int poll_fd, peer_fd;      // a dup of the guest's socket end, and the other end: poll() readiness (set_ready)
    bool ready_now;
    int state;
    unsigned format, channels, rate, frame_bytes;
    uint64_t period_size, buffer_size, boundary, avail_min, start_threshold, stop_threshold;
    uint8_t *ring;             // ring_frames frames: the program's buffer and the cushion
    uint64_t ring_frames;
    uint64_t hw, appl;         // frames played, as the program sees it, and written since prepare (not wrapped)
    // Frames mixed out since prepare. The program sees them played up to `cushion_us` earlier (hw runs ahead of out
    // by up to that much): the host holds that much more than the program's buffer, so a writer late by less than
    // its buffer and the cushion does not run dry. The cushion grows each time the stream does run dry and eases
    // back after 10 s without.
    uint64_t out;
    uint32_t cushion_us, r_cushion_max_us;
    uint64_t last_dry_ns, last_ease_ns;
    uint64_t started_ns, consumed_at_start;
    unsigned pause_generation;
    struct linux_timespec trigger;
    // Conversion to the app's 48 kHz stereo.
    double phase, step;
    float prev[2];
    // What it converted that the app's clock has not taken yet (clock_main). Each stream's clock and the app's round
    // to whole frames apart, so a tick's share of two streams could differ by a frame: mixed from the tick's start,
    // the shorter one left a frame of silence at its end, a click, about 190 a second with two streams playing, and
    // the longest set the tick's length, so more was handed out than played. `fresh`: its first frames since it
    // started or ran short, which are led by silence to end where the tick ends, with CARRY_LEAD frames (1 ms) to
    // spare: enough for a stream converted from any rate to round a few frames apart from the app's clock.
    float carry[2 * MIX_CARRY_FRAMES][2];
    unsigned carry_n;
    bool fresh;
    // For the line its close writes: who opened it, when, the frames it played, and how often it ran dry.
    int pid;
    uint64_t opened_ns, played, xruns;
    // Since the last 10 s report (pinguin_sound_report): what the program did with it, and what came of it.
    uint64_t r_writes, r_written, r_played, r_xruns, r_prepares, r_starts, r_epipe;
    // The same over its life, for its close line, and the program's log (a dup of its log_fd: the host's own stderr
    // reaches no log on iOS).
    uint64_t writes, prepares, starts, epipe;
    int log_fd;
};

enum { MAX_STREAMS = 16 };
static pthread_mutex_t streams_lock = PTHREAD_MUTEX_INITIALIZER;
static struct stream *streams[MAX_STREAMS];
static _Atomic int open_streams;
static int shared_sink_fd = -1;  // the app's audio input, or -1 (the PC tests: played to nowhere)
static void (*pcm_sink)(const int16_t *, size_t);
static void (*pause_sink)(int);
static bool sound_paused;

void pinguin_native_set_audio_pause_sink(void (*sink)(int)) {
    pthread_mutex_lock(&streams_lock);
    pause_sink = sink;
    if (sink) sink(sound_paused);
    pthread_mutex_unlock(&streams_lock);
}
static pthread_t clock_thread;
static bool clock_started;

void pinguin_native_set_pcm_sink(void (*sink)(const int16_t *, size_t)) {
    pthread_mutex_lock(&streams_lock);
    pcm_sink = sink;
    pthread_mutex_unlock(&streams_lock);
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static struct linux_timespec ts_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (struct linux_timespec){t.tv_sec, t.tv_nsec};
}

static uint64_t queued(const struct stream *s) { return s->appl - s->hw; }
static uint64_t room(const struct stream *s) { return s->buffer_size - queued(s); }
// What is still to be heard: the program's queue and the cushion. ALSA's delay.
static uint64_t pending(const struct stream *s) { return s->appl - s->out; }

enum { CUSHION_START_US = 20000, CUSHION_STEP_US = 20000, CUSHION_MAX_US = 80000, CUSHION_EASE_US = 5000 };
static uint64_t cushion_frames(const struct stream *s) { return (uint64_t)s->rate * s->cushion_us / 1000000u; }

// poll() on the guest's file says writable exactly when ALSA could write: the socket behind it is kept full otherwise.
static void set_ready(struct stream *s) {
    bool active = s->state == STATE_PREPARED || s->state == STATE_RUNNING || s->state == STATE_DRAINING ||
                  s->state == STATE_PAUSED;
    bool ready = !active || (s->state != STATE_DRAINING && room(s) >= (s->avail_min ? s->avail_min : 1));
    if (ready == s->ready_now) return;
    char buf[1024];
    if (ready) {
        while (recv(s->peer_fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
    } else {
        // XNU AF_UNIX send() can ignore MSG_DONTWAIT if O_NONBLOCK was cleared on the open file description.
        int fl = fcntl(s->poll_fd, F_GETFL);
        if (fl >= 0 && !(fl & O_NONBLOCK)) fcntl(s->poll_fd, F_SETFL, fl | O_NONBLOCK);
        memset(buf, 0, sizeof(buf));
        while (send(s->poll_fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
    }
    s->ready_now = ready;
}

void pinguin_sound_pause(int paused) {
    pthread_mutex_lock(&streams_lock);
    if (sound_paused != !!paused) {
        sound_paused = !!paused;
        if (paused && pause_sink) pause_sink(1);
        // Flush on both edges. A guest write can finish after the pause request.
        for (int i = 0; i < MAX_STREAMS; i++) {
            struct stream *s = streams[i];
            if (!s) continue;
            pthread_mutex_lock(&s->lock);
            s->pause_generation++;
            s->hw = s->out = s->appl;
            s->phase = 1.0;
            s->prev[0] = s->prev[1] = 0;
            s->carry_n = 0;
            s->fresh = true;
            if (s->state == STATE_DRAINING) s->state = STATE_SETUP;
            if (s->state == STATE_RUNNING) s->started_ns = 0;
            set_ready(s);
            pthread_cond_broadcast(&s->changed);
            pthread_mutex_unlock(&s->lock);
        }
        if (!paused && pause_sink) pause_sink(0);
    }
    pthread_mutex_unlock(&streams_lock);
}

static float sample_at(const struct stream *s, const uint8_t *frame, unsigned channel) {
    unsigned c = s->channels == 1 ? 0 : channel;
    if (s->format == FORMAT_S16_LE) {
        int16_t v;
        memcpy(&v, frame + c * 2, 2);
        return (float)v / 32768.0f;
    }
    float v;
    memcpy(&v, frame + c * 4, 4);
    return v;
}

// Hands converted audio to the app, dropping what does not fit; a frame is never cut, or the app's stereo would swap.
static void sink_send(int sink_fd, const void *data, size_t len) {
    if (sink_fd < 0) return;
    ssize_t n = send(sink_fd, data, len, MSG_DONTWAIT);
    if (n <= 0 || n % 4 == 0) return;
    const uint8_t *rest = (const uint8_t *)data + n;
    size_t left = 4 - (size_t)n % 4;
    for (int tries = 0; left && tries < 1000; tries++) {
        ssize_t m = send(sink_fd, rest, left, MSG_DONTWAIT);
        if (m > 0) { rest += m; left -= (size_t)m; continue; }
        if (m < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
        struct timespec t = {0, 200000};
        nanosleep(&t, NULL);
    }
}

// Resamples up to n source frames from s into 48 kHz stereo floats, written to mix[0..cap-1].
// Returns the number of source frames consumed; updates *out_frames with output frames written.
static uint64_t mix_frames(struct stream *s, uint64_t n, float *mix, size_t cap, size_t *out_frames) {
    size_t produced = 0;
    uint64_t k = 0;
    for (; k < n; k++) {
        const uint8_t *frame = s->ring + ((s->out + k) % s->ring_frames) * s->frame_bytes;
        float cur[2] = {sample_at(s, frame, 0), sample_at(s, frame, 1)};
        bool full = false;
        // Output frames that fall between the previous source frame and this one.
        while (s->phase <= 1.0) {
            if (produced >= cap) {
                full = true;
                break;
            }
            for (int c = 0; c < 2; c++) {
                float v = s->prev[c] + (cur[c] - s->prev[c]) * (float)s->phase;
                mix[produced * 2 + (size_t)c] = v;
            }
            produced++;
            s->phase += s->step;
        }
        if (full) break;
        s->phase -= 1.0;
        s->prev[0] = cur[0];
        s->prev[1] = cur[1];
    }
    *out_frames = produced;
    return k;
}

// The app's 48 kHz clock: it runs while a stream plays, and hands out each tick the frames it says are due, whatever
// each stream's own clock rounded to.
static uint64_t master_start_ns, master_out;
static bool master_running;
// The clock's ticks: every 5 ms while a stream plays (20 ms idle), each a fraction of a millisecond of work. A tick
// that comes more than CLOCK_LATE_NS after it was due was late on the host's side. The app's ring keeps CLOCK_LEAD_NS
// queued before it plays (ios/Engine/AudioRing.h, AUDIO_RESERVE): it plays on through a tick late by less than that.
// Under streams_lock: the late ticks since the last report, the longest, and the time skipped. clock_hold_ns delays
// the next tick, for tests.
enum {
    CLOCK_TICK_NS = 5000000, CLOCK_IDLE_NS = 20000000, CLOCK_WORK_NS = 1000000, CLOCK_LATE_NS = 15000000,
    CLOCK_LEAD_NS = 30000000
};
static uint64_t late_ticks, late_longest_ns, skipped_ns;
static int clock_realtime = -2;  // pinguin_host_set_thread_realtime's answer, -2 before the clock starts
static bool clock_realtime_told;
static _Atomic uint64_t clock_hold_ns;

void pinguin_sound_hold_clock(uint64_t ns) { atomic_store(&clock_hold_ns, ns); }
// Since the last 10 s report, and since the mixer last went idle: frames handed out, the largest sample of the sum,
// the samples of it past full scale (which used to be cut there, a click each), the frames the limiter turned down
// and its lowest gain.
static struct mix_counts { uint64_t frames, over, limited; float peak, lowest; } mix_report, mix_session;
static int capture_fd = -2;  // PINGUIN_TEST_SOUND_CAPTURE: the PC tests' copy of what is handed out

// The limiter: two streams near full scale go past it together. A tick's gain keeps its largest sample at LIMIT: it
// ramps down from the last tick's gain to that, reaching it by the first frame that would go past, holds it for
// LIMIT_HOLD ticks (5 ms each), then comes back up by LIMIT_RELEASE a tick while the sum allows. Nothing is cut and the
// waveform keeps its shape; held, the gain does not pump with a sum whose peaks come and go (two sines beating). A tick
// whose peak one step up would take past the limit holds the gain too: renewed only by a tick that asked for less, the
// hold of a sum whose peak came back every 33 ms at the same gain ran out, the gain came back up and fell again, in one
// step when a tick began on a peak (a click, 2 of 17 phone runs of test_two_streams_mix_without_clicks on the CI). A
// tick that must lower the gain from its first frame lowers it over LIMIT_SOFT frames when the last gain kept its peak
// within full scale (the limit leaves it 2% of room), not in one step.
enum { LIMIT_PERMILLE = 980, LIMIT_RELEASE_PERMILLE = 5, LIMIT_HOLD = 20, LIMIT_SOFT = 64 };
static struct pinguin_limiter mixer_limiter = {1.0f, 0};

static void count_mix(struct mix_counts *c, size_t frames, size_t over, size_t limited, float peak, float lowest) {
    if (!c->frames || lowest < c->lowest) c->lowest = lowest;
    c->frames += frames, c->over += over, c->limited += limited;
    if (peak > c->peak) c->peak = peak;
}

// One tick of the limiter on frames of stereo float mix, into out; l carries its gain and hold from tick to tick.
static void limit_tick(struct pinguin_limiter *l, const float *mix, int16_t *out, size_t frames, size_t *over_out,
                       size_t *limited_out, float *peak_out, float *lowest_out) {
    const float most = LIMIT_PERMILLE / 1000.0f;
    float peak = 0, gain = l->gain;
    size_t over = 0, first = frames, limited = 0;
    for (size_t j = 0; j < frames * 2; j++) {
        float m = mix[j] < 0 ? -mix[j] : mix[j];
        if (m > peak) peak = m;
        over += m > 1.0f;
        if (first == frames && m * gain > most) first = j / 2;
    }
    float target = peak > most ? most / peak : 1.0f;
    const float release = LIMIT_RELEASE_PERMILLE / 1000.0f;
    float next = gain;
    if (target < gain) next = target, l->hold = LIMIT_HOLD;
    else if (target < gain + release) l->hold = LIMIT_HOLD;
    else if (l->hold) l->hold--;
    else next = gain + release;
    if (next > target) next = target;
    if (next > 1.0f) next = 1.0f;
    // Down: reached by the first frame that would go past, or over LIMIT_SOFT frames where the last gain kept the peak
    // within full scale. Up, or no change: over the whole tick.
    size_t ramp = next < gain ? first : frames;
    if (next < gain && ramp < LIMIT_SOFT && peak * gain <= 1.0f) ramp = frames < LIMIT_SOFT ? frames : LIMIT_SOFT;
    float lowest = gain < next ? gain : next;
    for (size_t i = 0; i < frames; i++) {
        float g = i < ramp ? gain + (next - gain) * (float)(i + 1) / (float)(ramp + 1) : next;
        limited += g < 1.0f;
        for (int c = 0; c < 2; c++) {
            float v = mix[i * 2 + (size_t)c] * g;
            v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
            out[i * 2 + (size_t)c] = (int16_t)(v * 32767.0f + (v < 0 ? -0.5f : 0.5f));
        }
    }
    l->gain = next;
    *over_out = over, *limited_out = limited, *peak_out = peak, *lowest_out = lowest;
}

void pinguin_sound_limit(struct pinguin_limiter *l, const float *mix, int16_t *out, size_t frames) {
    size_t over, limited;
    float peak, lowest;
    limit_tick(l, mix, out, frames, &over, &limited, &peak, &lowest);
}

static void limit(const float *mix, int16_t *out, size_t frames) {
    size_t over, limited;
    float peak, lowest;
    limit_tick(&mixer_limiter, mix, out, frames, &over, &limited, &peak, &lowest);
    count_mix(&mix_report, frames, over, limited, peak, lowest);
    count_mix(&mix_session, frames, over, limited, peak, lowest);
}

static void mix_line(char *line, size_t cap, const char *what, const struct mix_counts *c) {
    snprintf(line, cap, "sound mix, %s: %.1f s handed out, peak of the sum %.3f of full scale, %llu samples past it, "
                        "%.1f s turned down by the limiter (lowest gain %.2f)", what, (double)c->frames / 48000.0,
             (double)c->peak, (unsigned long long)c->over, (double)c->limited / 48000.0, (double)c->lowest);
}

// Every 5 ms: all running streams convert the frames their clocks say are due into their carries, and the app's
// clock takes the same number of frames from each into one 48 kHz stereo buffer.
// (The app keeps its own small reserve before it plays, ios/Engine/AudioOut.m: reading ahead here would shorten the
// buffer the program sees.)
static void *clock_main(void *unused) {
    (void)unused;
    // On iOS a burst of work on every core (Metal compiling shaders while a game loads) left this thread waiting up to
    // 132 ms (iPad build 355): real-time scheduling keeps a sound card's clock on time.
    int realtime = pinguin_host_set_thread_realtime(CLOCK_TICK_NS, CLOCK_WORK_NS);
    pthread_mutex_lock(&streams_lock);
    clock_realtime = realtime;
    pthread_mutex_unlock(&streams_lock);
    bool active = false;
    uint64_t last_tick = 0;
    float mix[MIX_MAX_FRAMES * 2];
    int16_t out[MIX_MAX_FRAMES * 2];
    for (;;) {
        uint64_t asked = active ? CLOCK_TICK_NS : CLOCK_IDLE_NS;
        struct timespec t = {0, (long)asked};
        nanosleep(&t, NULL);
        uint64_t hold = atomic_exchange(&clock_hold_ns, 0);
        if (hold) {
            struct timespec h = {(time_t)(hold / 1000000000u), (long)(hold % 1000000000u)};
            nanosleep(&h, NULL);
        }
        active = false;
        bool carrying = false;
        uint64_t earliest = UINT64_MAX;
        memset(mix, 0, sizeof(mix));
        pthread_mutex_lock(&streams_lock);
        uint64_t now = now_ns();
        // A tick that came late. With the whole delay due at once, a program that had kept its buffer full found it
        // run dry when the clock came back: Tomb Raider's FMOD Ex (a 21 ms buffer) did 113 times in 10 s round a 2.1 s
        // freeze on iPad build 355, and each time prepared the stream again, which dropped what it held; the app's
        // ring was also handed more than it holds. Now a stream that a late tick finds short gives what it holds and
        // goes on from there (below), and the time past the app's lead, which its ring did not play, is skipped by
        // the streams' clocks and the app's: the delay costs one gap, heard once. Up to the lead the ring played on,
        // and is handed all of that time again, which fills it up as before.
        uint64_t late = last_tick && now - last_tick > asked ? now - last_tick - asked : 0;
        uint64_t skip = late > CLOCK_LEAD_NS ? late - CLOCK_LEAD_NS : 0;
        bool came_late = late > CLOCK_LATE_NS;
        last_tick = now;
        if (came_late) {
            late_ticks++;
            skipped_ns += skip;
            if (late > late_longest_ns) late_longest_ns = late;
        }
        if (skip && master_running) master_start_ns = master_start_ns + skip < now ? master_start_ns + skip : now;
        for (int i = 0; !sound_paused && i < MAX_STREAMS; i++) {
            struct stream *s = streams[i];
            if (!s) continue;
            pthread_mutex_lock(&s->lock);
            if ((s->state == STATE_RUNNING && s->started_ns) || s->state == STATE_DRAINING) {
                if (skip && s->started_ns) s->started_ns = s->started_ns + skip < now ? s->started_ns + skip : now;
                active = true;
                if (s->started_ns && s->started_ns < earliest) earliest = s->started_ns;
                // A stream can start after this tick was sampled, while we wait for its lock.
                uint64_t elapsed = now > s->started_ns ? now - s->started_ns : 0;
                uint64_t due = elapsed * s->rate / 1000000000u + s->consumed_at_start;
                uint64_t want = due > s->out ? due - s->out : 0, have = pending(s), n = want < have ? want : have;
                if (n) {
                    size_t produced = 0;
                    uint64_t consumed = mix_frames(s, n, &s->carry[s->carry_n][0],
                                                   2 * MIX_CARRY_FRAMES - s->carry_n, &produced);
                    s->carry_n += (unsigned)produced;
                    s->out += consumed;
                    s->played += consumed;
                    s->r_played += consumed;
                }
                // The program sees played what the cushion still holds, but not its whole queue while the host still
                // holds frames of it: a period of them, or what is left. An ALSA program that finds its buffer empty
                // takes it for an underrun and prepares the stream again, which drops all it held. Tomb Raider's FMOD
                // Ex (a buffer of 1024 frames, 21 ms) did that ~87 times a second once the cushion had grown to 80 ms
                // under load: 2.5 s played of every 10, and the cut-scene's sound broke up.
                uint64_t left = pending(s), period = s->period_size ? s->period_size : 1;
                uint64_t ahead = s->out + cushion_frames(s), keep = left < period ? left : period;
                if (ahead > s->appl - keep) ahead = s->appl - keep;
                if (ahead > s->hw) s->hw = ahead;
                if (s->state == STATE_DRAINING && !pending(s) && !s->carry_n) {
                    s->state = STATE_SETUP;
                } else if (due > s->out && s->state == STATE_RUNNING && room(s) >= s->stop_threshold && !came_late) {
                    s->state = STATE_XRUN;  // ran dry: as a card does, it stops until prepared again
                    s->xruns++;
                    s->r_xruns++;
                    s->cushion_us = s->cushion_us + CUSHION_STEP_US < CUSHION_MAX_US ? s->cushion_us + CUSHION_STEP_US
                                                                                        : CUSHION_MAX_US;
                    if (s->cushion_us > s->r_cushion_max_us) s->r_cushion_max_us = s->cushion_us;
                    s->last_dry_ns = s->last_ease_ns = now;
                } else if (due > s->out) {
                    // Behind but not stopped, or behind because the host ran this tick late: the clock waits for the
                    // program rather than run ahead of it.
                    s->started_ns = now;
                    s->consumed_at_start = s->out;
                }
                if (s->cushion_us > CUSHION_START_US && now - s->last_ease_ns > 10000000000u) {
                    s->cushion_us -= CUSHION_EASE_US;
                    s->last_ease_ns = now;
                }
                set_ready(s);
                pthread_cond_broadcast(&s->changed);
            }
            carrying |= s->carry_n > 0;
            pthread_mutex_unlock(&s->lock);
        }
        // The app's clock: started where the first stream started, so that its first tick takes what that stream
        // converted; stopped once nothing plays and nothing is carried, before it hands out anything more (the app
        // marks its ring ended when the last stream closes, and silence after that would start it again).
        if (!master_running && active) {
            master_running = true;
            master_start_ns = earliest != UINT64_MAX && earliest < now ? earliest : now;
            master_out = 0;
        } else if (master_running && !active && !carrying) {
            master_running = false;
            if (mix_session.frames) {
                char line[300];
                mix_line(line, sizeof(line), "until it went quiet", &mix_session);
                fprintf(stderr, "PINGUIN %s\n", line);
            }
            memset(&mix_session, 0, sizeof(mix_session));
            mixer_limiter = (struct pinguin_limiter){1.0f, 0};
        }
        size_t take = 0;
        if (master_running) {
            uint64_t due = (now - master_start_ns) * 48000u / 1000000000u;
            take = due > master_out ? (size_t)(due - master_out) : 0;
            if (take > MIX_MAX_FRAMES) take = MIX_MAX_FRAMES;
            master_out += take;
        }
        for (int i = 0; take && !sound_paused && i < MAX_STREAMS; i++) {
            struct stream *s = streams[i];
            if (!s) continue;
            pthread_mutex_lock(&s->lock);
            if (s->fresh && s->carry_n) {
                // Its first frames end where this tick ends, CARRY_LEAD frames before, led by silence.
                size_t lead = take + CARRY_LEAD > s->carry_n ? take + CARRY_LEAD - s->carry_n : 0;
                if (s->carry_n + lead > 2 * MIX_CARRY_FRAMES) lead = 2 * MIX_CARRY_FRAMES - s->carry_n;
                memmove(&s->carry[lead][0], &s->carry[0][0], s->carry_n * sizeof(s->carry[0]));
                memset(&s->carry[0][0], 0, lead * sizeof(s->carry[0]));
                s->carry_n += (unsigned)lead;
                s->fresh = false;
            }
            size_t n = s->carry_n < take ? s->carry_n : take;
            // Short while it plays (its program was late): a gap now, and its next frames are led again.
            if (n < take && s->state == STATE_RUNNING) s->fresh = true;
            for (size_t j = 0; j < n * 2; j++) mix[j] += (&s->carry[0][0])[j];
            s->carry_n -= (unsigned)n;
            memmove(&s->carry[0][0], &s->carry[n][0], s->carry_n * sizeof(s->carry[0]));
            // A drain ends once the carry is handed out too, not when the stream's data reached it: a stream closed
            // right after its drain lost what its lead had put off (up to CARRY_LEAD frames).
            if (s->state == STATE_DRAINING && !pending(s) && !s->carry_n) {
                s->state = STATE_SETUP;
                set_ready(s);
                pthread_cond_broadcast(&s->changed);
            }
            pthread_mutex_unlock(&s->lock);
        }
        int sink = shared_sink_fd;
        if (take) {
            limit(mix, out, take);
            if (pcm_sink) pcm_sink(out, take);
            else sink_send(sink, out, take * 4);
            if (capture_fd == -2) {
                const char *path = getenv("PINGUIN_TEST_SOUND_CAPTURE");
                capture_fd = path ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
            }
            if (capture_fd >= 0) {
                ssize_t ignored = write(capture_fd, out, take * 4);
                (void)ignored;
            }
        }
        pthread_mutex_unlock(&streams_lock);
    }
    return NULL;
}

static void start_locked(struct stream *s) {
    s->r_starts++;
    s->starts++;
    s->state = STATE_RUNNING;
    s->carry_n = 0;
    s->fresh = true;
    s->started_ns = now_ns();
    s->consumed_at_start = s->out;
    s->trigger = ts_now();
}

// A line for the log of the program that uses s (stderr before it made an ioctl).
static void slog(const struct stream *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void slog(const struct stream *s, const char *fmt, ...) {
    char line[600];
    int n = snprintf(line, sizeof(line), "PINGUIN ");
    va_list args;
    va_start(args, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, args);
    va_end(args);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    ssize_t ignored = write(s->log_fd >= 0 ? s->log_fd : 2, line, (size_t)n);
    (void)ignored;
}

static _Atomic uint64_t closes;  // streams closed so far: the first 32 are logged, then one in 64

static void stream_free(void *object) {
    struct stream *s = object;
    uint64_t closed = atomic_fetch_add(&closes, 1) + 1;
    if (closed <= 32 || !(closed % 64))
        slog(s, "sound: pid %d closed a %u Hz stream (period %llu, buffer %llu frames) after %.2f s, state %d: %llu "
                "writes, %.1f s played, %llu times dry, %llu writes refused for it, %llu prepares, %llu starts, "
                "cushion %u ms (%llu closed so far)", s->pid, s->rate, (unsigned long long)s->period_size,
             (unsigned long long)s->buffer_size, (double)(now_ns() - s->opened_ns) / 1e9, s->state,
             (unsigned long long)s->writes, s->rate ? (double)s->played / s->rate : 0.0, (unsigned long long)s->xruns,
             (unsigned long long)s->epipe, (unsigned long long)s->prepares, (unsigned long long)s->starts,
             s->cushion_us / 1000, (unsigned long long)closed);
    if (s->log_fd >= 0) close(s->log_fd);
    pthread_mutex_lock(&streams_lock);
    int remaining = 0;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (streams[i] == s) streams[i] = NULL;
        else if (streams[i]) remaining++;
    }
    atomic_store(&open_streams, remaining);
    if (!remaining && pcm_sink) pcm_sink(NULL, 0);
    if (!remaining && shared_sink_fd >= 0) {
        close(shared_sink_fd);
        shared_sink_fd = -1;
    }
    pthread_mutex_unlock(&streams_lock);
    close(s->poll_fd);
    close(s->peer_fd);
    free(s->ring);
    pthread_mutex_destroy(&s->lock);
    pthread_cond_destroy(&s->changed);
    free(s);
}

static void fill_status(struct stream *s, struct snd_pcm_status *st) {
    memset(st, 0, sizeof(*st));
    st->state = s->state;
    st->trigger_tstamp = s->trigger;
    st->tstamp = ts_now();
    uint64_t wrap = s->boundary ? s->boundary : UINT64_MAX;
    st->appl_ptr = s->appl % wrap;
    st->hw_ptr = s->hw % wrap;
    st->delay = (int64_t)pending(s);
    st->avail = room(s);
    st->avail_max = st->avail;
    st->audio_tstamp = st->tstamp;
}

// Copies frames in, waiting for room unless the file is non-blocking. Returns frames written or -errno.
static long write_frames(struct stream *s, const uint8_t *data, uint64_t frames, bool nonblock) {
    uint64_t done = 0;
    pthread_mutex_lock(&s->lock);
    s->r_writes++;
    s->writes++;
    unsigned generation = s->pause_generation;
    while (done < frames) {
        if (generation != s->pause_generation) {
            // The rest of a blocking write belongs to the discarded audio too.
            done = frames;
            break;
        }
        if (s->state == STATE_XRUN) {
            if (!done) s->r_epipe++, s->epipe++;
            pthread_mutex_unlock(&s->lock);
            return done ? (long)done : -PINGUIN_EPIPE;
        }
        if (s->state != STATE_PREPARED && s->state != STATE_RUNNING && s->state != STATE_PAUSED) {
            pthread_mutex_unlock(&s->lock);
            return done ? (long)done : -PINGUIN_EBADFD;
        }
        uint64_t space = room(s);
        if (!space) {
            if (nonblock) break;
            pthread_mutex_unlock(&s->lock);
            int r = pinguin_wait_interrupted ? pinguin_wait_interrupted() : 0;
            if (r) return done ? (long)done : r;
            pthread_mutex_lock(&s->lock);
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 20000000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            if (!room(s)) pthread_cond_timedwait(&s->changed, &s->lock, &until);
            continue;
        }
        if (pinguin_memory_held && !pinguin_memory_held()) {  // a wait gave up the guest memory the frames are in
            pthread_mutex_unlock(&s->lock);
            pinguin_memory_hold();
            pthread_mutex_lock(&s->lock);
            continue;
        }
        uint64_t n = frames - done < space ? frames - done : space;
        s->r_written += n;
        for (uint64_t k = 0; k < n; k++)
            memcpy(s->ring + ((s->appl + k) % s->ring_frames) * s->frame_bytes, data + (done + k) * s->frame_bytes,
                   s->frame_bytes);
        s->appl += n;
        done += n;
        if (s->state == STATE_RUNNING && !s->started_ns) {
            // Restart the hardware clock on fresh data, without a synthetic underrun.
            s->started_ns = now_ns();
            s->consumed_at_start = s->out;
            s->fresh = true;
        }
        if (s->state == STATE_PREPARED && queued(s) >= (s->start_threshold ? s->start_threshold : 1)) start_locked(s);
    }
    set_ready(s);
    pthread_mutex_unlock(&s->lock);
    return done ? (long)done : -PINGUIN_EAGAIN;
}

static long drain(struct stream *s) {
    pthread_mutex_lock(&s->lock);
    if (s->state == STATE_PREPARED && queued(s)) start_locked(s);
    if (s->state == STATE_RUNNING) s->state = pending(s) || s->carry_n ? STATE_DRAINING : STATE_SETUP;
    while (s->state == STATE_DRAINING) {
        pthread_mutex_unlock(&s->lock);
        int r = pinguin_wait_interrupted ? pinguin_wait_interrupted() : 0;
        if (r) return r;
        pthread_mutex_lock(&s->lock);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 20000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        if (s->state == STATE_DRAINING) pthread_cond_timedwait(&s->changed, &s->lock, &until);
    }
    if (s->state != STATE_XRUN) s->state = STATE_SETUP;
    set_ready(s);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static long hw_params(struct stream *s, struct snd_pcm_hw_params *p) {
    if (refine(p) < 0) return -PINGUIN_EINVAL;
    // Choose what is still open, as the kernel does: first values, the largest buffer.
    struct snd_interval *in = p->intervals;
    for (int k = 0; k < 3; k++) m_set_only(&p->masks[k], m_first(&p->masks[k]));
    static const int order[] = {CHANNELS, RATE, PERIOD_SIZE, PERIODS};
    for (unsigned k = 0; k < sizeof(order) / sizeof(order[0]); k++) {
        if (refine(p) < 0) return -PINGUIN_EINVAL;
        struct snd_interval *i = &in[order[k]];
        if (!i_single(i)) { uint32_t v = i_value(i); *i = i_make(v, v, true); }
    }
    if (refine(p) < 0 || !i_single(&in[BUFFER_SIZE])) return -PINGUIN_EINVAL;
    pthread_mutex_lock(&s->lock);
    s->format = m_first(&p->masks[P_FORMAT]);
    s->channels = i_value(&in[CHANNELS]);
    s->rate = i_value(&in[RATE]);
    s->frame_bytes = format_bits(s->format) / 8 * s->channels;
    s->period_size = i_value(&in[PERIOD_SIZE]);
    s->buffer_size = i_value(&in[BUFFER_SIZE]);
    free(s->ring);
    s->ring_frames = s->buffer_size + (uint64_t)s->rate * CUSHION_MAX_US / 1000000u + 1;
    s->ring = calloc(s->ring_frames, s->frame_bytes);
    s->boundary = s->buffer_size;
    while (s->boundary * 2 <= (uint64_t)INT64_MAX - s->buffer_size) s->boundary *= 2;
    s->avail_min = s->period_size;
    s->start_threshold = 1;
    s->stop_threshold = s->buffer_size;
    s->step = (double)s->rate / 48000.0;
    s->phase = 1.0;
    s->prev[0] = s->prev[1] = 0;
    s->hw = s->appl = s->out = 0;
    s->carry_n = 0;
    s->state = s->ring ? STATE_SETUP : STATE_OPEN;
    set_ready(s);
    pthread_mutex_unlock(&s->lock);
    return s->ring ? 0 : -PINGUIN_ENOMEM;
}

static void fill_info(struct snd_pcm_info *info, bool for_ctl_query) {
    uint32_t device = info->device;
    memset(info, 0, sizeof(*info));
    info->device = for_ctl_query ? device : 0;
    info->stream = 0;  // playback
    info->card = 0;
    strcpy((char *)info->id, "Pinguin");
    strcpy((char *)info->name, "Pinguin");
    strcpy((char *)info->subname, "subdevice #0");
    int active = atomic_load(&open_streams);
    info->subdevices_count = MAX_STREAMS;
    info->subdevices_avail = active < MAX_STREAMS ? (uint32_t)(MAX_STREAMS - active) : 0;
}

static long pcm_ioctl(struct pinguin_proc *p, struct pinguin_file *f, unsigned long request, void *arg);

// ---- the same requests from a 32-bit x86 program ----
// FEX passes ALSA's ioctls on as they are, so an i386 program's alsa-lib asks with its own layouts, whose sizes are in
// the request numbers: those of the kernel's sound/core/pcm_compat.c and control_compat.c (32-bit pointers, frame
// counts and time). Each is converted to the layout above, answered as from a 64-bit program, and converted back.
// Without them every 32-bit program had no sound: SDL's ALSA output gave the device up on SYNC_PTR (Garry's Mod).

enum { HW_PARAMS_FIFO = offsetof(struct snd_pcm_hw_params, fifo_size), HW_PARAMS32_SIZE = HW_PARAMS_FIFO + 4 + 64 };
_Static_assert(HW_PARAMS_FIFO == 536 && HW_PARAMS32_SIZE == 604, "hw params, 32-bit");

struct snd_pcm_sw_params32 {
    int32_t tstamp_mode;
    uint32_t period_step, sleep_min, avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold,
        silence_size, boundary, proto, tstamp_type;
    unsigned char reserved[56];
};
_Static_assert(sizeof(struct snd_pcm_sw_params32) == 104, "sw params, 32-bit");

struct snd_pcm_status32 {
    int32_t state, trigger_sec, trigger_nsec, tstamp_sec, tstamp_nsec;
    uint32_t appl_ptr, hw_ptr;
    int32_t delay;
    uint32_t avail, avail_max, overrange;
    int32_t suspended_state;
    uint32_t audio_tstamp_data;
    int32_t audio_tstamp_sec, audio_tstamp_nsec, driver_tstamp_sec, driver_tstamp_nsec;
    uint32_t audio_tstamp_accuracy;
    unsigned char reserved[36];
} __attribute__((packed));
_Static_assert(sizeof(struct snd_pcm_status32) == 108, "status, 32-bit");

struct snd_pcm_sync_ptr32 {
    uint32_t flags;
    union {
        struct {
            int32_t state, pad1;
            uint32_t hw_ptr;
            int32_t tstamp_sec, tstamp_nsec, suspended_state, audio_tstamp_sec, audio_tstamp_nsec;
        } __attribute__((packed)) status;
        unsigned char reserved[64];
    } s;
    union { struct { uint32_t appl_ptr, avail_min; } control; unsigned char reserved[64]; } c;
} __attribute__((packed));
_Static_assert(sizeof(struct snd_pcm_sync_ptr32) == 132, "sync ptr, 32-bit");

struct snd_xferi32 { int32_t result; uint32_t buf, frames; };
struct snd_pcm_channel_info32 { uint32_t channel, offset, first, step; };
struct snd_ctl_elem_list32 { uint32_t offset, space, used, count, pids; unsigned char reserved[50]; };
_Static_assert(sizeof(struct snd_ctl_elem_list32) == 72, "elem list, 32-bit");

// Positions a 32-bit program can hold: wrapped at a boundary below 2^31, as the kernel's recalculate_boundary does
// when the program's own (set through SW_PARAMS) is larger or not set yet.
static uint64_t wrap32(const struct stream *s, uint64_t position) {
    uint64_t boundary = s->boundary;
    if (!boundary || boundary > 0x7fffffffu) {
        boundary = s->buffer_size ? s->buffer_size : 1;
        while (boundary * 2 <= 0x7fffffffu - s->buffer_size) boundary *= 2;
    }
    return position % boundary;
}

// True when `request` is one of the 32-bit layouts, with its answer in *r.
static bool pcm_ioctl32(struct pinguin_proc *p, struct pinguin_file *f, unsigned long request, void *arg, long *r) {
    struct stream *s = f->object;
    uint8_t *raw = arg;
    switch ((unsigned)request) {
    case PCM_IOCTL(IOC_RW, 0x10, HW_PARAMS32_SIZE):
    case PCM_IOCTL(IOC_RW, 0x11, HW_PARAMS32_SIZE): {
        struct snd_pcm_hw_params n;
        memcpy(&n, raw, HW_PARAMS_FIFO);
        uint32_t fifo;
        memcpy(&fifo, raw + HW_PARAMS_FIFO, 4);
        n.fifo_size = fifo;
        memcpy(n.reserved, raw + HW_PARAMS_FIFO + 4, sizeof(n.reserved));
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_RW, request & 0xff, sizeof(n)), &n);
        memcpy(raw, &n, HW_PARAMS_FIFO);
        fifo = (uint32_t)n.fifo_size;
        memcpy(raw + HW_PARAMS_FIFO, &fifo, 4);
        return true;
    }
    case PCM_IOCTL(IOC_RW, 0x13, sizeof(struct snd_pcm_sw_params32)): {
        struct snd_pcm_sw_params32 *sw = arg;
        struct snd_pcm_sw_params n = {
            .tstamp_mode = sw->tstamp_mode, .period_step = sw->period_step, .sleep_min = sw->sleep_min,
            .avail_min = sw->avail_min, .xfer_align = sw->xfer_align, .start_threshold = sw->start_threshold,
            .stop_threshold = sw->stop_threshold, .silence_threshold = sw->silence_threshold,
            .silence_size = sw->silence_size, .boundary = sw->boundary, .proto = sw->proto,
            .tstamp_type = sw->tstamp_type};
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_RW, 0x13, sizeof(n)), &n);
        return true;
    }
    case PCM_IOCTL(IOC_R, 0x20, sizeof(struct snd_pcm_status32)):
    case PCM_IOCTL(IOC_RW, 0x24, sizeof(struct snd_pcm_status32)): {
        struct snd_pcm_status32 *st = arg;
        struct snd_pcm_status n = {.audio_tstamp_data = st->audio_tstamp_data};
        *r = pcm_ioctl(p, f, PCM_IOCTL((request >> 30) & 3, request & 0xff, sizeof(n)), &n);
        if (*r < 0) return true;
        pthread_mutex_lock(&s->lock);
        *st = (struct snd_pcm_status32){
            .state = n.state, .trigger_sec = (int32_t)n.trigger_tstamp.sec, .trigger_nsec = (int32_t)n.trigger_tstamp.nsec,
            .tstamp_sec = (int32_t)n.tstamp.sec, .tstamp_nsec = (int32_t)n.tstamp.nsec,
            .appl_ptr = (uint32_t)wrap32(s, n.appl_ptr), .hw_ptr = (uint32_t)wrap32(s, n.hw_ptr),
            .delay = (int32_t)n.delay, .avail = (uint32_t)n.avail, .avail_max = (uint32_t)n.avail_max,
            .overrange = (uint32_t)n.overrange, .suspended_state = n.suspended_state,
            .audio_tstamp_data = n.audio_tstamp_data, .audio_tstamp_sec = (int32_t)n.audio_tstamp.sec,
            .audio_tstamp_nsec = (int32_t)n.audio_tstamp.nsec, .driver_tstamp_sec = (int32_t)n.driver_tstamp.sec,
            .driver_tstamp_nsec = (int32_t)n.driver_tstamp.nsec, .audio_tstamp_accuracy = n.audio_tstamp_accuracy};
        pthread_mutex_unlock(&s->lock);
        return true;
    }
    case PCM_IOCTL(IOC_R, 0x21, 4): {  // delay, a 32-bit long
        int64_t delay = 0;
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_R, 0x21, 8), &delay);
        int32_t value = (int32_t)delay;
        memcpy(raw, &value, 4);
        return true;
    }
    case PCM_IOCTL(IOC_RW, 0x23, sizeof(struct snd_pcm_sync_ptr32)): {
        struct snd_pcm_sync_ptr32 *sp = arg;
        struct snd_pcm_sync_ptr n = {.flags = sp->flags};
        n.c.control.appl_ptr = sp->c.control.appl_ptr;
        n.c.control.avail_min = sp->c.control.avail_min;
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_RW, 0x23, sizeof(n)), &n);
        if (*r < 0) return true;
        pthread_mutex_lock(&s->lock);
        memset(&sp->s, 0, sizeof(sp->s));
        sp->s.status.state = n.s.status.state;
        sp->s.status.hw_ptr = (uint32_t)wrap32(s, n.s.status.hw_ptr);
        sp->s.status.tstamp_sec = (int32_t)n.s.status.tstamp.sec;
        sp->s.status.tstamp_nsec = (int32_t)n.s.status.tstamp.nsec;
        sp->s.status.suspended_state = n.s.status.suspended_state;
        sp->s.status.audio_tstamp_sec = (int32_t)n.s.status.audio_tstamp.sec;
        sp->s.status.audio_tstamp_nsec = (int32_t)n.s.status.audio_tstamp.nsec;
        sp->c.control.appl_ptr = (uint32_t)wrap32(s, n.c.control.appl_ptr);
        sp->c.control.avail_min = (uint32_t)n.c.control.avail_min;
        pthread_mutex_unlock(&s->lock);
        return true;
    }
    case PCM_IOCTL(IOC_W, 0x46, 4): case PCM_IOCTL(IOC_W, 0x49, 4): {  // rewind, forward: 32-bit frame counts
        uint64_t frames = 0;
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_W, request & 0xff, 8), &frames);
        uint32_t value = (uint32_t)frames;
        memcpy(raw, &value, 4);
        return true;
    }
    case PCM_IOCTL(IOC_W, 0x50, sizeof(struct snd_xferi32)): {
        struct snd_xferi32 *x = arg;
        struct snd_xferi n = {.buf = x->buf, .frames = x->frames};
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_W, 0x50, sizeof(n)), &n);
        x->result = (int32_t)n.result;
        return true;
    }
    case PCM_IOCTL(IOC_R, 0x32, sizeof(struct snd_pcm_channel_info32)): {
        struct snd_pcm_channel_info32 *c = arg;
        struct snd_pcm_channel_info n = {.channel = c->channel};
        *r = pcm_ioctl(p, f, PCM_IOCTL(IOC_R, 0x32, sizeof(n)), &n);
        if (*r < 0) return true;
        *c = (struct snd_pcm_channel_info32){c->channel, (uint32_t)n.offset, n.first, n.step};
        return true;
    }
    default:
        return false;
    }
}

// Every request the card answers with an error is logged (the first 64), ENOTTY for one it does not know among them:
// what makes a program give the device up and open it again.
long pinguin_sound_pcm_ioctl(struct pinguin_proc *p, struct pinguin_file *f, unsigned long request, void *arg) {
    struct stream *s = f->object;
    if (s && s->log_fd < 0 && p && p->log_fd >= 0) s->log_fd = dup(p->log_fd);
    if (s && p) s->pid = p->pid;
    long r;
    if (!pcm_ioctl32(p, f, request, arg, &r)) r = pcm_ioctl(p, f, request, arg);
    static _Atomic int told;
    if (s && r < 0 && r != -PINGUIN_EAGAIN && atomic_fetch_add(&told, 1) < 64)
        slog(s, "sound: pid %d ioctl 0x%08lx (nr 0x%02lx) on a stream in state %d answered %ld", s->pid, request,
             request & 0xff, s->state, r);
    return r;
}

static long pcm_ioctl(struct pinguin_proc *p, struct pinguin_file *f, unsigned long request, void *arg) {
    struct stream *s = f->object;
    bool nonblock = f->status_flags & PINGUIN_O_NONBLOCK;
    switch ((unsigned)request) {
    case PCM_IOCTL(IOC_R, 0x00, 4): *(int *)arg = 0x0002000e; return 0;  // protocol 2.0.14
    case PCM_IOCTL(IOC_R, 0x01, sizeof(struct snd_pcm_info)): fill_info(arg, false); return 0;
    case PCM_IOCTL(IOC_W, 0x02, 4): case PCM_IOCTL(IOC_W, 0x03, 4): case PCM_IOCTL(IOC_W, 0x04, 4): return 0;
    case PCM_IOCTL(IOC_RW, 0x10, sizeof(struct snd_pcm_hw_params)): {
        struct snd_pcm_hw_params *p = arg;
        int r = refine(p);
        if (r < 0) return -PINGUIN_EINVAL;
        p->cmask = (uint32_t)r;
        return 0;
    }
    case PCM_IOCTL(IOC_RW, 0x11, sizeof(struct snd_pcm_hw_params)): {
        long r = hw_params(s, arg);
        s->pid = p ? p->pid : 0;
        // The program's choice, whose period and buffer decide how late its writes may come before the card runs dry.
        if (!r)
            pinguin_log(p, "sound: pid %d set a stream to %u Hz, %u channels, format %u, period %llu frames, buffer "
                           "%llu frames (%.1f ms)", s->pid, s->rate, s->channels, s->format,
                        (unsigned long long)s->period_size, (unsigned long long)s->buffer_size,
                        s->rate ? (double)s->buffer_size * 1000.0 / s->rate : 0.0);
        return r;
    }
    case PCM_IOCTL(IOC_NONE, 0x12, 0):
        pthread_mutex_lock(&s->lock);
        s->state = STATE_OPEN;
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_RW, 0x13, sizeof(struct snd_pcm_sw_params)): {
        struct snd_pcm_sw_params *sw = arg;
        pthread_mutex_lock(&s->lock);
        if (s->state == STATE_OPEN) { pthread_mutex_unlock(&s->lock); return -PINGUIN_EBADFD; }
        s->avail_min = sw->avail_min ? sw->avail_min : 1;
        s->start_threshold = sw->start_threshold;
        s->stop_threshold = sw->stop_threshold;
        if (sw->boundary) s->boundary = sw->boundary;
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    case PCM_IOCTL(IOC_R, 0x20, sizeof(struct snd_pcm_status)):
    case PCM_IOCTL(IOC_RW, 0x24, sizeof(struct snd_pcm_status)):
        pthread_mutex_lock(&s->lock);
        fill_status(s, arg);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_R, 0x21, 8): {
        pthread_mutex_lock(&s->lock);
        long r = s->state == STATE_XRUN ? -PINGUIN_EPIPE : 0;
        *(int64_t *)arg = (int64_t)pending(s);
        pthread_mutex_unlock(&s->lock);
        return r;
    }
    case PCM_IOCTL(IOC_NONE, 0x22, 0): return s->state == STATE_XRUN ? -PINGUIN_EPIPE : 0;
    case PCM_IOCTL(IOC_RW, 0x23, sizeof(struct snd_pcm_sync_ptr)): {
        struct snd_pcm_sync_ptr *sp = arg;
        pthread_mutex_lock(&s->lock);
        // The program's own appl_ptr is not taken (writes advance it here), its avail_min is.
        if (!(sp->flags & SYNC_PTR_AVAIL_MIN) && sp->c.control.avail_min) s->avail_min = sp->c.control.avail_min;
        uint64_t wrap = s->boundary ? s->boundary : UINT64_MAX;
        memset(&sp->s, 0, sizeof(sp->s));
        sp->s.status.state = s->state;
        sp->s.status.hw_ptr = s->hw % wrap;
        sp->s.status.tstamp = ts_now();
        sp->s.status.audio_tstamp = sp->s.status.tstamp;
        sp->c.control.appl_ptr = s->appl % wrap;
        sp->c.control.avail_min = s->avail_min;
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    case PCM_IOCTL(IOC_NONE, 0x40, 0):  // prepare
        pthread_mutex_lock(&s->lock);
        s->r_prepares++;
        s->prepares++;
        if (s->state == STATE_OPEN) { pthread_mutex_unlock(&s->lock); return -PINGUIN_EBADFD; }
        s->state = STATE_PREPARED;
        s->hw = s->appl = s->out = 0;
        s->phase = 1.0;
        s->carry_n = 0;
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_NONE, 0x41, 0):  // reset
        pthread_mutex_lock(&s->lock);
        s->appl = s->hw;
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_NONE, 0x42, 0):  // start
        pthread_mutex_lock(&s->lock);
        if (s->state != STATE_PREPARED) { pthread_mutex_unlock(&s->lock); return -PINGUIN_EBADFD; }
        // As Linux (snd_pcm_pre_start): playback with nothing queued does not start, and stays prepared, unless running
        // dry never stops it (stop_threshold at the boundary). Started empty, the stream ran dry at the clock's next
        // step: SDL3's ALSA output then prepared and started again ~180 times a second without ever writing, gave
        // the device up after 0.36 s and opened it again, and a game waiting on its audio during a load hung there
        // (Rocket League, build 260).
        if (!queued(s) && s->stop_threshold < s->boundary) {
            pthread_mutex_unlock(&s->lock);
            return -PINGUIN_EPIPE;
        }
        start_locked(s);
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_NONE, 0x43, 0):  // drop
        pthread_mutex_lock(&s->lock);
        if (s->state != STATE_OPEN) s->state = STATE_SETUP;
        s->hw = s->out = s->appl;
        set_ready(s);
        pthread_cond_broadcast(&s->changed);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_NONE, 0x44, 0): return drain(s);
    case PCM_IOCTL(IOC_W, 0x45, 4): {  // pause
        pthread_mutex_lock(&s->lock);
        if (*(int *)arg && s->state == STATE_RUNNING) {
            s->state = STATE_PAUSED;
        } else if (!*(int *)arg && s->state == STATE_PAUSED) {
            start_locked(s);
        }
        set_ready(s);
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    case PCM_IOCTL(IOC_W, 0x46, 8): case PCM_IOCTL(IOC_W, 0x49, 8): *(uint64_t *)arg = 0; return 0;  // rewind, forward
    case PCM_IOCTL(IOC_W, 0x50, sizeof(struct snd_xferi)): {
        struct snd_xferi *x = arg;
        uint64_t buf = p ? pinguin_mm_low_to_host(p, x->buf) : x->buf;
        long r = write_frames(s, (const uint8_t *)(uintptr_t)buf, x->frames, nonblock);
        x->result = r;
        return r < 0 ? r : 0;
    }
    case PCM_IOCTL(IOC_NONE, 0x47, 0): return -PINGUIN_ENOSYS;  // resume: never suspended
    case PCM_IOCTL(IOC_NONE, 0x48, 0):  // xrun
        pthread_mutex_lock(&s->lock);
        if (s->state == STATE_RUNNING || s->state == STATE_PREPARED) s->state = STATE_XRUN;
        set_ready(s);
        pthread_cond_broadcast(&s->changed);
        pthread_mutex_unlock(&s->lock);
        return 0;
    case PCM_IOCTL(IOC_R, 0x32, sizeof(struct snd_pcm_channel_info)): {  // where a channel lies in the buffer
        struct snd_pcm_channel_info *c = arg;
        if (s->state == STATE_OPEN || c->channel >= s->channels) return -PINGUIN_EINVAL;
        c->offset = 0;
        c->first = c->channel * format_bits(s->format);
        c->step = s->frame_bytes * 8;
        return 0;
    }
    case PCM_IOCTL(IOC_W, 0x60, 4): case PCM_IOCTL(IOC_NONE, 0x61, 0): return -PINGUIN_EINVAL;  // link, unlink
    default: return -PINGUIN_ENOTTY;
    }
}

long pinguin_sound_ctl_ioctl(struct pinguin_file *f, unsigned long request, void *arg) {
    (void)f;
    switch ((unsigned)request) {
    case CTL_IOCTL(IOC_R, 0x00, 4): *(int *)arg = 0x00020007; return 0;  // protocol 2.0.7
    case CTL_IOCTL(IOC_R, 0x01, sizeof(struct snd_ctl_card_info)): {
        struct snd_ctl_card_info *c = arg;
        memset(c, 0, sizeof(*c));
        strcpy((char *)c->id, "Pinguin");
        strcpy((char *)c->driver, "Pinguin");
        strcpy((char *)c->name, "Pinguin");
        strcpy((char *)c->longname, "Pinguin audio");
        strcpy((char *)c->mixername, "Pinguin");
        return 0;
    }
    case CTL_IOCTL(IOC_RW, 0x10, sizeof(struct snd_ctl_elem_list)): {
        struct snd_ctl_elem_list *l = arg;
        l->used = l->count = 0;
        return 0;
    }
    case CTL_IOCTL(IOC_RW, 0x10, sizeof(struct snd_ctl_elem_list32)): {  // the same, from a 32-bit program
        struct snd_ctl_elem_list32 *l = arg;
        l->used = l->count = 0;
        return 0;
    }
    case CTL_IOCTL(IOC_RW, 0x16, 4): *(int *)arg = 0; return 0;  // subscribe events: none come
    case CTL_IOCTL(IOC_R, 0x30, 4): *(int *)arg = *(int *)arg < 0 ? 0 : -1; return 0;  // next pcm device
    case CTL_IOCTL(IOC_RW, 0x20, 4): case CTL_IOCTL(IOC_RW, 0x40, 4): *(int *)arg = -1; return 0;  // hwdep, midi: none
    case CTL_IOCTL(IOC_RW, 0x31, sizeof(struct snd_pcm_info)): {
        struct snd_pcm_info *info = arg;
        if (info->device != 0 || info->stream != 0) return -PINGUIN_ENOENT;
        fill_info(info, true);
        return 0;
    }
    case CTL_IOCTL(IOC_W, 0x32, 4): return 0;  // prefer subdevice
    case CTL_IOCTL(IOC_R, 0xd1, 4): *(int *)arg = 0; return 0;  // power state: D0
    default: return -PINGUIN_ENOTTY;
    }
}

// A socket pair whose first end becomes the guest's file.
static int socket_pair(int *guest, int *ours) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return -1;
    int small = 2048;
    for (int i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        // Both ends stay O_NONBLOCK: XNU AF_UNIX send(..., MSG_DONTWAIT) blocks when O_NONBLOCK is off.
        fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
        setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
        setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    }
    int one = 1;
    setsockopt(fds[0], SOL_SOCKET, SO_SNDLOWAT, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    setsockopt(fds[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    *guest = fds[0];
    *ours = fds[1];
    return 0;
}

static void ctl_free(void *object) { close((int)(intptr_t)object - 1); }

int pinguin_sound_open(int device, int flags, struct pinguin_file **out) {
    int guest, ours;
    if (socket_pair(&guest, &ours)) return -PINGUIN_ENOMEM;
    struct stream *s = NULL;
    if (device == PINGUIN_DEVICE_SND_PCM) {
        s = calloc(1, sizeof(*s));
        if (!s) { close(guest); close(ours); return -PINGUIN_ENOMEM; }
        pthread_mutex_init(&s->lock, NULL);
        pthread_cond_init(&s->changed, NULL);
        s->poll_fd = dup(guest);
        s->peer_fd = ours;
        s->ready_now = true;
        s->opened_ns = now_ns();
        s->log_fd = -1;
        s->cushion_us = s->r_cushion_max_us = CUSHION_START_US;
        pthread_mutex_lock(&streams_lock);
        int slot = -1;
        for (int i = 0; i < MAX_STREAMS; i++) {
            if (!streams[i]) { slot = i; break; }
        }
        if (slot >= 0) {
            streams[slot] = s;
            atomic_fetch_add(&open_streams, 1);
            if (!pcm_sink && shared_sink_fd < 0) shared_sink_fd = pinguin_device_audio_stream();
            if (!clock_started && !pthread_create(&clock_thread, NULL, clock_main, NULL)) {
                pthread_detach(clock_thread);
                clock_started = true;
            }
        }
        pthread_mutex_unlock(&streams_lock);
        if (slot < 0) {
            close(s->poll_fd);
            pthread_mutex_destroy(&s->lock);
            pthread_cond_destroy(&s->changed);
            free(s);
            close(guest);
            close(ours);
            return -PINGUIN_EBUSY;
        }
    }
    struct pinguin_file *f = pinguin_file_host(guest, flags & ~PINGUIN_O_CLOEXEC, device == PINGUIN_DEVICE_SND_PCM ? "/dev/snd/pcmC0D0p"
                                                                                                : "/dev/snd/controlC0");
    if (!f) {
        if (s) stream_free(s);
        else close(ours);
        close(guest);
        return -PINGUIN_ENOMEM;
    }
    f->device = device;
    if (s) {
        f->object = s;
        f->object_free = stream_free;
    } else {
        f->object = (void *)(intptr_t)(ours + 1);  // the control device's other end, kept so it never reads as closed
        f->object_free = ctl_free;
    }
    *out = f;
    return 0;
}

void pinguin_sound_report(void) {
    static const char *const state_names[] = {"open", "set up", "prepared", "running", "dry", "draining", "paused"};
    pthread_mutex_lock(&streams_lock);
    if (mix_report.frames) {
        for (int i = 0; i < MAX_STREAMS; i++) {
            if (!streams[i]) continue;
            char line[300];
            mix_line(line, sizeof(line), "10 s", &mix_report);
            slog(streams[i], "%s", line);
            break;
        }
    }
    memset(&mix_report, 0, sizeof(mix_report));
    // Whether the clock got real-time scheduling (once), and its late ticks since the last report.
    for (int i = 0; i < MAX_STREAMS && (late_ticks || (!clock_realtime_told && clock_realtime != -2)); i++) {
        if (!streams[i]) continue;
        if (!clock_realtime_told) {
            slog(streams[i], "sound clock: real-time scheduling %s", clock_realtime == 0 ? "on" : "not granted");
            clock_realtime_told = true;
        }
        if (late_ticks)
            slog(streams[i], "sound clock, 10 s: %llu ticks came late, the longest by %llu ms; %llu ms skipped in all",
                 (unsigned long long)late_ticks, (unsigned long long)(late_longest_ns / 1000000u),
                 (unsigned long long)(skipped_ns / 1000000u));
        late_ticks = late_longest_ns = skipped_ns = 0;
        break;
    }
    for (int i = 0; i < MAX_STREAMS; i++) {
        struct stream *s = streams[i];
        if (!s) continue;
        pthread_mutex_lock(&s->lock);
        if (s->r_writes || s->r_prepares || s->r_played || s->r_xruns)
            slog(s, "sound: pid %d, %u Hz stream (period %llu, buffer %llu frames), 10 s: %llu writes of %llu "
                              "frames in all, %.1f s played, %llu times dry, %llu writes refused for it, %llu prepares, "
                              "%llu starts; now %s with %llu frames queued, cushion %u ms (largest %u)", s->pid,
                        s->rate,
                        (unsigned long long)s->period_size, (unsigned long long)s->buffer_size,
                        (unsigned long long)s->r_writes, (unsigned long long)s->r_written,
                        s->rate ? (double)s->r_played / s->rate : 0.0, (unsigned long long)s->r_xruns,
                        (unsigned long long)s->r_epipe, (unsigned long long)s->r_prepares,
                        (unsigned long long)s->r_starts,
                        s->state >= 0 && s->state <= STATE_PAUSED ? state_names[s->state] : "?",
                        (unsigned long long)queued(s), s->cushion_us / 1000, s->r_cushion_max_us / 1000);
        s->r_writes = s->r_written = s->r_played = s->r_xruns = s->r_prepares = s->r_starts = s->r_epipe = 0;
        s->r_cushion_max_us = s->cushion_us;
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&streams_lock);
}
