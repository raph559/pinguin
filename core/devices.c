// The layer's own devices (devices.h). The controller is described as Linux's xpad driver describes a wired Xbox
// 360 pad, which SDL and Godot know by its identifiers.
#include "devices.h"
#include "pinguin.h"
#include "pinguin_signal.h"
#include "proc.h"
#include "sound.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { EV_SYN_L = 0, EV_KEY_L = 1, EV_ABS_L = 3, EV_FF_L = 0x15 };
// Force feedback, as xpad gets it from the kernel's ff-memless: rumble, periodic effects played as rumble, and a gain.
enum { FF_RUMBLE_L = 0x50, FF_PERIODIC_L = 0x51, FF_SQUARE_L = 0x58, FF_TRIANGLE_L = 0x59, FF_SINE_L = 0x5a,
       FF_SAW_UP_L = 0x5b, FF_SAW_DOWN_L = 0x5c, FF_GAIN_L = 0x60 };
static const uint8_t ff_bits[] = {FF_RUMBLE_L, FF_PERIODIC_L, FF_SQUARE_L, FF_TRIANGLE_L, FF_SINE_L, FF_SAW_UP_L,
                                  FF_SAW_DOWN_L, FF_GAIN_L};
enum { ABS_X_L = 0, ABS_Y_L = 1, ABS_Z_L = 2, ABS_RX_L = 3, ABS_RY_L = 4, ABS_RZ_L = 5, ABS_HAT0X_L = 0x10,
       ABS_HAT0Y_L = 0x11 };

// In the order of the PINGUIN_PAD_ bits.
static const uint16_t keys[] = {0x130 /* A */, 0x131 /* B */, 0x133 /* X */, 0x134 /* Y */, 0x136 /* TL */,
                                0x137 /* TR */, 0x13a /* SELECT */, 0x13b /* START */, 0x13c /* MODE */,
                                0x13d /* THUMBL */, 0x13e /* THUMBR */};
static const uint8_t axes[] = {ABS_X_L, ABS_Y_L, ABS_Z_L, ABS_RX_L, ABS_RY_L, ABS_RZ_L, ABS_HAT0X_L, ABS_HAT0Y_L};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct linux_input_event { int64_t seconds, microseconds; uint16_t type, code; int32_t value; };
// What an i386 program reads and writes (FEX passes its reads, writes and ioctls on as they are): the same with a 32-bit
// timeval, 16 bytes, as the kernel's compat layer gives it.
struct linux_input_event32 { int32_t seconds, microseconds; uint16_t type, code; int32_t value; };
_Static_assert(sizeof(struct linux_input_event32) == 16, "i386 struct input_event");
struct linux_absinfo { int32_t value, minimum, maximum, fuzz, flat, resolution; };
// struct ff_effect (48 bytes on arm64 and x86-64: the union holds a pointer, so it starts at 16).
struct linux_ff_effect {
    uint16_t type;
    int16_t id;
    uint16_t direction, trigger_button, trigger_interval, length, delay, padding;
    union {
        struct { uint16_t strong, weak; } rumble;
        struct { uint16_t waveform, period; int16_t magnitude, offset; uint16_t phase; } periodic;
        uint64_t raw[4];
    } u;
};
_Static_assert(sizeof(struct linux_ff_effect) == 48, "struct ff_effect");
// On i386 the union's pointer is 4 bytes: the union still starts at 16, and the whole is 44 bytes.
enum { FF_EFFECT32_SIZE = 44 };

