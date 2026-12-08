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
// Whether the controller drives the guest (on at start). Off, the guest's controller and the keys and buttons mapped
// to X are let go and stay still, for an app's own screens; the app reads the controller (pinguin_gamepad_set_listener).
void pinguin_gamepad_set_guest_input(bool on);
// Whether the running game may read the controller itself (true at start). False, for a game without controller
// support (Steam's controller_support "none"), the controller stays the keyboard and mouse even while a program has
// /dev/input/event0 open, as Steam Input gives such games a keyboard and mouse template. The guest's controller still
// gets every change. Set it when a game starts and back to true when it ends.
void pinguin_gamepad_set_guest_pad(bool offered);
// Whether a game's rumble plays (on at start): on the controller's motors, or on the phone's Taptic Engine when the
// controller in use has none iOS drives or there is no controller. Needs CoreHaptics linked.
void pinguin_gamepad_set_rumble(bool on);

#ifdef __OBJC__
@class GCExtendedGamepad, GCControllerElement;
// Gives the Home (PS, Xbox) button to the app: handler runs on the main queue when it is pressed and let go, and the
// guest no longer gets it (BTN_MODE). NULL gives it back to the guest.
void pinguin_gamepad_set_guide_handler(void (^handler)(bool pressed));
// Runs on the main queue after each change of a controller, as its valueChangedHandler would; the engine keeps that
// handler, which an app must not replace. NULL removes it.
void pinguin_gamepad_set_listener(void (^listener)(GCExtendedGamepad *pad, GCControllerElement *element));
@class NSString;
// Where the controller's session lines go (the mapping turning on and off); ScreenInstall points it at the Screen's log.
void pinguin_gamepad_set_log(void (^log)(NSString *line));
#endif
