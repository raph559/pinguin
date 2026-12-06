#include "RFB.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) << 16 | u16(p + 2); }
static void put16(uint8_t *p, uint16_t n) { p[0] = n >> 8; p[1] = n; }

static double monotonic_seconds(void) {
    struct timespec time = {0};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec + time.tv_nsec / 1e9;
}

static double frame_request_time(const PinguinRFB *client) {
    return client->measure_frame_wait && atomic_load_explicit(client->measure_frame_wait, memory_order_relaxed) ?
        monotonic_seconds() : 0;
}

PinguinRFB *pinguin_rfb_new(int fd) {
    PinguinRFB *client = calloc(1, sizeof(*client));
    if (client && pthread_mutex_init(&client->writer, NULL)) {
        free(client);
        return NULL;
    }
    if (client) client->fd = fd;
    return client;
}

void pinguin_rfb_free(PinguinRFB *client) {
    pthread_mutex_destroy(&client->writer);
    free(client);
}

static int receive(int fd, void *buffer, size_t count) {
    uint8_t *p = buffer;
    while (count) {
        ssize_t n = read(fd, p, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        count -= (size_t)n;
    }
    return 0;
}

static int discard(int fd, uint32_t count) {
    uint8_t chunk[1024];
    if (count > 1024 * 1024) return -1;
    while (count) {
        size_t part = count < sizeof(chunk) ? count : sizeof(chunk);
        if (receive(fd, chunk, part)) return -1;
        count -= (uint32_t)part;
    }
    return 0;
}

static int transmit(PinguinRFB *client, const void *buffer, size_t count) {
    const uint8_t *p = buffer;
    pthread_mutex_lock(&client->writer);
    while (count) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(client->fd, p, count, MSG_NOSIGNAL);
#else
        ssize_t n = write(client->fd, p, count);
#endif
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n;
        count -= (size_t)n;
    }
    pthread_mutex_unlock(&client->writer);
    return count ? -1 : 0;
}

int pinguin_rfb_pointer(PinguinRFB *client, uint16_t x, uint16_t y, uint8_t buttons) {
    uint8_t message[] = {5, buttons, 0, 0, 0, 0};
    put16(message + 2, x);
    put16(message + 4, y);
    return transmit(client, message, sizeof(message));
}

int pinguin_rfb_key(PinguinRFB *client, uint32_t key, int pressed) {
    const uint8_t message[] = {4, !!pressed, 0, 0, key >> 24, key >> 16, key >> 8, key};
    return transmit(client, message, sizeof(message));
}

enum {
    RFB_MAX_DIM = 4096,
    RFB_MAX_PIXELS = 8388608,
    RFB_ENCODING_RAW = 0,
    RFB_ENCODING_DESKTOP_SIZE = 0xffffff21u,  // -223 (RFC 6143 section 7.8.2)
};

static int handshake(PinguinRFB *client, unsigned *width, unsigned *height) {
    static const char version[] = "RFB 003.008\n";
    uint8_t data[256];
    int fd = client->fd;
    if (receive(fd, data, 12) || memcmp(data, version, 12) ||
        transmit(client, version, 12) || receive(fd, data, 1)) return -1;
    unsigned count = data[0];
    if (!count || receive(fd, data, count) || !memchr(data, 1, count)) return -1;
    uint8_t one = 1;
    if (transmit(client, &one, 1) || receive(fd, data, 4) || u32(data) ||
        transmit(client, &one, 1) || receive(fd, data, 24)) return -1;
    *width = u16(data);
    *height = u16(data + 2);
    if (!*width || !*height || *width > RFB_MAX_DIM || *height > RFB_MAX_DIM ||
        (size_t)*width * *height > RFB_MAX_PIXELS || discard(fd, u32(data + 20))) return -1;
    const uint8_t format[] = {0,0,0,0, 16,16,0,1, 0,31,0,63,0,31, 11,5,0,0,0,0};
    // Advertise DesktopSize (-223) alongside Raw so Xtigervnc keeps the connection open on live X11/RANDR resizes.
    const uint8_t encodings[] = {2,0,0,2, 0,0,0,0, 0xff,0xff,0xff,0x21};
    return transmit(client, format, sizeof(format)) || transmit(client, encodings, sizeof(encodings));
}

