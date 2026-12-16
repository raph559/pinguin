#pragma once
#include <stddef.h>
#include <stdint.h>

// The X screen's modes as guest programs see them through RandR: only those of the screen's size (x11_modes.c).
struct x11_modes;
struct x11_modes *pinguin_x11_modes_new(void);
void pinguin_x11_modes_free(struct x11_modes *m);
// What the X server read of a guest client's connection: its requests.
void pinguin_x11_modes_requests(struct x11_modes *m, const uint8_t *data, size_t len);
// What the client read of the server's answers, changed in place. Returns how many modes it hid from the client the
// first time it hid any on this connection, else 0.
unsigned pinguin_x11_modes_replies(struct x11_modes *m, uint8_t *data, size_t len);
// The X screen's size as the modes are shown, 0 when not known: width << 16 | height.
uint32_t pinguin_x11_screen_size(void);
// The app made the X screen width x height (core/xinput.c).
void pinguin_x11_screen_size_is(int width, int height);
