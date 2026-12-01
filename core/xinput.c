// Keyboard and mouse input into the guest's X session (include/mdnative.h), through the X server's XTEST extension:
// the same requests xdotool makes. The screen itself arrives over RFB, whose pointer events only carry a position on
// the screen; a game that captures the pointer (it warps it back to the middle of its window each frame and reads how
// far it moved) needs motion relative to wherever the pointer is now, which only the X server knows. XTEST moves it by
// an amount, as a mouse does.
//
// The X protocol is spoken directly (no Xlib on the host): the connection setup, QueryExtension, GetKeyboardMapping,
// XTEST's FakeInput, GrabPointer to learn whether a program holds the pointer, and XFIXES' GetCursorImage for the
// pointer's shape and place (the screen comes without it: the front end draws it). A thread reads what the server
// sends afterwards and hands over the one reply waited for.
#include "mdnative.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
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
static _Atomic unsigned shape_changes;  // counted by the reader as the server reports them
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

void md_native_x11_input_close(void) {
    pthread_mutex_lock(&lock);
    generation++;
    close_locked();
    pthread_mutex_unlock(&lock);
}

int md_native_x11_input_open(const char *socket_path) {
    int fd = md_native_connect_unix(socket_path);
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

    pthread_mutex_lock(&lock);
    close_locked();
    generation++;
    conn = fd;
    sequence = sent;
    waiting_for = -1;
    xtest_opcode = opcode;
    xfixes_opcode = fixes;
    xfixes_event = fixes ? fixes_event : 0;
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
        md_native_x11_input_close();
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

int md_native_x11_key(uint32_t keysym, int pressed) {
    pthread_mutex_lock(&lock);
    int keycode = -1;
    for (unsigned i = 0; keymap && i < keymap_count && keycode < 0; i++)
        if (keymap[i] == keysym) keycode = min_keycode + (int)(i / keysyms_per_keycode);
    pthread_mutex_unlock(&lock);
    if (keycode < 0 || keycode > 255) return -1;
    return fake(pressed ? 2 : 3, (uint8_t)keycode, 0, 0);
}

int md_native_x11_button(int button, int pressed) {
    if (button < 1 || button > 255) return -1;
    return fake(pressed ? 4 : 5, (uint8_t)button, 0, 0);
}

int md_native_x11_motion(int dx, int dy) {
    if (!dx && !dy) return 0;
    if (dx < INT16_MIN) dx = INT16_MIN;
    if (dx > INT16_MAX) dx = INT16_MAX;
    if (dy < INT16_MIN) dy = INT16_MIN;
    if (dy > INT16_MAX) dy = INT16_MAX;
    return fake(6, 1, (int16_t)dx, (int16_t)dy);
}

// Sends a request and waits (up to 300 ms) for its reply: 0 with head (and *extra, to free, when asked for), or -1.
static int request_reply(const void *req, size_t n, uint8_t head[32], uint8_t **extra, size_t *extra_len) {
    pthread_mutex_lock(&lock);
    while (waiting_for >= 0 && conn >= 0) pthread_cond_wait(&answered, &lock);  // one question at a time
    if (send_locked(req, n)) { pthread_mutex_unlock(&lock); return -1; }
    waiting_for = sequence;
    have_answer = false;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 300000000;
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

// A program that captures the pointer (a game's mouse look) grabs it, so a grab of our own is refused with
// AlreadyGrabbed. Ours, when it is given, is let go at once.
int md_native_x11_pointer_captured(void) {
    uint8_t grab[24] = {26, 0, 6, 0};  // GrabPointer, owner-events false, length 6
    uint8_t ungrab[8] = {27, 0, 2, 0};  // UngrabPointer, time CurrentTime
    pthread_mutex_lock(&lock);
    memcpy(grab + 4, &root_window, 4);
    pthread_mutex_unlock(&lock);
    grab[10] = 1;  // pointer mode asynchronous
    grab[11] = 1;  // keyboard mode asynchronous
    // event mask 0, confine-to None, cursor None, time CurrentTime: all zero
    uint8_t head[32];
    if (request_reply(grab, sizeof(grab), head, NULL, NULL)) return -1;
    if (head[1] == 0) {
        pthread_mutex_lock(&lock);
        send_locked(ungrab, sizeof(ungrab));
        pthread_mutex_unlock(&lock);
        return 0;
    }
    return head[1] == 1 ? 1 : -1;  // 1: AlreadyGrabbed
}

unsigned md_native_x11_cursor_changes(void) { return atomic_load(&shape_changes); }

int md_native_x11_pointer_position(int *x, int *y) {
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

int md_native_x11_cursor(md_native_cursor *cursor, uint32_t *pixels, size_t max_pixels) {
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
