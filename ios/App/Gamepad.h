// A controller paired with the iPhone drives the guest's controller (/dev/input/event0).
#pragma once

// Watches for controllers and forwards their state. Safe to call again.
void pinguin_gamepad_start(void);
