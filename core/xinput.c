// Keyboard and mouse input into the guest's X session (include/mdnative.h), through the X server's XTEST extension:
// the same requests xdotool makes. The screen itself arrives over RFB, whose pointer events only carry a position on
// the screen; a game that captures the pointer (it warps it back to the middle of its window each frame and reads how
// far it moved) needs motion relative to wherever the pointer is now, which only the X server knows. XTEST moves it by
// an amount, as a mouse does.
//
// The X protocol is spoken directly (no Xlib on the host): the connection setup, QueryExtension, GetKeyboardMapping
// and XTEST's FakeInput. A thread reads and drops what the server sends afterwards (replies, errors).
#include "mdnative.h"
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int conn = -1;
static unsigned generation;  // bumped by each open: an old reader thread leaves a newer connection alone
static uint8_t xtest_opcode;
static uint8_t min_keycode, keysyms_per_keycode;
static uint32_t *keymap;  // (max - min + 1) * keysyms_per_keycode keysyms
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
// or a closed connection.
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

static void *drain(void *arg) {
    unsigned mine = (unsigned)(uintptr_t)arg;
    pthread_mutex_lock(&lock);
    int fd = conn;
    pthread_mutex_unlock(&lock);
    uint8_t buf[4096];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
    }
    pthread_mutex_lock(&lock);
    if (generation == mine && conn == fd) {  // the X server went away: the session ended
        close(conn);
        conn = -1;
    }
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
    free(info);

    // QueryExtension "XTEST".
    uint8_t query[16] = {98, 0, 4, 0, 5, 0, 0, 0, 'X', 'T', 'E', 'S', 'T', 0, 0, 0};
    uint8_t reply[32], *extra = NULL;
    if (write_all(fd, query, sizeof(query)) || read_reply(fd, reply, &extra) || !reply[8]) {
        free(extra);
        close(fd);
        return -1;
    }
    free(extra);
    uint8_t opcode = reply[9];

    // GetKeyboardMapping for every keycode: keysyms are looked up in it.
    uint8_t mapping[8] = {101, 0, 2, 0, first, (uint8_t)(last - first + 1), 0, 0};
    if (write_all(fd, mapping, sizeof(mapping)) || read_reply(fd, reply, &extra) || !reply[1] || !extra) {
        free(extra);
        close(fd);
        return -1;
    }
    uint32_t count;
    memcpy(&count, reply + 4, 4);

    pthread_mutex_lock(&lock);
    close_locked();
    generation++;
    conn = fd;
    xtest_opcode = opcode;
    min_keycode = first;
    keysyms_per_keycode = reply[1];
    keymap = (uint32_t *)extra;
    keymap_count = count;
    unsigned mine = generation;
    pthread_mutex_unlock(&lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, drain, (void *)(uintptr_t)mine)) {
        md_native_x11_input_close();
        return -1;
    }
    pthread_detach(thread);
    return 0;
}

// FakeInput: type 2 KeyPress, 3 KeyRelease, 4 ButtonPress, 5 ButtonRelease, 6 MotionNotify (detail 1: relative).
static int fake(uint8_t type, uint8_t detail, int16_t x, int16_t y) {
    pthread_mutex_lock(&lock);
    int r = -1;
    if (conn >= 0) {
        uint8_t req[36] = {0};
        req[0] = xtest_opcode;
        req[1] = 2;  // X_XTestFakeInput
        req[2] = 9;  // length in 4-byte units
        req[4] = type;
        req[5] = detail;
        memcpy(req + 24, &x, 2);
        memcpy(req + 26, &y, 2);
        r = write_all(conn, req, sizeof(req));
    }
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