static void expand_rgb565(uint8_t *restrict bgra, const uint8_t *restrict packed, size_t count) {
    for (size_t i = 0; i < count; i++) {
        unsigned value = packed[i * 2] | (unsigned)packed[i * 2 + 1] << 8;
        unsigned red = value >> 11;
        unsigned green = (value >> 5) & 63;
        unsigned blue = value & 31;
        bgra[i * 4] = (blue << 3) | (blue >> 2);
        bgra[i * 4 + 1] = (green << 2) | (green >> 4);
        bgra[i * 4 + 2] = (red << 3) | (red >> 2);
        bgra[i * 4 + 3] = 0;
    }
}

static int rectangles(PinguinRFB *client, uint8_t **pixels_out, uint8_t **packed_out,
                      unsigned *width_out, unsigned *height_out, int *resized_out) {
    int fd = client->fd;
    uint8_t header[12];
    if (receive(fd, header, 3)) return -1;
    unsigned count = u16(header + 1);
    uint8_t *pixels = *pixels_out, *packed = *packed_out;
    unsigned width = *width_out, height = *height_out;
    int resized = 0;
    client->frame_pixel_bytes = 0;
    for (unsigned i = 0; i < count; i++) {
        if (receive(fd, header, sizeof(header))) return -1;
        unsigned x = u16(header), y = u16(header + 2), w = u16(header + 4), h = u16(header + 6);
        uint32_t encoding = u32(header + 8);
        if (encoding == RFB_ENCODING_DESKTOP_SIZE) {
            if (!w || !h || w > RFB_MAX_DIM || h > RFB_MAX_DIM || (size_t)w * h > RFB_MAX_PIXELS) return -1;
            uint8_t *new_pixels = calloc((size_t)w * h, 4);
            uint8_t *new_packed = malloc((size_t)w * h * 2);
            if (!new_pixels || !new_packed) {
                free(new_pixels);
                free(new_packed);
                return -1;
            }
            free(pixels);
            free(packed);
            *pixels_out = pixels = new_pixels;
            *packed_out = packed = new_packed;
            *width_out = width = w;
            *height_out = height = h;
            resized = 1;
            continue;
        }
        if (encoding != RFB_ENCODING_RAW || x + w > width || y + h > height) return -1;
        size_t area = (size_t)w * h;
        size_t length = area * 2;
        if (receive(fd, packed, length)) return -1;
        client->frame_pixel_bytes += length;
        if (w == width) {
            expand_rgb565(pixels + (size_t)y * width * 4, packed, area);
            continue;
        }
        for (unsigned row = 0; row < h; row++)
            expand_rgb565(pixels + ((size_t)(y + row) * width + x) * 4, packed + (size_t)row * w * 2, w);
    }
    *resized_out = resized;
    return 0;
}

int pinguin_rfb_run(PinguinRFB *client, PinguinFrame frame, void *context, char *error, size_t error_size) {
    unsigned width = 0, height = 0;
    if (handshake(client, &width, &height)) {
        snprintf(error, error_size, "The Linux display did not complete the RFB handshake.");
        return -1;
    }
    uint8_t *pixels = calloc((size_t)width * height, 4);
    uint8_t *packed = malloc((size_t)width * height * 2);
    if (!pixels || !packed) {
        free(pixels);
        free(packed);
        snprintf(error, error_size, "Insufficient memory for the Linux display.");
        return -1;
    }
    uint8_t request[] = {3,0,0,0,0,0,0,0,0,0};
    put16(request + 6, (uint16_t)width);
    put16(request + 8, (uint16_t)height);
    int fd = client->fd;
    if (!transmit(client, request, sizeof(request))) {
        double request_written = frame_request_time(client);
        uint8_t type;
        while (!receive(fd, &type, 1)) {
            if (type == 0) {
                double read_started = monotonic_seconds();
                int resized = 0;
                if (rectangles(client, &pixels, &packed, &width, &height, &resized)) break;
                client->frame_read_seconds = monotonic_seconds() - read_started;
                client->frame_wait_seconds = request_written ? read_started - request_written : -1;
                if (resized) {
                    put16(request + 6, (uint16_t)width);
                    put16(request + 8, (uint16_t)height);
                }
                if (!resized || client->frame_pixel_bytes)
                    frame(context, width, height, pixels);
                request[1] = resized ? 0 : 1;
                if (transmit(client, request, sizeof(request))) break;
                request_written = frame_request_time(client);
            } else if (type == 3) {
                uint8_t header[7];
                if (receive(fd, header, sizeof(header)) || discard(fd, u32(header + 3))) break;
            } else if (type != 2) {
                break;
            }
        }
    }
    free(pixels);
    free(packed);
    snprintf(error, error_size, "The Linux display connection closed.");
    return -1;
}