enum { MAX_OPEN = 16 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pinguin_native_gamepad pad;
static int readers[MAX_OPEN];  // our end of each open of the controller, plus one; 0 is free
// Who opened each, for the log: a program that keeps the controller open turns the app's keyboard and mouse
// mapping off (ios/Engine/Gamepad.m).
// x86_32: it was opened by a 32-bit x86 program, which reads 16-byte events.
static struct { int pid; unsigned serial; bool used_ff, x86_32; char name[48]; } reader_owner[MAX_OPEN];
static unsigned reader_serial;

// Uploaded effects, 16 as ff-memless keeps, each owned by the open that uploaded it (its serial; 0 is free) and gone
// with it. Levels are 0 to 65535 for the strong and the weak motor; times are CLOCK_MONOTONIC nanoseconds.
enum { EFFECTS = 16 };
static struct effect {
    unsigned owner;
    uint16_t strong, weak, length, delay;  // length 0: until stopped
    int32_t plays;                         // plays left; 0 stopped
    uint64_t play_at, stop_at;
} effects[EFFECTS];
static uint32_t gain = 0xffff;
static void (*rumble_sink)(uint16_t strong, uint16_t weak, void *context);
static void *rumble_context;
static pthread_cond_t rumble_wake = PTHREAD_COND_INITIALIZER;
static bool rumble_running;
static void erase_effects(unsigned owner);

static int reader_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_OPEN; i++) n += readers[i] != 0;
    return n;
}

static struct pinguin_proc *current_proc(void) {
    pinguin_ctx *ctx = pinguin_current_ctx();
    return ctx && ctx->thread ? ctx->thread->proc : NULL;
}

// Caller holds lock.
static void drop_reader(int i, const char *why) {
    close(readers[i] - 1);
    readers[i] = 0;
    pinguin_log(current_proc(), "gamepad: pid %d (%s) %s /dev/input/event0; %d reader(s) left", reader_owner[i].pid,
                reader_owner[i].name, why, reader_count());
}

// The guest's file for an open of the controller is gone (its last descriptor closed): that open stops counting
// as a reader at once, not at the controller's next event.
struct reader_ticket { int slot; unsigned serial; };
static void reader_closed(void *object) {
    struct reader_ticket *ticket = object;
    pthread_mutex_lock(&lock);
    if (readers[ticket->slot] && reader_owner[ticket->slot].serial == ticket->serial) drop_reader(ticket->slot, "closed");
    erase_effects(ticket->serial);  // as Linux flushes an evdev file's effects when it is closed
    pthread_mutex_unlock(&lock);
    free(ticket);
}
static void (*audio_sink)(int fd, void *context);
static void *audio_context;

static int axis_value(const pinguin_native_gamepad *s, unsigned axis) {
    switch (axis) {
    case ABS_X_L: return s->lx;
    case ABS_Y_L: return s->ly;
    case ABS_Z_L: return s->lt;
    case ABS_RX_L: return s->rx;
    case ABS_RY_L: return s->ry;
    case ABS_RZ_L: return s->rt;
    case ABS_HAT0X_L: return s->hat_x;
    case ABS_HAT0Y_L: return s->hat_y;
    default: return 0;
    }
}

static struct linux_absinfo axis_info(unsigned axis) {
    if (axis == ABS_Z_L || axis == ABS_RZ_L) return (struct linux_absinfo){0, 0, 255, 0, 0, 0};
    if (axis == ABS_HAT0X_L || axis == ABS_HAT0Y_L) return (struct linux_absinfo){0, -1, 1, 0, 0, 0};
    return (struct linux_absinfo){0, -32768, 32767, 16, 128, 0};
}

// Caller holds lock. Gives every open one event; an open the guest closed is dropped.
static void send_event(uint16_t type, uint16_t code, int32_t value) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct linux_input_event event = {now.tv_sec, now.tv_nsec / 1000, type, code, value};
    struct linux_input_event32 event32 = {(int32_t)now.tv_sec, (int32_t)(now.tv_nsec / 1000), type, code, value};
    for (int i = 0; i < MAX_OPEN; i++) {
        if (!readers[i]) continue;
        bool narrow = reader_owner[i].x86_32;
        if (send(readers[i] - 1, narrow ? (const void *)&event32 : &event, narrow ? sizeof(event32) : sizeof(event),
                 MSG_DONTWAIT) >= 0)
            continue;
        if (errno == EAGAIN || errno == ENOBUFS) continue;  // a reader far behind misses events
        drop_reader(i, "no longer reads");
    }
}

