// A controller paired with the iPhone drives the guest's controller (/dev/input/event0).
#pragma once
#include <stdbool.h>

// Watches for controllers and forwards their state. Safe to call again.
void pinguin_gamepad_start(void);
// Releases any held mapped X11 keys/buttons and clears touchpad/latch state (e.g. when the app resigns active).
void pinguin_gamepad_release(void);
// Resets mapped layout/button tracking when a new X11 session connects.
void pinguin_gamepad_session_opened(void);
// Registers Screen touch hooks so Gamepad never probes while a screen touch is held and can clear stuck RFB buttons.
void pinguin_gamepad_set_touch_hooks(bool (*is_touch_down)(void), void (*release_touch)(void));
