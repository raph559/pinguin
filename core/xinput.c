// Keyboard and mouse input into the guest's X session (include/pinguin.h), through the X server's XTEST extension:
// the same requests xdotool makes. The screen itself arrives over RFB, whose pointer events only carry a position on
// the screen; a game that captures the pointer (it warps it back to the middle of its window each frame and reads how
// far it moved) needs motion relative to wherever the pointer is now, which only the X server knows. XTEST moves it by
// an amount, as a mouse does.
//
// The X protocol is spoken directly (no Xlib on the host): the connection setup, QueryExtension, GetKeyboardMapping,
// XTEST's FakeInput, GrabPointer to learn whether a program holds the pointer, and XFIXES' GetCursorImage for the
// pointer's shape and place (the screen comes without it: the front end draws it). A thread reads what the server
// sends afterwards and hands over the one reply waited for.
#include "pinguin.h"
#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // the connection and what is sent on it
static pthread_cond_t answered = PTHREAD_COND_INITIALIZER;
static int conn = -1;
static unsigned generation;  // bumped by each open: an old reader thread leaves a newer connection alone
static uint8_t xtest_opcode;
static uint32_t root_window;
static uint16_t sequence;    // of the last request sent
static int waiting_for = -1; // the sequence number whose reply is wanted
static uint8_t answer[32];   // its reply (answer[0] 1), or the error (answer[0] 0)
static uint8_t *answer_extra;  // what followed the reply's 32 bytes, for the asker to free
static size_t answer_extra_len;
static bool have_answer;
static uint8_t xfixes_opcode;  // 0 without XFIXES
static uint8_t xfixes_event;   // its first event number (CursorNotify is the next one)
static uint8_t randr_opcode;   // 0 without RANDR
static _Atomic unsigned shape_changes;  // counted by the reader as the server reports them
static _Atomic unsigned resize_gen;     // bumped after each successful pinguin_native_x11_resize
static void (*_Atomic resize_hook)(int width, int height);  // pinguin_native_x11_set_resize_hook
// The X screen's size as guest programs are offered it (core/x11_modes.c): absent where this file is built alone.
__attribute__((weak)) void pinguin_x11_screen_size_is(int width, int height);
static uint8_t min_keycode, keysyms_per_keycode;
static uint32_t *keymap;     // (max - min + 1) * keysyms_per_keycode keysyms
static unsigned keymap_count;

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = send(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

// Requesting a window close uses a separate connection so it has its own deadline and never queues behind input.
struct close_connection {
    int fd;
    int64_t deadline_ms;
};

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool close_transfer(struct close_connection *c, void *data, size_t length, bool sending) {
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    uint8_t *bytes = data;
    struct pollfd ready = {.fd = c->fd, .events = sending ? POLLOUT : POLLIN};
    while (length) {
        int64_t remaining = c->deadline_ms - monotonic_ms();
        if (remaining <= 0) return false;
        int result = poll(&ready, 1, (int)remaining);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0 || !(ready.revents & ready.events)) return false;
        ssize_t used = sending ? send(c->fd, bytes, length, flags) : recv(c->fd, bytes, length, MSG_DONTWAIT);
        if (used < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (used <= 0) return false;
        bytes += used;
        length -= (size_t)used;
    }
    return true;
}

static uint32_t x11_word(const uint8_t *bytes) {
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

// The root window of the first screen, and that screen's size when width and height are given; 0 on failure.
static uint32_t close_setup_screen(struct close_connection *c, unsigned *width, unsigned *height) {
    uint8_t setup[12] = {'l', 0, 11};  // X11, little-endian, no authentication on the guest display
    uint8_t head[8];
    if (!close_transfer(c, setup, sizeof(setup), true) || !close_transfer(c, head, sizeof(head), false) || head[0] != 1)
        return 0;
    size_t length = ((size_t)head[6] | (size_t)head[7] << 8) * 4;
    if (length < 36) return 0;
    uint8_t *info = malloc(length);
    if (!info) return 0;
    uint32_t root = 0;
    if (close_transfer(c, info, length, false)) {
        size_t vendor = (size_t)info[16] | (size_t)info[17] << 8;
        size_t offset = 32 + ((vendor + 3) & ~(size_t)3) + (size_t)info[21] * 8;
        if (info[20] && offset + 24 <= length) {
            root = x11_word(info + offset);
            if (width) *width = (unsigned)info[offset + 20] | (unsigned)info[offset + 21] << 8;
            if (height) *height = (unsigned)info[offset + 22] | (unsigned)info[offset + 23] << 8;
        }
    }
    free(info);
    return root;
}

static uint32_t close_setup(struct close_connection *c) { return close_setup_screen(c, NULL, NULL); }

static bool close_query(struct close_connection *c, void *request, size_t bytes, uint8_t *head, void *extra, size_t cap) {
    if (!close_transfer(c, request, bytes, true) || !close_transfer(c, head, 32, false) || head[0] != 1) return false;
    uint32_t words = x11_word(head + 4);
    return words <= cap / 4 && close_transfer(c, extra, (size_t)words * 4, false);
}

static uint32_t close_atom(struct close_connection *c, const char *name) {
    size_t length = strlen(name), bytes = 8 + ((length + 3) & ~(size_t)3);
    uint8_t request[32] = {16, 1}, reply[32];  // InternAtom, only-if-exists
    if (bytes > sizeof(request)) return 0;
    request[2] = (uint8_t)(bytes / 4);
    request[4] = (uint8_t)length;
    memcpy(request + 8, name, length);
    return close_query(c, request, bytes, reply, NULL, 0) ? x11_word(reply + 8) : 0;
}

static unsigned close_property(struct close_connection *c, uint32_t window, uint32_t property, uint32_t type,
                               uint8_t format, void *data, size_t cap) {
    uint32_t request[6] = {20 | (6u << 16), window, property, type, 0, (uint32_t)(cap / 4)};  // GetProperty
    uint8_t reply[32];
    if (!property || !close_query(c, request, sizeof(request), reply, data, cap) || reply[1] != format ||
        (type && x11_word(reply + 8) != type) || x11_word(reply + 12)) return 0;
    uint32_t count = x11_word(reply + 16);
    return (uint64_t)count * (format / 8) <= (uint64_t)x11_word(reply + 4) * 4 ? count : 0;
}

enum { X_ATOM = 4, X_STRING = 31, X_WINDOW = 33, X_WM_NAME = 39 };

// A window's title: _NET_WM_NAME in UTF-8, else WM_NAME. Its length, 0 for none or one longer than cap.
static unsigned window_title(struct close_connection *c, uint32_t window, uint32_t net_wm_name, uint32_t utf8_string,
                             uint8_t *name, size_t cap) {
    unsigned length = utf8_string ? close_property(c, window, net_wm_name, utf8_string, 8, name, cap) : 0;
    return length ? length : close_property(c, window, X_WM_NAME, X_STRING, 8, name, cap);
}

int pinguin_native_x11_window_titles(int fd, char *out, size_t cap) {
    if (fd < 0 || !out || !cap) return -1;
    out[0] = 0;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    struct close_connection c = {.fd = fd, .deadline_ms = monotonic_ms() + 1000};
    uint32_t root = close_setup(&c);
    if (!root) return -1;
    uint32_t client_list = close_atom(&c, "_NET_CLIENT_LIST");
    if (!client_list) return 0;  // no window manager has set it up yet
    uint32_t net_wm_name = close_atom(&c, "_NET_WM_NAME"), utf8_string = close_atom(&c, "UTF8_STRING");
    uint32_t windows[64];
    unsigned n = close_property(&c, root, client_list, X_WINDOW, 32, windows, sizeof(windows));
    size_t used = 0;
    int count = 0;
    uint32_t listed[64];
    for (unsigned i = 0; i < n; i++) {
        uint8_t name[256];
        unsigned length = window_title(&c, windows[i], net_wm_name, utf8_string, name, sizeof(name));
        if (!length) continue;
        if (used + length + 2 > cap) break;
        for (unsigned j = 0; j < length; j++) out[used++] = name[j] == '\n' || !name[j] ? ' ' : (char)name[j];
        out[used++] = '\n';
        out[used] = 0;
        listed[count++] = windows[i];
    }
    // Same order as the titles returned to the caller. No extra X requests.
    const char *trace = getenv("PINGUIN_NATIVE_IPC_TRACE");
    if (trace && !strcmp(trace, "1")) {
        static _Thread_local uint32_t last[64];
        static _Thread_local int previous, reports;
        size_t bytes = (size_t)count * sizeof(*listed);
        if (reports < 16 && (previous != count || memcmp(last, listed, bytes))) {
            memcpy(last, listed, bytes);
            previous = count;
            reports++;
            char line[768] = {0};
            size_t used = 0;
            for (int i = 0; i < count; i++)
                used += (size_t)snprintf(line + used, sizeof(line) - used, " 0x%x", listed[i]);
            fprintf(stderr, "PINGUIN x11 listed: %d windows in title order%s\n", count, line);
        }
    }
    return count;
}

// Whether a strip of a window holds one colour throughout (in *colour when not NULL): what is left where a program
// does not draw. False when the strip cannot be read (not on the screen, a depth other than 24 or 32).
static bool strip_uniform(struct close_connection *c, uint32_t window, int x, int y, int w, int h, uint32_t *colour) {
    uint32_t pixels[2048];
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h > sizeof(pixels) / 4) return false;
    uint32_t request[5] = {73 | (2u << 8) | (5u << 16), window, (uint32_t)(uint16_t)x | (uint32_t)(uint16_t)y << 16,
                           (uint32_t)w | (uint32_t)h << 16, 0xffffffffu};  // GetImage, ZPixmap, all planes
    uint8_t reply[32];
    if (!close_query(c, request, sizeof(request), reply, pixels, sizeof(pixels))) return false;
    if ((reply[1] != 24 && reply[1] != 32) || x11_word(reply + 4) < (uint32_t)(w * h)) return false;
    for (int i = 1; i < w * h; i++)
        if ((pixels[i] ^ pixels[0]) & 0xffffff) return false;
    if (colour) *colour = pixels[0];
    return true;
}

// Whether a line of a window (1 pixel high or wide, any length) holds one colour throughout, that colour in *colour:
// strip_uniform a piece at a time.
static bool line_uniform(struct close_connection *c, uint32_t window, int x, int y, int w, int h, uint32_t *colour) {
    bool across = h == 1;
    int length = across ? w : h;
    for (int at = 0; at < length; at += 2048) {
        int n = length - at < 2048 ? length - at : 2048;
        uint32_t pixel;
        if (!strip_uniform(c, window, across ? x + at : x, across ? y : y + at, across ? n : 1, across ? 1 : n, &pixel))
            return false;
        if (at && ((pixel ^ *colour) & 0xffffff)) return false;
        *colour = pixel;
    }
    return true;
}

// What the box saw, for pinguin_native_x11_shown_area_why: appended to while it runs. NULL when not asked.
struct why {
    char *out;
    size_t cap, used;
};

static void why_add(struct why *why, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void why_add(struct why *why, const char *fmt, ...) {
    if (!why || !why->out || why->used + 1 >= why->cap) return;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(why->out + why->used, why->cap - why->used, fmt, args);
    va_end(args);
    if (n > 0) why->used = why->used + (size_t)n < why->cap ? why->used + (size_t)n : why->cap - 1;
}

// A program's window that its window manager made larger than the program allows (WM_NORMAL_HINTS maximum: matchbox
// stretches every application window to the screen, fixed-size launchers included) is shown at the program's size,
// from its top-left corner, when the program left the rest undrawn (one colour just past its size). 1 with *w and *h
// set to that size, 0 when it does not apply, -1 when the window has no size hints.
//
// A program can also give its maximum as the size it was stretched to (Tomb Raider's launcher, a CEF page of 930x640,
// pins its hints to whatever size it is given). Its own size then shows in where it asked to be put (PPosition):
// centred on the screen, at (x, y) in a window of w by h, it is w - 2x by h - 2y. It is shown at that size when the
// whole column and the whole row just past it hold one colour, the same (its page's background, past the page).
static int drawn_at_own_size(struct close_connection *c, uint32_t window, int *w, int *h, struct why *why) {
    uint32_t hints[18];
    unsigned n = close_property(c, window, 40, 41, 32, hints, sizeof(hints));  // WM_NORMAL_HINTS, WM_SIZE_HINTS
    if (!n) {
        why_add(why, " no hints");
        return -1;
    }
    if (n >= 7 && (hints[0] & 16)) why_add(why, " min %ux%u", hints[5], hints[6]);  // PMinSize
    int max_w = 0, max_h = 0;
    if (n < 9 || !(hints[0] & 32)) {
        why_add(why, " no max");
    } else {
        max_w = (int)hints[7], max_h = (int)hints[8];
        why_add(why, " max %dx%d", max_w, max_h);
    }
    if (max_w > 0 && max_h > 0 && (max_w < *w || max_h < *h)) {
        int own_w = max_w < *w ? max_w : *w, own_h = max_h < *h ? max_h : *h;
        if ((own_w < *w && !strip_uniform(c, window, own_w, 0, 1, own_h, NULL)) ||
            (own_h < *h && !strip_uniform(c, window, 0, own_h, own_w, 1, NULL))) {
            why_add(why, ", drawn past it");
            return 0;
        }
        *w = own_w, *h = own_h;
        return 1;
    }
    if (n < 3 || !(hints[0] & 4)) return 0;  // PPosition
    int x = (int)hints[1], y = (int)hints[2], own_w = *w - 2 * x, own_h = *h - 2 * y;
    why_add(why, ", placed at %d,%d", x, y);
    if (x <= 0 || y <= 0 || own_w < *w / 4 || own_h < *h / 4) return 0;
    uint32_t column, row;
    if (!line_uniform(c, window, own_w, 0, 1, *h, &column) || !line_uniform(c, window, 0, own_h, *w, 1, &row) ||
        ((column ^ row) & 0xffffff)) {
        why_add(why, ", drawn past %dx%d", own_w, own_h);
        return 0;
    }
    why_add(why, ": centred %dx%d", own_w, own_h);
    *w = own_w, *h = own_h;
    return 1;
}

static int16_t geometry_i16(const uint8_t *bytes) { return (int16_t)(bytes[0] | bytes[1] << 8); }
static int geometry_u16(const uint8_t *bytes) { return bytes[0] | bytes[1] << 8; }

// The part of a top-level window its program shows, from its GetGeometry reply: the window itself, or the program's
// own size within it (drawn_at_own_size), for the window or for the program's window a window manager's frame holds.
static void shown_part(struct close_connection *c, uint32_t window, const uint8_t *geometry, int *x, int *y, int *w,
                       int *h, struct why *why) {
    int border = geometry_u16(geometry + 20);
    *x = geometry_i16(geometry + 12), *y = geometry_i16(geometry + 14);
    *w = geometry_u16(geometry + 16) + 2 * border, *h = geometry_u16(geometry + 18) + 2 * border;
    int own_w = geometry_u16(geometry + 16), own_h = geometry_u16(geometry + 18);
    why_add(why, "%s0x%x %dx%d%+d%+d", why && why->used ? "; " : "", window, *w, *h, *x, *y);
    int found = drawn_at_own_size(c, window, &own_w, &own_h, why);
    if (found > 0) {
        *x += border, *y += border, *w = own_w, *h = own_h;
        return;
    }
    if (found == 0) return;
    // A frame: the program's window is a child that carries the hints.
    uint32_t tree[2] = {15 | (2u << 16), window};  // QueryTree
    uint8_t reply[32];
    uint32_t children[64];
    if (!close_query(c, tree, sizeof(tree), reply, children, sizeof(children))) return;
    unsigned count = (unsigned)geometry_u16(reply + 16);
    for (unsigned i = 0; i < count && i < 64; i++) {
        uint32_t request[2] = {14 | (2u << 16), children[i]};  // GetGeometry
        if (!close_query(c, request, sizeof(request), reply, NULL, 0)) continue;
        int child_border = geometry_u16(reply + 20);
        int child_x = geometry_i16(reply + 12), child_y = geometry_i16(reply + 14);
        own_w = geometry_u16(reply + 16), own_h = geometry_u16(reply + 18);
        why_add(why, ", holds 0x%x %dx%d%+d%+d", children[i], own_w, own_h, child_x, child_y);
        found = drawn_at_own_size(c, children[i], &own_w, &own_h, why);
        if (found < 0) continue;
        if (found > 0) {
            *x += border + child_x + child_border, *y += border + child_y + child_border;
            *w = own_w, *h = own_h;
        }
        return;
    }
}

int pinguin_native_x11_shown_area(int fd, int *x, int *y, int *width, int *height) {
    return pinguin_native_x11_shown_area_why(fd, x, y, width, height, NULL, 0);
}

int pinguin_native_x11_shown_area_why(int fd, int *x, int *y, int *width, int *height, char *out, size_t cap) {
    if (fd < 0 || !x || !y || !width || !height) return -1;
    struct why why_buffer = {out, cap, 0}, *why = out && cap ? &why_buffer : NULL;
    if (why) out[0] = 0;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    struct close_connection c = {.fd = fd, .deadline_ms = monotonic_ms() + 1000};
    unsigned screen_w = 0, screen_h = 0;
    uint32_t root = close_setup_screen(&c, &screen_w, &screen_h);
    if (!root || !screen_w || !screen_h) return -1;
    uint32_t tree[2] = {15 | (2u << 16), root};  // QueryTree
    uint8_t reply[32];
    uint32_t children[1024];
    if (!close_query(&c, tree, sizeof(tree), reply, children, sizeof(children))) return -1;
    unsigned count = (unsigned)reply[16] | (unsigned)reply[17] << 8;
    if (count > sizeof(children) / 4) return -1;
    int left = (int)screen_w, top = (int)screen_h, right = 0, bottom = 0;
    for (unsigned i = 0; i < count; i++) {
        uint32_t attributes[2] = {3 | (2u << 16), children[i]};  // GetWindowAttributes
        uint8_t rest[16];
        reply[0] = 0xff;  // an error read in full leaves 0 here; a broken connection leaves this
        // A window that went away between the two requests answers with an error: it is skipped.
        if (!close_query(&c, attributes, sizeof(attributes), reply, rest, sizeof(rest))) {
            if (reply[0] == 0) continue;
            return -1;
        }
        if (reply[26] != 2 || reply[12] != 1) continue;  // viewable, and drawn in (not InputOnly)
        uint32_t geometry[2] = {14 | (2u << 16), children[i]};  // GetGeometry
        reply[0] = 0xff;
        if (!close_query(&c, geometry, sizeof(geometry), reply, NULL, 0)) {
            if (reply[0] == 0) continue;
            return -1;
        }
        int wx, wy, ww, wh;
        shown_part(&c, children[i], reply, &wx, &wy, &ww, &wh, why);
        why_add(why, ": %dx%d%+d%+d", ww, wh, wx, wy);
        // On the screen only; a window manager's 1x1 helpers and the like do not count.
        int l = wx > 0 ? wx : 0, t = wy > 0 ? wy : 0;
        int r = wx + ww < (int)screen_w ? wx + ww : (int)screen_w, b = wy + wh < (int)screen_h ? wy + wh : (int)screen_h;
        if (r - l < 16 || b - t < 16) continue;
        if (l < left) left = l;
        if (t < top) top = t;
        if (r > right) right = r;
        if (b > bottom) bottom = b;
    }
    if (right <= left || bottom <= top) return 0;  // nothing shown
    if (left == 0 && top == 0 && right == (int)screen_w && bottom == (int)screen_h) return 0;
    *x = left, *y = top, *width = right - left, *height = bottom - top;
    return 1;
}

int pinguin_native_x11_close_window(int fd, const char *title) {
    if (fd < 0 || !title || !*title) return -1;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    struct close_connection c = {.fd = fd, .deadline_ms = monotonic_ms() + 1000};
    uint32_t root = close_setup(&c);
    if (!root) return -1;
    uint32_t client_list = close_atom(&c, "_NET_CLIENT_LIST");
    uint32_t wm_protocols = close_atom(&c, "WM_PROTOCOLS"), wm_delete = close_atom(&c, "WM_DELETE_WINDOW");
    if (!client_list || !wm_protocols || !wm_delete) return -1;
    uint32_t net_wm_name = close_atom(&c, "_NET_WM_NAME"), utf8_string = close_atom(&c, "UTF8_STRING");
    uint32_t windows[64], target = 0;
    unsigned n = close_property(&c, root, client_list, X_WINDOW, 32, windows, sizeof(windows));
    size_t title_len = strlen(title);
    for (unsigned i = 0; i < n; i++) {
        uint32_t window = windows[i];
        uint8_t name[256];
        unsigned length = window_title(&c, window, net_wm_name, utf8_string, name, sizeof(name));
        if (length < title_len || memcmp(name, title, title_len)) continue;
        // Matchbox appends " <2>" to the second of two windows with the same title.
        if (length > title_len + 2 && name[title_len] == ' ' && name[title_len + 1] == '<') return -1;
        if (length != title_len) continue;
        if (target) return -1;
        target = window;
    }
    if (!target) return -1;
    uint32_t attributes[2] = {3 | (2u << 16), target};  // GetWindowAttributes
    uint8_t reply[32], extra[12];
    if (!close_query(&c, attributes, sizeof(attributes), reply, extra, sizeof(extra)) || reply[26] != 2) return -1;

    uint32_t protocols[64];
    n = close_property(&c, target, wm_protocols, X_ATOM, 32, protocols, sizeof(protocols));
    unsigned i = 0;
    while (i < n && protocols[i] != wm_delete) i++;
    if (i == n) return -1;

    // SendEvent without propagation or an event mask delivers WM_DELETE_WINDOW only to the client that owns target.
    uint32_t event[11] = {25 | (11u << 16), target, 0, 33 | (32u << 8), target, wm_protocols, wm_delete};
    if (!close_transfer(&c, event, sizeof(event), true)) return -1;
    uint8_t sync[4] = {43, 0, 1, 0};  // GetInputFocus confirms the server processed SendEvent.
    return close_query(&c, sync, sizeof(sync), reply, NULL, 0) ? 0 : -1;
}

// Reads one reply (32 bytes and what it says follows); *extra gets the rest, which the caller frees. -1 on an error
// or a closed connection. Only while setting up, before the reader thread runs.
static int read_reply(int fd, uint8_t head[32], uint8_t **extra) {
    *extra = NULL;
    for (;;) {
        if (read_all(fd, head, 32)) return -1;
        if (head[0] == 0) return -1;  // an X error
        if (head[0] != 1) continue;   // an event: none were asked for, but skip it
        uint32_t words;
        memcpy(&words, head + 4, 4);
        if (words) {
            if (words > (1u << 20)) return -1;
            *extra = malloc((size_t)words * 4);
            if (!*extra || read_all(fd, *extra, (size_t)words * 4)) { free(*extra); *extra = NULL; return -1; }
        }
        return 0;
    }
}

static void *reader(void *arg) {
    unsigned mine = (unsigned)(uintptr_t)arg;
    pthread_mutex_lock(&lock);
    int fd = conn;
    pthread_mutex_unlock(&lock);
    uint8_t head[32], skip[4096];
    for (;;) {
        if (read_all(fd, head, 32)) break;
        uint16_t seq;
        memcpy(&seq, head + 2, 2);
        if (head[0] > 1) {  // an event: only XFIXES' CursorNotify was asked for
            if (xfixes_event && (head[0] & 0x7f) == (uint8_t)(xfixes_event + 1)) atomic_fetch_add(&shape_changes, 1);
            continue;
        }
        pthread_mutex_lock(&lock);
        bool wanted = waiting_for == seq;
        pthread_mutex_unlock(&lock);
        uint8_t *extra = NULL;
        size_t extra_len = 0;
        if (head[0] == 1) {  // a reply: what follows its 32 bytes is kept for the asker, skipped otherwise
            uint32_t words;
            memcpy(&words, head + 4, 4);
            size_t left = (size_t)words * 4;
            if (wanted && left && left <= (1u << 20) && (extra = malloc(left))) {
                if (read_all(fd, extra, left)) { free(extra); break; }
                extra_len = left;
                left = 0;
            }
            bool lost = false;
            while (left && !lost) {
                size_t n = left < sizeof(skip) ? left : sizeof(skip);
                lost = read_all(fd, skip, n) != 0;
                left -= n;
            }
            if (lost) break;
        }
        pthread_mutex_lock(&lock);
        if (waiting_for == seq) {
            memcpy(answer, head, 32);
            free(answer_extra);
            answer_extra = extra;
            answer_extra_len = extra_len;
            extra = NULL;
            have_answer = true;
            pthread_cond_broadcast(&answered);
        }
        pthread_mutex_unlock(&lock);
        free(extra);
    }
    pthread_mutex_lock(&lock);
    if (generation == mine && conn == fd) {  // the X server went away: the session ended
        close(conn);
        conn = -1;
    }
    pthread_cond_broadcast(&answered);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void close_locked(void) {
    if (conn >= 0) {
        shutdown(conn, SHUT_RDWR);  // the reader thread sees the end and leaves
        close(conn);
    }
    conn = -1;
    free(keymap);
    keymap = NULL;
    keymap_count = 0;
    pthread_cond_broadcast(&answered);
}

void pinguin_native_x11_input_close(void) {
    pthread_mutex_lock(&lock);
    generation++;
    close_locked();
    pthread_mutex_unlock(&lock);
}

int pinguin_native_x11_input_open(const char *socket_path) {
    int fd = pinguin_native_connect_unix(socket_path);
    if (fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    // Connection setup: little-endian, protocol 11.0, no authorization (the session's server asks for none).
    static const uint8_t setup[12] = {'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t head[8];
    if (write_all(fd, setup, sizeof(setup)) || read_all(fd, head, 8) || head[0] != 1) { close(fd); return -1; }
    uint16_t words;
    memcpy(&words, head + 6, 2);
    uint8_t *info = malloc((size_t)words * 4 + 1);
    if (!info || read_all(fd, info, (size_t)words * 4) || words * 4 < 32) { free(info); close(fd); return -1; }
    uint8_t first = info[26], last = info[27];
    // The first screen's root window: after the vendor string (padded to 4) and the pixmap formats (8 bytes each).
    uint16_t vendor;
    memcpy(&vendor, info + 16, 2);
    size_t at = 32 + (((size_t)vendor + 3) & ~(size_t)3) + (size_t)info[21] * 8;
    uint32_t root = 0;
    if (at + 4 <= (size_t)words * 4) memcpy(&root, info + at, 4);
    free(info);

    // QueryExtension "XTEST" (request 1).
    uint8_t query[16] = {98, 0, 4, 0, 5, 0, 0, 0, 'X', 'T', 'E', 'S', 'T', 0, 0, 0};
    uint8_t reply[32], *extra = NULL;
    if (write_all(fd, query, sizeof(query)) || read_reply(fd, reply, &extra) || !reply[8]) {
        free(extra);
        close(fd);
        return -1;
    }
    free(extra);
    uint8_t opcode = reply[9];

    // GetKeyboardMapping for every keycode (request 2): keysyms are looked up in it.
    uint8_t mapping[8] = {101, 0, 2, 0, first, (uint8_t)(last - first + 1), 0, 0};
    if (write_all(fd, mapping, sizeof(mapping)) || read_reply(fd, reply, &extra) || !reply[1] || !extra) {
        free(extra);
        close(fd);
        return -1;
    }
    uint32_t count;
    memcpy(&count, reply + 4, 4);
    uint32_t *map = (uint32_t *)extra;
    uint8_t per_keycode = reply[1];
    uint16_t sent = 2;

    // XFIXES (requests 3 and 4: QueryExtension, then QueryVersion 5.0, which it needs before anything else).
    uint8_t fixes = 0, fixes_event = 0;
    uint8_t query_fixes[16] = {98, 0, 4, 0, 6, 0, 0, 0, 'X', 'F', 'I', 'X', 'E', 'S', 0, 0};
    extra = NULL;
    sent++;
    if (!write_all(fd, query_fixes, sizeof(query_fixes)) && !read_reply(fd, reply, &extra) && reply[8]) {
        uint8_t version[12] = {reply[9], 0, 3, 0, 5, 0, 0, 0, 0, 0, 0, 0};
        fixes_event = reply[10];
        free(extra);
        extra = NULL;
        sent++;
        if (!write_all(fd, version, sizeof(version)) && !read_reply(fd, reply, &extra)) fixes = version[0];
    }
    free(extra);
    // SelectCursorInput on the root with DisplayCursorNotifyMask: the server says when the shape shown changes, so
    // the shape is fetched only then (request 5, no reply).
    if (fixes) {
        uint8_t select[12] = {fixes, 3, 3, 0, 0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(select + 4, &root, 4);
        sent++;
        if (write_all(fd, select, sizeof(select))) fixes = 0;
    }

    // RANDR (QueryExtension "RANDR", then RRQueryVersion 1.5 for live screen resizing).
    uint8_t randr = 0;
    uint8_t query_randr[16] = {98, 0, 4, 0, 5, 0, 0, 0, 'R', 'A', 'N', 'D', 'R', 0, 0, 0};
    extra = NULL;
    sent++;
    if (!write_all(fd, query_randr, sizeof(query_randr)) && !read_reply(fd, reply, &extra) && reply[8]) {
        uint8_t version[12] = {reply[9], 0, 3, 0, 1, 0, 0, 0, 5, 0, 0, 0};
        free(extra);
        extra = NULL;
        sent++;
        if (!write_all(fd, version, sizeof(version)) && !read_reply(fd, reply, &extra)) randr = version[0];
    }
    free(extra);

    pthread_mutex_lock(&lock);
    close_locked();
    generation++;
    conn = fd;
    sequence = sent;
    waiting_for = -1;
    xtest_opcode = opcode;
    xfixes_opcode = fixes;
    xfixes_event = fixes ? fixes_event : 0;
    randr_opcode = randr;
    atomic_fetch_add(&shape_changes, 1);  // a new server: its shape is to be read
    root_window = root;
    min_keycode = first;
    keysyms_per_keycode = per_keycode;
    keymap = map;
    keymap_count = count;
    unsigned mine = generation;
    pthread_mutex_unlock(&lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, reader, (void *)(uintptr_t)mine)) {
        pinguin_native_x11_input_close();
        return -1;
    }
    pthread_detach(thread);
    return 0;
}

// Sends a request, lock held; 0 or -1.
static int send_locked(const void *req, size_t n) {
    if (conn < 0 || write_all(conn, req, n)) return -1;
    sequence++;
    return 0;
}

// FakeInput: type 2 KeyPress, 3 KeyRelease, 4 ButtonPress, 5 ButtonRelease, 6 MotionNotify (detail 1: relative).
static int fake(uint8_t type, uint8_t detail, int16_t x, int16_t y) {
    uint8_t req[36] = {0};
    req[0] = xtest_opcode;
    req[1] = 2;  // X_XTestFakeInput
    req[2] = 9;  // length in 4-byte units
    req[4] = type;
    req[5] = detail;
    memcpy(req + 24, &x, 2);
    memcpy(req + 26, &y, 2);
    pthread_mutex_lock(&lock);
    int r = send_locked(req, sizeof(req));
    pthread_mutex_unlock(&lock);
    return r;
}

int pinguin_native_x11_key(uint32_t keysym, int pressed) {
    pthread_mutex_lock(&lock);
    int keycode = -1;
    for (unsigned i = 0; keymap && i < keymap_count && keycode < 0; i++)
        if (keymap[i] == keysym) keycode = min_keycode + (int)(i / keysyms_per_keycode);
    pthread_mutex_unlock(&lock);
    if (keycode < 0 || keycode > 255) return -1;
    return fake(pressed ? 2 : 3, (uint8_t)keycode, 0, 0);
}

int pinguin_native_x11_button(int button, int pressed) {
    if (button < 1 || button > 255) return -1;
    return fake(pressed ? 4 : 5, (uint8_t)button, 0, 0);
}

int pinguin_native_x11_motion(int dx, int dy) {
    if (!dx && !dy) return 0;
    if (dx < INT16_MIN) dx = INT16_MIN;
    if (dx > INT16_MAX) dx = INT16_MAX;
    if (dy < INT16_MIN) dy = INT16_MIN;
    if (dy > INT16_MAX) dy = INT16_MAX;
    return fake(6, 1, (int16_t)dx, (int16_t)dy);
}

// Sends a request and waits for its reply: 0 with head (and *extra, to free, when asked for), or -1.
static int request_reply_ms(const void *req, size_t n, uint8_t head[32], uint8_t **extra, size_t *extra_len,
                            unsigned timeout_ms) {
    pthread_mutex_lock(&lock);
    while (waiting_for >= 0 && conn >= 0) pthread_cond_wait(&answered, &lock);  // one question at a time
    if (send_locked(req, n)) { pthread_mutex_unlock(&lock); return -1; }
    waiting_for = sequence;
    have_answer = false;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_ms / 1000;
    until.tv_nsec += (long)(timeout_ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    while (!have_answer && conn >= 0)
        if (pthread_cond_timedwait(&answered, &lock, &until)) break;
    int r = have_answer && answer[0] == 1 ? 0 : -1;
    if (!r) memcpy(head, answer, 32);
    if (!r && extra) { *extra = answer_extra; *extra_len = answer_extra_len; answer_extra = NULL; }
    free(answer_extra);
    answer_extra = NULL;
    waiting_for = -1;
    pthread_cond_broadcast(&answered);
    pthread_mutex_unlock(&lock);
    return r;
}

static int request_reply(const void *req, size_t n, uint8_t head[32], uint8_t **extra, size_t *extra_len) {
    return request_reply_ms(req, n, head, extra, extra_len, 300);
}

// A program that captures the pointer (a game's mouse look) grabs it, so a grab of our own is refused with
// AlreadyGrabbed. GrabPointer and UngrabPointer are pipelined in a single socket write under lock so our temporary
// grab never spans a round trip, cannot interleave with XTEST events, cannot collide with a game's XGrabPointer, and
// cannot leak on timeout (UngrabPointer is a no-op when GrabPointer returned AlreadyGrabbed).
int pinguin_native_x11_pointer_captured(void) {
    uint8_t batch[32] = {0};
    batch[0] = 26;   // GrabPointer, owner-events false
    batch[2] = 6;    // length 6 (24 bytes)
    batch[10] = 1;   // pointer mode asynchronous
    batch[11] = 1;   // keyboard mode asynchronous
    // event mask 0, confine-to None, cursor None, time CurrentTime: all zero
    batch[24] = 27;  // UngrabPointer, time CurrentTime
    batch[26] = 2;   // length 2 (8 bytes)

    pthread_mutex_lock(&lock);
    while (waiting_for >= 0 && conn >= 0) pthread_cond_wait(&answered, &lock);
    memcpy(batch + 4, &root_window, 4);
    if (conn < 0 || write_all(conn, batch, sizeof(batch))) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    uint16_t grab_seq = (uint16_t)(sequence + 1);
    sequence = (uint16_t)(sequence + 2);
    waiting_for = grab_seq;
    have_answer = false;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 300000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    while (!have_answer && conn >= 0)
        if (pthread_cond_timedwait(&answered, &lock, &until)) break;
    int r = have_answer && answer[0] == 1 ? 0 : -1;
    uint8_t status = answer[1];
    free(answer_extra);
    answer_extra = NULL;
    waiting_for = -1;
    pthread_cond_broadcast(&answered);
    pthread_mutex_unlock(&lock);
    if (r) return -1;
    return status == 0 ? 0 : status == 1 ? 1 : -1;  // 0: GrabSuccess (free), 1: AlreadyGrabbed (captured)
}

unsigned pinguin_native_x11_cursor_changes(void) { return atomic_load(&shape_changes); }

int pinguin_native_x11_pointer_position(int *x, int *y) {
    uint8_t req[8] = {38, 0, 2, 0};  // QueryPointer on the root
    pthread_mutex_lock(&lock);
    memcpy(req + 4, &root_window, 4);
    pthread_mutex_unlock(&lock);
    uint8_t head[32];
    if (request_reply(req, sizeof(req), head, NULL, NULL)) return -1;
    int16_t rx, ry;
    memcpy(&rx, head + 16, 2);
    memcpy(&ry, head + 18, 2);
    *x = rx;
    *y = ry;
    return 0;
}

int pinguin_native_x11_pointer_buttons(void) {
    uint8_t req[8] = {38, 0, 2, 0};  // QueryPointer on the root
    pthread_mutex_lock(&lock);
    memcpy(req + 4, &root_window, 4);
    pthread_mutex_unlock(&lock);
    uint8_t head[32];
    if (request_reply(req, sizeof(req), head, NULL, NULL)) return -1;
    uint16_t mask;
    memcpy(&mask, head + 24, 2);
    return (int)mask;
}

int pinguin_native_x11_cursor(pinguin_native_cursor *cursor, uint32_t *pixels, size_t max_pixels) {
    pthread_mutex_lock(&lock);
    uint8_t opcode = xfixes_opcode;
    pthread_mutex_unlock(&lock);
    if (!opcode) return -1;
    uint8_t req[4] = {opcode, 4, 1, 0};  // XFixesGetCursorImage
    uint8_t head[32], *extra = NULL;
    size_t extra_len = 0;
    if (request_reply(req, sizeof(req), head, &extra, &extra_len)) return -1;
    memcpy(&cursor->x, head + 8, 2);
    memcpy(&cursor->y, head + 10, 2);
    memcpy(&cursor->width, head + 12, 2);
    memcpy(&cursor->height, head + 14, 2);
    memcpy(&cursor->xhot, head + 16, 2);
    memcpy(&cursor->yhot, head + 18, 2);
    memcpy(&cursor->serial, head + 20, 4);
    size_t n = (size_t)cursor->width * cursor->height;
    if (n > max_pixels || n * 4 > extra_len) n = 0;
    if (n && pixels) memcpy(pixels, extra, n * 4);
    if (!n) cursor->width = cursor->height = 0;
    free(extra);
    return 0;
}

unsigned pinguin_native_x11_resize_generation(void) { return atomic_load_explicit(&resize_gen, memory_order_acquire); }

// Called after each successful pinguin_native_x11_resize with the new size, on the thread that asked for it
// (vk/host_vk.c's follow watch). NULL removes it.
void pinguin_native_x11_set_resize_hook(void (*hook)(int width, int height)) { atomic_store(&resize_hook, hook); }

static uint16_t x11_u16(const uint8_t *b) {
    uint16_t v;
    memcpy(&v, b, 2);
    return v;
}

static void put_u16(uint8_t *b, uint16_t v) { memcpy(b, &v, 2); }
static void put_u32(uint8_t *b, uint32_t v) { memcpy(b, &v, 4); }

int pinguin_native_x11_resize(int width, int height) {
    width &= ~1;
    height &= ~1;
    if (width < 320 || height < 200 || width > 8192 || height > 8192) return -1;
    pthread_mutex_lock(&lock);
    uint8_t op = randr_opcode;
    uint32_t root = root_window;
    pthread_mutex_unlock(&lock);
    if (!op || !root) return -1;

    // 1. RRGetScreenResourcesCurrent (minor 25): CRTC, output, timestamps and existing modes.
    uint8_t res_req[8] = {op, 25, 2, 0};
    put_u32(res_req + 4, root);
    uint8_t head[32], *extra = NULL;
    size_t extra_len = 0;
    if (request_reply(res_req, sizeof(res_req), head, &extra, &extra_len)) return -1;
    uint32_t timestamp = x11_word(head + 8), config_ts = x11_word(head + 12);
    uint16_t ncrtcs = x11_u16(head + 16), noutputs = x11_u16(head + 18), nmodes = x11_u16(head + 20);
    size_t off_outputs = (size_t)ncrtcs * 4;
    size_t off_modes = off_outputs + (size_t)noutputs * 4;
    if (!ncrtcs || !noutputs || off_modes + (size_t)nmodes * 32 > extra_len) {
        free(extra);
        return -1;
    }
    uint32_t crtc = x11_word(extra);
    uint32_t output = x11_word(extra + off_outputs);

    // The new mode keeps the refresh rate of the one shown now: the session selects a mode at the screen's rate
    // (PinguinEngine setScreenRefresh), and Xtigervnc's own modes are all 60 Hz.
    uint8_t crtc_req[12] = {op, 20, 3, 0};  // RRGetCrtcInfo
    put_u32(crtc_req + 4, crtc);
    put_u32(crtc_req + 8, config_ts);
    uint8_t crtc_head[32];
    uint32_t current = 0;
    if (!request_reply(crtc_req, sizeof(crtc_req), crtc_head, NULL, NULL) && crtc_head[1] == 0)
        current = x11_word(crtc_head + 20);
    unsigned hz = 60;
    for (uint16_t i = 0; current && i < nmodes; i++) {
        const uint8_t *m = extra + off_modes + (size_t)i * 32;
        uint32_t clock = x11_word(m + 8), total = (uint32_t)x11_u16(m + 16) * x11_u16(m + 24);
        if (x11_word(m) == current && clock && total) hz = (unsigned)((clock + total / 2) / total);
    }
    if (hz < 24 || hz > 480) hz = 60;

    uint32_t mode_id = 0;
    for (uint16_t i = 0; i < nmodes; i++) {
        const uint8_t *m = extra + off_modes + (size_t)i * 32;
        uint32_t clock = x11_word(m + 8), total = (uint32_t)x11_u16(m + 16) * x11_u16(m + 24);
        if (x11_u16(m + 4) == (uint16_t)width && x11_u16(m + 6) == (uint16_t)height && total &&
            (clock + total / 2) / total == hz) {
            mode_id = x11_word(m);
            break;
        }
    }
    free(extra);

    // 2. Create the mode if Xtigervnc does not already list it.
    if (!mode_id) {
        // Timings as in PinguinEngine setScreenRefresh: blanking that makes dotClock / (hTotal * vTotal) the rate.
        uint32_t htotal = (uint32_t)width + 160, vtotal = (uint32_t)height + (height * 6 / 100 > 10 ? height * 6 / 100 : 10);
        char name[32];
        int nlen = snprintf(name, sizeof(name), "%dx%d_%u", width, height, hz);
        size_t padded = ((size_t)nlen + 3) & ~(size_t)3;
        uint8_t create[72] = {0};
        size_t bytes = 40 + padded;
        create[0] = op;
        create[1] = 16;  // RRCreateMode
        put_u16(create + 2, (uint16_t)(bytes / 4));
        put_u32(create + 4, root);
        // xRRModeInfo at offset 8
        put_u16(create + 12, (uint16_t)width);
        put_u16(create + 14, (uint16_t)height);
        put_u32(create + 16, htotal * vtotal * hz);        // dotClock
        put_u16(create + 20, (uint16_t)(width + 48));      // hSyncStart
        put_u16(create + 22, (uint16_t)(width + 80));      // hSyncEnd
        put_u16(create + 24, (uint16_t)htotal);            // hTotal
        put_u16(create + 28, (uint16_t)(height + 3));      // vSyncStart
        put_u16(create + 30, (uint16_t)(height + 8));      // vSyncEnd
        put_u16(create + 32, (uint16_t)vtotal);            // vTotal
        put_u16(create + 34, (uint16_t)nlen);    // nameLength
        memcpy(create + 40, name, (size_t)nlen);
        if (request_reply(create, bytes, head, NULL, NULL)) return -1;
        mode_id = x11_word(head + 8);
        if (!mode_id) return -1;
    }

    // 3. Attach the mode to the primary output (idempotent).
    uint8_t add_mode[12] = {op, 18, 3, 0};  // RRAddOutputMode
    put_u32(add_mode + 4, output);
    put_u32(add_mode + 8, mode_id);
    pthread_mutex_lock(&lock);
    int sent_add = send_locked(add_mode, sizeof(add_mode));
    pthread_mutex_unlock(&lock);
    if (sent_add) return -1;

    // 4. Disable CRTC so RRSetScreenSize can shrink below the old mode.
    uint8_t disable[28] = {0};
    disable[0] = op;
    disable[1] = 21;  // RRSetCrtcConfig
    put_u16(disable + 2, 7);
    put_u32(disable + 4, crtc);
    put_u32(disable + 8, timestamp);
    put_u32(disable + 12, config_ts);
    put_u16(disable + 24, 1);  // RR_Rotate_0
    // Xtigervnc may rebuild the framebuffer before replying to RRSetCrtcConfig. On the first resize its
    // reply alone took 297 ms under translation. Keep input queries on their shorter deadline.
    if (request_reply_ms(disable, sizeof(disable), head, NULL, NULL, 1000) || head[1] != 0) return -1;
    timestamp = x11_word(head + 8);

    // 5. Resize the X screen itself (96 DPI nominal).
    uint32_t mm_w = (uint32_t)(width * 254 / 960), mm_h = (uint32_t)(height * 254 / 960);
    if (!mm_w) mm_w = 1;
    if (!mm_h) mm_h = 1;
    uint8_t set_size[20] = {op, 7, 5, 0};  // RRSetScreenSize
    put_u32(set_size + 4, root);
    put_u16(set_size + 8, (uint16_t)width);
    put_u16(set_size + 10, (uint16_t)height);
    put_u32(set_size + 12, mm_w);
    put_u32(set_size + 16, mm_h);
    pthread_mutex_lock(&lock);
    int sent_size = send_locked(set_size, sizeof(set_size));
    pthread_mutex_unlock(&lock);
    if (sent_size) return -1;

    // 6. Re-enable CRTC at the new mode.
    uint8_t enable[32] = {0};
    enable[0] = op;
    enable[1] = 21;  // RRSetCrtcConfig
    put_u16(enable + 2, 8);
    put_u32(enable + 4, crtc);
    put_u32(enable + 8, timestamp);
    put_u32(enable + 12, config_ts);
    put_u32(enable + 20, mode_id);
    put_u16(enable + 24, 1);  // RR_Rotate_0
    put_u32(enable + 28, output);
    if (request_reply_ms(enable, sizeof(enable), head, NULL, NULL, 1000) || head[1] != 0) return -1;
    atomic_fetch_add_explicit(&resize_gen, 1, memory_order_release);
    if (pinguin_x11_screen_size_is) pinguin_x11_screen_size_is(width, height);
    void (*hook)(int, int) = atomic_load(&resize_hook);
    if (hook) hook(width, height);
    return 0;
}