void pinguin_native_set_gamepad(const pinguin_native_gamepad *state) {
    pthread_mutex_lock(&lock);
    bool changed = false;
    for (unsigned i = 0; i < COUNT(keys); i++) {
        int now = (state->buttons >> i) & 1;
        if (now == (int)((pad.buttons >> i) & 1)) continue;
        send_event(EV_KEY_L, keys[i], now);
        changed = true;
    }
    for (unsigned i = 0; i < COUNT(axes); i++) {
        int now = axis_value(state, axes[i]);
        if (now == axis_value(&pad, axes[i])) continue;
        send_event(EV_ABS_L, axes[i], now);
        changed = true;
    }
    pad = *state;
    if (changed) send_event(EV_SYN_L, 0, 0);
    pthread_mutex_unlock(&lock);
}

int pinguin_native_gamepad_readers(void) {
    pthread_mutex_lock(&lock);
    int n = 0;
    for (int i = 0; i < MAX_OPEN; i++) n += readers[i] != 0;
    pthread_mutex_unlock(&lock);
    return n;
}

void pinguin_native_set_audio_sink(void (*sink)(int fd, void *context), void *context) {
    pthread_mutex_lock(&lock);
    audio_sink = sink;
    audio_context = context;
    pthread_mutex_unlock(&lock);
}

int pinguin_device_at(const char *abs) {
    if (!strcmp(abs, "/dev/input")) return PINGUIN_DEVICE_INPUT_DIR;
    if (!strcmp(abs, "/dev/input/event0")) return PINGUIN_DEVICE_GAMEPAD;
    if (!strcmp(abs, "/dev/pinguin-audio")) return PINGUIN_DEVICE_AUDIO;
    if (!strcmp(abs, "/dev/snd")) return PINGUIN_DEVICE_SND_DIR;
    if (!strcmp(abs, "/dev/snd/controlC0")) return PINGUIN_DEVICE_SND_CTL;
    if (!strcmp(abs, "/dev/snd/pcmC0D0p")) return PINGUIN_DEVICE_SND_PCM;
    return 0;
}

// A pair whose first end is the guest's file; the second is returned in *ours.
static int pair(int type, int buffer, int *guest, int *ours) {
    int fds[2];
    if (socketpair(AF_UNIX, type, 0, fds)) return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        if (buffer) {
            setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
            setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
        }
    }
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fds[1], SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    *guest = fds[0];
    *ours = fds[1];
    return 0;
}

int pinguin_device_audio_stream(void) {
    int guest, ours = -1;
    pthread_mutex_lock(&lock);
    if (audio_sink && !pair(SOCK_STREAM, 8192, &guest, &ours)) audio_sink(ours, audio_context);
    pthread_mutex_unlock(&lock);
    if (ours < 0) return -1;
    fcntl(guest, F_SETFL, fcntl(guest, F_GETFL) | O_NONBLOCK);
    return guest;
}

