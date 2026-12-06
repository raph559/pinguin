#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int fd;
    pthread_mutex_t writer;
    const atomic_bool *measure_frame_wait;
    double frame_read_seconds;
    double frame_wait_seconds;
    size_t frame_pixel_bytes;
} PinguinRFB;

typedef void (*PinguinFrame)(void *context, unsigned width, unsigned height, const uint8_t *bgra);

PinguinRFB *pinguin_rfb_new(int fd);
void pinguin_rfb_free(PinguinRFB *client);
int pinguin_rfb_run(PinguinRFB *client, PinguinFrame frame, void *context, char *error, size_t error_size);
int pinguin_rfb_pointer(PinguinRFB *client, uint16_t x, uint16_t y, uint8_t buttons);
int pinguin_rfb_key(PinguinRFB *client, uint32_t keysym, int pressed);
