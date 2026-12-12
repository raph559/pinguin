#pragma once
#include <stddef.h>
#include <stdint.h>

// Stream position on the server end of one guest X11 connection. Copy only
// framing and selected fixed request fields. Skip authentication and image data.
struct x11_trace {
    int client;
    uint64_t skip;
    uint8_t header[32];
    unsigned have, need, setup, big, requests, draws, fills, clears, maps, reports, pending, creates;
    unsigned samples, window_copies, unclassified;
    uint32_t windows[16], last_target;
};
struct pinguin_proc;
void pinguin_x11_requests(struct x11_trace *x, struct pinguin_proc *p, uint64_t id, const void *data, size_t len);