int pinguin_device_open(int device, const char *abs, int flags, struct pinguin_file **out) {
    if (device == PINGUIN_DEVICE_SND_CTL || device == PINGUIN_DEVICE_SND_PCM) return pinguin_sound_open(device, flags, out);
    int guest, ours, ticket_slot = -1;
    unsigned ticket_serial = 0;
    pthread_mutex_lock(&lock);
    int r = 0;
    if (device == PINGUIN_DEVICE_GAMEPAD) {
        int slot = 0;
        while (slot < MAX_OPEN && readers[slot]) slot++;
        if (slot == MAX_OPEN) r = -PINGUIN_EMFILE;
        else if (pair(SOCK_DGRAM, 0, &guest, &ours)) r = -PINGUIN_ENOMEM;
        else {
            fcntl(ours, F_SETFL, fcntl(ours, F_GETFL) | O_NONBLOCK);
            readers[slot] = ours + 1;
            pinguin_ctx *ctx = pinguin_current_ctx();
            struct pinguin_proc *p = current_proc();
            const char *base = p ? strrchr(p->exe, '/') : NULL;
            bool named = ctx && ctx->thread && ctx->thread->name[0];
            reader_owner[slot].pid = p ? p->pid : 0;
            reader_owner[slot].serial = ++reader_serial;
            reader_owner[slot].used_ff = false;
            reader_owner[slot].x86_32 = p && p->x86_32;
            snprintf(reader_owner[slot].name, sizeof(reader_owner[slot].name), "%s%s%s", base ? base + 1 : "?",
                     named ? ", thread " : "", named ? ctx->thread->name : "");
            pinguin_log(p, "gamepad: pid %d (%s) opened /dev/input/event0; %d reader(s)", reader_owner[slot].pid,
                        reader_owner[slot].name, reader_count());
            ticket_slot = slot;
            ticket_serial = reader_serial;
        }
    } else {
        // A small buffer: what is written waits there before it is heard.
        if (!audio_sink) r = -PINGUIN_ENOENT;
        else if (pair(SOCK_STREAM, 8192, &guest, &ours)) r = -PINGUIN_ENOMEM;
        else audio_sink(ours, audio_context);
    }
    pthread_mutex_unlock(&lock);
    if (r) return r;
    if (flags & PINGUIN_O_NONBLOCK) fcntl(guest, F_SETFL, fcntl(guest, F_GETFL) | O_NONBLOCK);
    struct pinguin_file *f = pinguin_file_host(guest, flags & ~PINGUIN_O_CLOEXEC, abs);
    if (!f) {
        close(guest);
        return -PINGUIN_ENOMEM;
    }
    f->device = device;
    if (ticket_slot >= 0) {
        struct reader_ticket *ticket = malloc(sizeof(*ticket));
        if (ticket) {
            *ticket = (struct reader_ticket){ticket_slot, ticket_serial};
            f->object = ticket;
            f->object_free = reader_closed;
        }
    }
    *out = f;
    return 0;
}

void pinguin_device_stat(int device, struct pinguin_linux_stat *st) {
    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;
    st->st_uid = st->st_gid = 1000;
    st->st_blksize = 4096;
    if (device == PINGUIN_DEVICE_INPUT_DIR || device == PINGUIN_DEVICE_SND_DIR) {
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
        return;
    }
    st->st_mode = S_IFCHR | 0666;
    // Linux numbers: input major 13, event devices from minor 64; sound major 116 (control 0, playback 16).
    st->st_rdev = device == PINGUIN_DEVICE_GAMEPAD   ? (13u << 8) | 64
                  : device == PINGUIN_DEVICE_SND_CTL ? (116u << 8) | 0
                  : device == PINGUIN_DEVICE_SND_PCM ? (116u << 8) | 16
                                                : (14u << 8) | 3;
    st->st_ino = (uint64_t)device;
}

static void set_bit(uint8_t *map, size_t size, unsigned bit) {
    if (bit / 8 < size) map[bit / 8] |= (uint8_t)(1u << (bit % 8));
}

static long copy_text(void *argument, size_t size, const char *text) {
    size_t n = strlen(text) + 1;
    if (n > size) n = size;
    memcpy(argument, text, n);
    return (long)n;
}

static uint64_t monotonic_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// Caller holds lock. The motors' levels now, summed over the effects playing and scaled by the gain as ff-memless
// does, and when they next change: UINT64_MAX when only a write can change them.
static uint64_t rumble_levels(uint64_t now, uint32_t *strong, uint32_t *weak) {
    uint64_t next = UINT64_MAX;
    *strong = *weak = 0;
    for (int i = 0; i < EFFECTS; i++) {
        struct effect *e = &effects[i];
        if (!e->owner || !e->plays) continue;
        while (e->plays && e->length && now >= e->stop_at) {  // one play over: the next starts after the delay
            if (--e->plays) {
                e->play_at = e->stop_at + e->delay * 1000000ull;
                e->stop_at = e->play_at + e->length * 1000000ull;
            }
        }
        if (!e->plays) continue;
        if (now < e->play_at) {
            if (e->play_at < next) next = e->play_at;
            continue;
        }
        *strong += e->strong * gain / 0xffff;
        *weak += e->weak * gain / 0xffff;
        if (e->length && e->stop_at < next) next = e->stop_at;
    }
    if (*strong > 0xffff) *strong = 0xffff;
    if (*weak > 0xffff) *weak = 0xffff;
    return next;
}

