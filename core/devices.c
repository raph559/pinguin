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

enum { EV_SYN_L = 0, EV_KEY_L = 1, EV_ABS_L = 3 };
enum { ABS_X_L = 0, ABS_Y_L = 1, ABS_Z_L = 2, ABS_RX_L = 3, ABS_RY_L = 4, ABS_RZ_L = 5, ABS_HAT0X_L = 0x10,
       ABS_HAT0Y_L = 0x11 };

// In the order of the PINGUIN_PAD_ bits.
static const uint16_t keys[] = {0x130 /* A */, 0x131 /* B */, 0x133 /* X */, 0x134 /* Y */, 0x136 /* TL */,
                                0x137 /* TR */, 0x13a /* SELECT */, 0x13b /* START */, 0x13c /* MODE */,
                                0x13d /* THUMBL */, 0x13e /* THUMBR */};
static const uint8_t axes[] = {ABS_X_L, ABS_Y_L, ABS_Z_L, ABS_RX_L, ABS_RY_L, ABS_RZ_L, ABS_HAT0X_L, ABS_HAT0Y_L};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct linux_input_event { int64_t seconds, microseconds; uint16_t type, code; int32_t value; };
struct linux_absinfo { int32_t value, minimum, maximum, fuzz, flat, resolution; };

enum { MAX_OPEN = 16 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pinguin_native_gamepad pad;
static int readers[MAX_OPEN];  // our end of each open of the controller, plus one; 0 is free
// Who opened each, for the log: a program that keeps the controller open turns the app's keyboard and mouse
// mapping off (ios/Engine/Gamepad.m).
static struct { int pid; unsigned serial; char name[48]; } reader_owner[MAX_OPEN];
static unsigned reader_serial;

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
    for (int i = 0; i < MAX_OPEN; i++) {
        if (!readers[i]) continue;
        if (send(readers[i] - 1, &event, sizeof(event), MSG_DONTWAIT) >= 0) continue;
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

long pinguin_gamepad_ioctl(unsigned long request, void *argument) {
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
    if (nr == 0x84) {  // EVIOCGEFFECTS: no force feedback
        *(int32_t *)argument = 0;
        return 0;
    }
    if (nr == 0x90 || nr == 0x91 || nr == 0xa0) return 0;  // grab, revoke, clock: nothing to do
    return -PINGUIN_EINVAL;
}
