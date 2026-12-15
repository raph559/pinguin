// A controller paired with the iPhone drives the guest's controller (/dev/input/event0).
#pragma once
#include <stdbool.h>
#include <stdint.h>
// By its place from here, so the header needs only its own folder on the include path, as the others here do.
#include "../../include/pinguin.h"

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
// The app's on-screen controller, as a second controller beside a physical one; NULL when there is none (the controls
// hidden). Main thread, at each change. The guest's controller is the two merged: buttons either holds, each stick the
// one farther from its centre, each trigger the higher, the d-pad per axis the one not centred (the physical one when
// both are off centre). It goes where a physical controller's state goes: to the guest's controller, or through the
// keyboard and mouse mapping (with the same layouts) when no program reads the controller or the game has no
// controller support; its Home goes to the guide handler. pinguin_gamepad_release and the other releases let it go,
// and the app sends it again at its next change; a controller connecting or going leaves it. No listener call.
void pinguin_gamepad_set_onscreen(const pinguin_native_gamepad *state);
// X keys (by keysym) and mouse buttons (1 left, 2 middle, 3 right; 4 and 5 one wheel step per press) the on-screen
// controls hold under the player's own mapping. Main thread. A key or button the controller's mapping also holds stays
// down until both let it go; the stuck-button watchdog leaves a button held here alone; the releases let these go too.
// 0, or -1 when X took nothing (no session, or no key for the keysym).
int pinguin_gamepad_onscreen_key(uint32_t keysym, bool down);
int pinguin_gamepad_onscreen_button(int button, bool down);

#ifdef __OBJC__
@class GCExtendedGamepad, GCControllerElement;
// Gives the Home (PS, Xbox) button to the app: handler runs on the main queue when it is pressed and let go, and the
// guest no longer gets it (BTN_MODE). NULL gives it back to the guest.
void pinguin_gamepad_set_guide_handler(void (^handler)(bool pressed));
// The pointer as the game uses it: captured when an X client holds a grab of it, cursor_shown when the cursor's shape
// is not all transparent. The grab is any client's: a game's mouse look, but also a launcher's or a toolkit's open
// drop-down or pop-up menu (Qt and GTK grab the pointer while one is open), a drag, or the window manager moving a
// window. Watched while a handler is set, whether or not the controller is the keyboard and mouse,
// with the probes the layouts use (at each cursor change and every 500 ms, no capture probe while a mouse button or a
// touch is held) and their debouncing (a capture at once, a release after a cursor change, a menu key or two probes in
// a row). The handler runs on the main queue once both are known and again at each change of either; nothing is told
// while they cannot be. NULL stops watching; with no handler and no mapping, nothing is probed.
void pinguin_gamepad_set_cursor_handler(void (^handler)(bool captured, bool cursor_shown));
// Runs on the main queue after each change of a controller, as its valueChangedHandler would; the engine keeps that
// handler, which an app must not replace. NULL removes it.
void pinguin_gamepad_set_listener(void (^listener)(GCExtendedGamepad *pad, GCControllerElement *element));
@class NSString;
// Where the controller's session lines go (the mapping turning on and off); ScreenInstall points it at the Screen's log.
void pinguin_gamepad_set_log(void (^log)(NSString *line));
#endif