// Gives the app the motors' levels each time they change, until the process ends.
static void *rumble_main(void *unused) {
    (void)unused;
    uint32_t sent_strong = 0, sent_weak = 0;
    pthread_mutex_lock(&lock);
    for (;;) {
        uint64_t now = monotonic_ns();
        uint32_t strong, weak;
        uint64_t next = rumble_levels(now, &strong, &weak);
        if (strong != sent_strong || weak != sent_weak) {
            void (*sink)(uint16_t, uint16_t, void *) = rumble_sink;
            void *context = rumble_context;
            sent_strong = strong;
            sent_weak = weak;
            pthread_mutex_unlock(&lock);
            if (sink) sink((uint16_t)strong, (uint16_t)weak, context);
            pthread_mutex_lock(&lock);
            continue;
        }
        if (next == UINT64_MAX) {
            pthread_cond_wait(&rumble_wake, &lock);
            continue;
        }
        struct timespec at;
        clock_gettime(CLOCK_REALTIME, &at);
        uint64_t wait = next - now, ns = (uint64_t)at.tv_nsec + wait % 1000000000ull;
        at.tv_sec += (time_t)(wait / 1000000000ull + ns / 1000000000ull);
        at.tv_nsec = (long)(ns % 1000000000ull);
        pthread_cond_timedwait(&rumble_wake, &lock, &at);
    }
    return NULL;
}

// Caller holds lock.
static void rumble_changed(void) {
    if (!rumble_running) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, rumble_main, NULL)) return;
        pthread_detach(thread);
        rumble_running = true;
    }
    pthread_cond_signal(&rumble_wake);
}

// Caller holds lock.
static void erase_effects(unsigned owner) {
    bool any = false;
    for (int i = 0; i < EFFECTS; i++) {
        if (effects[i].owner != owner) continue;
        effects[i] = (struct effect){0};
        any = true;
    }
    if (any) rumble_changed();
}

void pinguin_native_set_rumble_sink(void (*sink)(uint16_t strong, uint16_t weak, void *context), void *context) {
    pthread_mutex_lock(&lock);
    rumble_sink = sink;
    rumble_context = context;
    pthread_mutex_unlock(&lock);
}

static unsigned file_serial(const struct pinguin_file *f) {
    const struct reader_ticket *ticket = f ? f->object : NULL;
    return ticket ? ticket->serial : 0;
}

// Caller holds lock. Logs a program's first effect, so the log tells which games ask for rumble.
static void note_first_effect(unsigned owner, const struct linux_ff_effect *e) {
    for (int i = 0; i < MAX_OPEN; i++) {
        if (!readers[i] || reader_owner[i].serial != owner || reader_owner[i].used_ff) continue;
        reader_owner[i].used_ff = true;
        pinguin_log(current_proc(), "gamepad: pid %d (%s) uploads force feedback: type 0x%x, strong %u weak %u, %u ms%s",
                    reader_owner[i].pid, reader_owner[i].name, e->type,
                    e->type == FF_RUMBLE_L ? e->u.rumble.strong : (unsigned)abs(e->u.periodic.magnitude),
                    e->type == FF_RUMBLE_L ? e->u.rumble.weak : (unsigned)abs(e->u.periodic.magnitude), e->length,
                    rumble_sink ? "" : " (nothing plays it)");
    }
}

