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
} MDRFB;

typedef void (*MDFrame)(void *context, unsigned width, unsigned height, const uint8_t *bgra);

MDRFB *md_rfb_new(int fd);
void md_rfb_free(MDRFB *client);
int md_rfb_run(MDRFB *client, MDFrame frame, void *context, char *error, size_t error_size);
int md_rfb_pointer(MDRFB *client, uint16_t x, uint16_t y, uint8_t buttons);
int md_rfb_key(MDRFB *client, uint32_t keysym, int pressed);