// EVIOCSFF: input_ff_upload. A new effect (id -1) gets a free slot; an existing one must be the caller's.
static long upload_effect(const struct pinguin_file *f, struct linux_ff_effect *e) {
    unsigned owner = file_serial(f);
    if (!owner) return -PINGUIN_EINVAL;
    uint16_t strong, weak;
    if (e->type == FF_RUMBLE_L) {
        strong = e->u.rumble.strong;
        weak = e->u.rumble.weak;
    } else if (e->type == FF_PERIODIC_L) {
        uint16_t w = e->u.periodic.waveform;
        if (w != FF_SQUARE_L && w != FF_TRIANGLE_L && w != FF_SINE_L && w != FF_SAW_UP_L && w != FF_SAW_DOWN_L)
            return -PINGUIN_EINVAL;
        // Both motors at the magnitude (0x7fff full), the envelope left out.
        uint32_t level = (uint32_t)abs(e->u.periodic.magnitude) * 0xffff / 0x7fff;
        strong = weak = (uint16_t)(level > 0xffff ? 0xffff : level);
    } else {
        return -PINGUIN_EINVAL;
    }
    pthread_mutex_lock(&lock);
    int id = e->id;
    long r = 0;
    if (id == -1) {
        for (id = 0; id < EFFECTS && effects[id].owner; id++) {}
        if (id == EFFECTS) r = -PINGUIN_ENOSPC;
    } else if (id < 0 || id >= EFFECTS || !effects[id].owner) {
        r = -PINGUIN_EINVAL;
    } else if (effects[id].owner != owner) {
        r = -PINGUIN_EACCES;
    }
    if (!r) {
        struct effect *slot = &effects[id];
        bool playing = slot->owner && slot->plays;
        slot->owner = owner;
        slot->strong = strong;
        slot->weak = weak;
        slot->delay = e->delay;
        if (playing && slot->length != e->length) slot->stop_at = slot->play_at + e->length * 1000000ull;
        slot->length = e->length;
        e->id = (int16_t)id;
        note_first_effect(owner, e);
        if (playing) rumble_changed();  // a playing effect changes at once, as ff-memless updates it
    }
    pthread_mutex_unlock(&lock);
    return r;
}

// EVIOCRMFF: input_ff_erase.
static long remove_effect(const struct pinguin_file *f, long id) {
    unsigned owner = file_serial(f);
    pthread_mutex_lock(&lock);
    long r = 0;
    if (id < 0 || id >= EFFECTS || !effects[id].owner) r = -PINGUIN_EINVAL;
    else if (effects[id].owner != owner) r = -PINGUIN_EACCES;
    else {
        effects[id] = (struct effect){0};
        rumble_changed();
    }
    pthread_mutex_unlock(&lock);
    return r;
}

long pinguin_gamepad_write(struct pinguin_file *f, const void *buffer, size_t length) {
    (void)f;
    struct linux_input_event event;
    struct pinguin_proc *p = current_proc();
    size_t size = p && p->x86_32 ? sizeof(struct linux_input_event32) : sizeof(event);
    if (length && length < size) return -PINGUIN_EINVAL;
    size_t done = 0;
    bool changed = false;
    pthread_mutex_lock(&lock);
    for (; done + size <= length; done += size) {
        if (size == sizeof(event)) {
            memcpy(&event, (const uint8_t *)buffer + done, sizeof(event));
        } else {
            struct linux_input_event32 narrow;
            memcpy(&narrow, (const uint8_t *)buffer + done, sizeof(narrow));
            event = (struct linux_input_event){narrow.seconds, narrow.microseconds, narrow.type, narrow.code, narrow.value};
        }
        if (event.type != EV_FF_L) continue;  // xpad takes no other events from programs (its lights are LEDs)
        if (event.code == FF_GAIN_L) {
            if ((uint32_t)event.value <= 0xffff) gain = (uint32_t)event.value;
            changed = true;
        } else if (event.code < EFFECTS && effects[event.code].owner) {
            // Any open may play or stop an effect (input_ff_event checks only that it exists).
            struct effect *e = &effects[event.code];
            if (event.value > 0) {
                e->plays = event.value;
                e->play_at = monotonic_ns() + e->delay * 1000000ull;
                e->stop_at = e->play_at + e->length * 1000000ull;
            } else {
                e->plays = 0;
            }
            changed = true;
        }
    }
    if (changed) rumble_changed();
    pthread_mutex_unlock(&lock);
    return (long)done;
}

long pinguin_gamepad_ioctl(struct pinguin_file *f, unsigned long request, void *argument, uint64_t value) {
    unsigned nr = request & 0xff, type = (request >> 8) & 0xff, size = (request >> 16) & 0x3fff;
    if (type != 'E') return -PINGUIN_ENOTTY;
    if (nr == 0x01) {  // EVIOCGVERSION
        *(int32_t *)argument = 0x010001;
        return 0;
    }
    if (nr == 0x02) {  // EVIOCGID: bus (USB), vendor, product, version
        static const uint16_t id[4] = {3, 0x045e, 0x028e, 0x0110};
        memcpy(argument, id, sizeof(id));
        return 0;
    }
    if (nr == 0x06) return copy_text(argument, size, "Microsoft X-Box 360 pad");
    if (nr == 0x07) return copy_text(argument, size, "pinguin/input0");
    if (nr == 0x08) return -PINGUIN_ENOENT;  // no unique identifier
    if (nr == 0x09 || (nr >= 0x19 && nr <= 0x1b)) {  // properties, lights, sounds, switches: none
        memset(argument, 0, size);
        return (long)size;
    }
    if (nr == 0x18) {  // EVIOCGKEY: what is held
        memset(argument, 0, size);
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < COUNT(keys); i++)
            if (pad.buttons & (1u << i)) set_bit(argument, size, keys[i]);
        pthread_mutex_unlock(&lock);
        return (long)size;
    }
    if (nr >= 0x20 && nr < 0x40) {  // EVIOCGBIT: which events, keys and axes there are
        memset(argument, 0, size);
        unsigned event = nr - 0x20;
        if (event == 0) {
            set_bit(argument, size, EV_SYN_L);
            set_bit(argument, size, EV_KEY_L);
            set_bit(argument, size, EV_ABS_L);
            set_bit(argument, size, EV_FF_L);
        } else if (event == EV_FF_L) {
            for (unsigned i = 0; i < COUNT(ff_bits); i++) set_bit(argument, size, ff_bits[i]);
        } else if (event == EV_KEY_L) {
            for (unsigned i = 0; i < COUNT(keys); i++) set_bit(argument, size, keys[i]);
        } else if (event == EV_ABS_L) {
            for (unsigned i = 0; i < COUNT(axes); i++) set_bit(argument, size, axes[i]);
        }
        return (long)size;
    }
    if (nr >= 0x40 && nr < 0x80) {  // EVIOCGABS
        unsigned axis = nr - 0x40;
        bool known = false;
        for (unsigned i = 0; i < COUNT(axes); i++) known |= axes[i] == axis;
        if (!known) return -PINGUIN_EINVAL;
        struct linux_absinfo info = axis_info(axis);
        pthread_mutex_lock(&lock);
        info.value = axis_value(&pad, axis);
        pthread_mutex_unlock(&lock);
        memcpy(argument, &info, size < sizeof(info) ? size : sizeof(info));
        return 0;
    }
    if (nr == 0x80) {  // EVIOCSFF: the effect's new id is written back; 44 bytes from an i386 program
        if (size != sizeof(struct linux_ff_effect) && size != FF_EFFECT32_SIZE) return -PINGUIN_EINVAL;
        struct linux_ff_effect effect;
        memset(&effect, 0, sizeof(effect));
        memcpy(&effect, argument, size);
        long r = upload_effect(f, &effect);
        if (!r) memcpy(argument, &effect, size);
        return r;
    }
    if (nr == 0x81) return remove_effect(f, (long)(int32_t)value);  // EVIOCRMFF: the id is the argument itself
    if (nr == 0x84) {  // EVIOCGEFFECTS: how many effects play at once
        *(int32_t *)argument = EFFECTS;
        return 0;
    }
    if (nr == 0x90 || nr == 0x91 || nr == 0xa0) return 0;  // grab, revoke, clock: nothing to do
    return -PINGUIN_EINVAL;
}
