// Forwards an iOS game controller (Xbox, PlayStation, MFi) to the guest's virtual Xbox 360 controller, which the
// engine serves at /dev/input/event0. Linux points Y down, iOS up.
//
// While no guest program reads that controller (a game without controller support, such as Minecraft Java, or a
// desktop program), or while the app says the game has no controller support (pinguin_gamepad_set_guest_pad), the
// controller drives the X session's keyboard and mouse instead, in one of two layouts:
// - a program has captured the pointer (a game's mouse look): left stick W/A/S/D, right stick looks (mouse motion by
//   amounts), right trigger left click, left trigger right click, bumpers the wheel, A space, B left shift, X e, Y q,
//   Start Escape, Back Tab, left stick click left control, right stick click middle button, d-pad arrows;
// - the pointer is free (menus, desktop programs, strategy and sim games, which are used with the mouse): the left
//   stick moves the pointer, the right stick and the d-pad hold the arrow keys (which move the camera in most such
//   games), A or the right trigger left click, X or the left trigger right click, B or Start Escape, Y Return, Back
//   Tab, bumpers the wheel.
// In both, a PlayStation controller's touchpad is a laptop's: a finger moving on it moves the pointer, pressing it
// clicks.
// A front end with its own layouts uses the same engine calls (include/pinguin.h).
//
// A game's rumble (force feedback on /dev/input/event0) plays on the controller's motors, its strong motor on the
// left handle and its weak one on the right when the controller has both, else on the phone's Taptic Engine.
#import <CoreHaptics/CoreHaptics.h>
#import <GameController/GameController.h>
#import <UIKit/UIKit.h>
#import "Gamepad.h"
#include "pinguin.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>

enum { KEY, BUTTON, WHEEL };
typedef struct {
    int kind;
    uint32_t code;  // keysym, or button number
    bool down;
} Output;

enum { K_W, K_A, K_S, K_D, K_SPACE, K_SHIFT, K_E, K_Q, K_ESCAPE, K_TAB, K_CONTROL, K_RETURN, K_UP, K_DOWN, K_LEFT,
       K_RIGHT, B_LEFT, B_MIDDLE, B_RIGHT, WHEEL_UP, WHEEL_DOWN, OUTPUTS };
static Output outputs[OUTPUTS] = {
    [K_W] = {KEY, 'w'}, [K_A] = {KEY, 'a'}, [K_S] = {KEY, 's'}, [K_D] = {KEY, 'd'}, [K_SPACE] = {KEY, ' '},
    [K_SHIFT] = {KEY, 0xffe1}, [K_E] = {KEY, 'e'}, [K_Q] = {KEY, 'q'}, [K_ESCAPE] = {KEY, 0xff1b},
    [K_TAB] = {KEY, 0xff09}, [K_CONTROL] = {KEY, 0xffe3}, [K_RETURN] = {KEY, 0xff0d}, [K_UP] = {KEY, 0xff52},
    [K_DOWN] = {KEY, 0xff54}, [K_LEFT] = {KEY, 0xff51}, [K_RIGHT] = {KEY, 0xff53}, [B_LEFT] = {BUTTON, 1},
    [B_MIDDLE] = {BUTTON, 2}, [B_RIGHT] = {BUTTON, 3}, [WHEEL_UP] = {WHEEL, 4}, [WHEEL_DOWN] = {WHEEL, 5}};

static GCExtendedGamepad *active_pad;
static pinguin_native_gamepad phys;         // the physical controller's last state (all zero without one)
static pinguin_native_gamepad screen_pad;   // the app's on-screen controller (pinguin_gamepad_set_onscreen)
static bool screen_on;                 // the app shows one
static bool phys_home;                 // the physical Home button, for its log lines
static bool guest_input = true;        // the controller drives the guest (else only the app reads it)
static bool guest_pad = true;          // the game may read the controller itself (pinguin_gamepad_set_guest_pad)
static void (^note)(NSString *line);   // the session log (pinguin_gamepad_set_log)
static bool guide_down;                // the Home button, as the guide handler last saw it
static NSString *since(void);          // when a gamepad line came, for the log
static void refuse_system_gestures(GCController *controller);
static double home_down_at;            // CACurrentMediaTime of the last Home press, for its length
static uint32_t phys_logged;           // Back and Start, as their log lines last said
static double back_down_at, start_down_at;  // CACurrentMediaTime of their last presses
static void (^guide_handler)(bool pressed);
static void (^pad_listener)(GCExtendedGamepad *pad, GCControllerElement *element);
static bool mapping;                   // the controller is the keyboard and mouse now
static int layout_captured = 0;        // the layout in use: 1 for a captured pointer, 0 for a free one
static pinguin_native_gamepad last;         // the controller's last state
static bool rt_down, lt_down;          // trigger hysteresis state
static uint8_t rt_rest, lt_rest;       // resting trigger offset (handles worn DualShock/Xbox triggers)
static double move_x, move_y, speed;   // pointer motion: stick values (-1 to 1) and pixels a second at full tilt
static double carry_x, carry_y;        // fractions of a pixel not yet sent
static dispatch_source_t move_timer;   // moves the pointer while a stick that moves it is off centre
static dispatch_source_t watch_timer;  // watches XFIXES cursor changes and runs the X11 button watchdog
static unsigned seen_cursor_changes;
static uint64_t last_probe_ns;
static uint64_t last_menu_key_ns;      // last Esc/E/Tab transition: allows instant 1 -> 0 layout switch
static uint64_t last_b1_edge_ns;       // last B_LEFT state change (for stuck-button watchdog grace period)
static uint64_t last_b3_edge_ns;       // last B_RIGHT state change
static int free_streak;                // consecutive ungrabbed probes while in captured layout
static bool pending_cursor_probe;
static bool touch_click;               // the touchpad is pressed
static float touch_x, touch_y;         // where the finger was, -1 to 1
static bool touching;                  // a finger was on the touchpad at the last report
static bool latched[OUTPUTS];          // action buttons held across a layout switch stay off until released once
static unsigned b1_log_count;          // cap routine B_LEFT edge logs per session
static atomic_bool probing;
static void (^cursor_handler)(bool captured, bool cursor_shown);  // pinguin_gamepad_set_cursor_handler
static int watched_captured;           // the pointer captured (1) or free (0), debounced as the layouts are
static bool captured_known;            // a probe told watched_captured since the handler was set or X opened
static int cursor_hidden = -1;         // the cursor's shape all transparent (1), shown (0), not known (-1)
static int cursor_told = -1;           // what the cursor handler was last told: captured * 2 + shown
static bool (*touch_down_hook)(void);
static void (*release_touch_hook)(void);

// Rumble. Everything below runs on rumble_queue.
static dispatch_queue_t rumble_queue;
static bool rumble_on = true;              // pinguin_gamepad_set_rumble
static GCController *rumble_pad;           // the controller in use, as watch() last chose it
static GCController *rumble_built_for;     // whose motors the engines drive (nil: the phone's)
static bool rumble_built;
static int rumble_engines;                 // 2: strong and weak motor apart; 1: one engine for both
static CHHapticEngine *engines[2];
static id<CHHapticAdvancedPatternPlayer> players[2];
static bool playing[2];
static NSString *rumble_place;             // where it plays, for the log; logged when it changes
static NSString *rumble_logged_place;
static uint16_t rumble_strong, rumble_weak;  // the guest's levels

void pinguin_gamepad_set_touch_hooks(bool (*is_touch_down)(void), void (*release_touch)(void)) {
    touch_down_hook = is_touch_down;
    release_touch_hook = release_touch;
}

static bool screen_touch_down(void) { return touch_down_hook && touch_down_hook(); }

// The X keys and mouse buttons held, and by whom: the mapping's outputs and the app's on-screen controls. One goes down
// in X when the first holds it and up once the last lets it go. A press X refused leaves it as it was, to be tried
// again.
typedef struct { int kind; uint32_t code; bool mapped; int app; } Hold;
static Hold holds[64];
static int nholds;

static int x_send(int kind, uint32_t code, bool down) {
    return kind == KEY ? pinguin_native_x11_key(code, down) : pinguin_native_x11_button((int)code, down);
}

static Hold *hold_for(int kind, uint32_t code) {
    for (int i = 0; i < nholds; i++)
        if (holds[i].kind == kind && holds[i].code == code) return &holds[i];
    if (nholds == (int)(sizeof(holds) / sizeof(holds[0]))) return NULL;
    holds[nholds] = (Hold){kind, code, false, 0};
    return &holds[nholds++];
}

static int hold_set(int kind, uint32_t code, bool by_app, bool down) {
    Hold *h = hold_for(kind, code);
    if (!h) return x_send(kind, code, down);
    Hold before = *h;
    if (by_app) h->app = down ? h->app + 1 : h->app > 0 ? h->app - 1 : 0;
    else h->mapped = down;
    bool was = before.mapped || before.app > 0, is = h->mapped || h->app > 0;
    if (was == is) return 0;
    int r = x_send(kind, code, is);
    if (r != 0 && is) *h = before;
    return r;
}

static bool app_holds(int kind, uint32_t code) {
    for (int i = 0; i < nholds; i++)
        if (holds[i].kind == kind && holds[i].code == code) return holds[i].app > 0;
    return false;
}

static void release_app_holds(void) {
    for (int i = 0; i < nholds; i++) {
        if (!holds[i].app) continue;
        holds[i].app = 0;
        if (!holds[i].mapped) x_send(holds[i].kind, holds[i].code, false);
    }
}

static void set_output(int which, bool down) {
    Output *o = &outputs[which];
    if (o->down == down) return;
    int r = 0;
    if (o->kind == KEY || o->kind == BUTTON) r = hold_set(o->kind, o->code, false, down);
    else if (down) {  // a wheel step per press
        r = pinguin_native_x11_button((int)o->code, 1);
        pinguin_native_x11_button((int)o->code, 0);
    }
    if (!down || r == 0) o->down = down;
    if (which == B_LEFT) {
        last_b1_edge_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (b1_log_count < 200 || r != 0) {
            b1_log_count++;
            fprintf(stderr, "gamepad: B_LEFT %s (layout=%d rt=%u A=%d tp=%d r=%d)\n",
                    down ? "DOWN" : "UP", layout_captured, last.rt, !!(last.buttons & PINGUIN_PAD_A), touch_click, r);
        }
    } else if (which == B_RIGHT) {
        last_b3_edge_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
}

static void release_all(void) {
    for (int i = 0; i < OUTPUTS; i++) set_output(i, false);
    move_x = move_y = 0;
}

// A stick direction: on past 0.5 of the way, off again below 0.35, so it does not flicker at the edge.
static bool past(bool now, double value) { return now ? value > 0.35 : value > 0.5; }
// Analog triggers: press >= 50% (or rest + 72), release < 38% (or rest + 40), so worn triggers that rest non-zero
// (e.g. DualShock 4 R2 resting around 50/255) never chatter or stick on release.
static bool trigger_past(bool now, uint8_t value, uint8_t rest) {
    int press_th = rest + 72;
    if (press_th < 128) press_th = 128;
    if (press_th > 220) press_th = 220;
    int release_th = rest + 40;
    if (release_th < 96) release_th = 96;
    if (release_th > press_th - 24) release_th = press_th - 24;
    return now ? (int)value > release_th : (int)value > press_th;
}

static double shaped(double v) {
    double dead = 0.12, a = fabs(v);
    if (a < dead) return 0;
    a = (a - dead) / (1 - dead);
    return copysign(a * a, v);  // fine aim near the centre, fast at the edge
}

static void move_tick(void) {
    enum { RATE = 120 };  // updates a second
    carry_x += shaped(move_x) * speed / RATE;
    carry_y += shaped(move_y) * speed / RATE;
    int dx = (int)carry_x, dy = (int)carry_y;
    carry_x -= dx;
    carry_y -= dy;
    pinguin_native_x11_motion(dx, dy);
}

static void update_motion(void) {
    bool moving = mapping && (shaped(move_x) != 0 || shaped(move_y) != 0);
    if (moving && !move_timer) {
        move_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(move_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 120, NSEC_PER_SEC / 1000);
        dispatch_source_set_event_handler(move_timer, ^{ move_tick(); });
        dispatch_resume(move_timer);
    } else if (!moving && move_timer) {
        dispatch_source_cancel(move_timer);
        move_timer = nil;
        carry_x = carry_y = 0;
    }
}

static void map_captured(const pinguin_native_gamepad *s, bool want[OUTPUTS]) {
    double lx = s->lx / 32767.0, ly = s->ly / 32767.0;
    want[K_W] = past(outputs[K_W].down, -ly);
    want[K_S] = past(outputs[K_S].down, ly);
    want[K_A] = past(outputs[K_A].down, -lx);
    want[K_D] = past(outputs[K_D].down, lx);
    want[K_SPACE] = s->buttons & PINGUIN_PAD_A;
    want[K_SHIFT] = s->buttons & PINGUIN_PAD_B;
    want[K_E] = s->buttons & PINGUIN_PAD_X;
    want[K_Q] = s->buttons & PINGUIN_PAD_Y;
    want[K_ESCAPE] = s->buttons & PINGUIN_PAD_START;
    want[K_TAB] = s->buttons & PINGUIN_PAD_BACK;
    want[K_CONTROL] = s->buttons & PINGUIN_PAD_LS;
    want[B_MIDDLE] = s->buttons & PINGUIN_PAD_RS;
    want[B_LEFT] = rt_down;
    want[B_RIGHT] = lt_down;
    move_x = s->rx / 32767.0;
    move_y = s->ry / 32767.0;
    speed = 1400;  // a quick turn with the stick all the way over
}

static void map_free(const pinguin_native_gamepad *s, bool want[OUTPUTS]) {
    want[B_LEFT] = (s->buttons & PINGUIN_PAD_A) || rt_down;
    want[B_RIGHT] = (s->buttons & PINGUIN_PAD_X) || lt_down;
    want[K_ESCAPE] = s->buttons & (PINGUIN_PAD_B | PINGUIN_PAD_START);
    want[K_RETURN] = s->buttons & PINGUIN_PAD_Y;
    want[K_TAB] = s->buttons & PINGUIN_PAD_BACK;
    want[B_MIDDLE] = s->buttons & PINGUIN_PAD_RS;
    double rx = s->rx / 32767.0, ry = s->ry / 32767.0;
    want[K_UP] = past(outputs[K_UP].down, -ry);
    want[K_DOWN] = past(outputs[K_DOWN].down, ry);
    want[K_LEFT] = past(outputs[K_LEFT].down, -rx);
    want[K_RIGHT] = past(outputs[K_RIGHT].down, rx);
    move_x = s->lx / 32767.0;
    move_y = s->ly / 32767.0;
    speed = 900;  // across the screen in about a second
}

static void compute_want(bool want[OUTPUTS]) {
    if (!mapping) {
        move_x = move_y = 0;
        return;
    }
    if (layout_captured) map_captured(&last, want);
    else map_free(&last, want);
    want[B_LEFT] |= touch_click;
    want[WHEEL_UP] = last.buttons & PINGUIN_PAD_LB;
    want[WHEEL_DOWN] = last.buttons & PINGUIN_PAD_RB;
    want[K_UP] |= last.hat_y < 0;
    want[K_DOWN] |= last.hat_y > 0;
    want[K_LEFT] |= last.hat_x < 0;
    want[K_RIGHT] |= last.hat_x > 0;
}

static bool button_held(int button) {
    int which = button == 1 ? B_LEFT : button == 2 ? B_MIDDLE : B_RIGHT;
    return outputs[which].down || app_holds(BUTTON, (uint32_t)button);
}

static bool mouse_button_held(void) {
    return button_held(1) || button_held(2) || button_held(3);
}

static void switch_layout(int captured, const char *reason, int mask) {
    int prev = layout_captured;
    release_all();
    layout_captured = captured;
    // When entering captured gameplay, defensively release primary mouse buttons in X11 in case a menu click
    // crossed the XGrabPointer boundary without its release clearing the XTEST device.
    if (captured) {
        if (!app_holds(BUTTON, 1)) pinguin_native_x11_button(1, 0);
        if (!app_holds(BUTTON, 3)) pinguin_native_x11_button(3, 0);
    }
    // Any action/click still held from the old layout (e.g. A or RT used to click a menu button) must be released
    // before firing in the new layout, so exiting a menu never sticks left-click or triggers an accidental jump.
    bool next[OUTPUTS] = {false};
    compute_want(next);
    for (int i = K_SPACE; i < OUTPUTS; i++) latched[i] = next[i];
    if (prev != captured) {
        fprintf(stderr, "gamepad: layout %s -> %s (reason=%s mask=0x%x rt=%u A=%d)\n",
                prev ? "captured" : "free", captured ? "captured" : "free", reason ? reason : "?",
                mask >= 0 ? mask : 0, last.rt, !!(last.buttons & PINGUIN_PAD_A));
    }
}

static bool apply(void) {
    bool want[OUTPUTS] = {false};
    compute_want(want);
    for (int i = 0; i < OUTPUTS; i++) {
        if (!want[i]) latched[i] = false;
        else if (latched[i]) want[i] = false;
    }
    if ((outputs[K_ESCAPE].down != want[K_ESCAPE]) || (outputs[K_E].down != want[K_E]) ||
        (outputs[K_TAB].down != want[K_TAB]))
        last_menu_key_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool released_toggle =
        (outputs[B_LEFT].down && !want[B_LEFT]) || (outputs[B_RIGHT].down && !want[B_RIGHT]) ||
        (outputs[K_ESCAPE].down && !want[K_ESCAPE]) || (outputs[K_E].down && !want[K_E]) ||
        (outputs[K_RETURN].down && !want[K_RETURN]);
    for (int i = 0; i < OUTPUTS; i++) set_output(i, want[i]);
    update_motion();
    return released_toggle;
}

static void probe_pointer(bool force, bool cursor_changed, const char *reason);

// Tells the cursor handler the pointer's capture and the cursor's shape, once both are known and when either changed.
static void tell_cursor(void) {
    if (!cursor_handler || !captured_known || cursor_hidden < 0) return;
    int told = (watched_captured ? 2 : 0) | (cursor_hidden ? 0 : 1);
    if (told == cursor_told) return;
    cursor_told = told;
    fprintf(stderr, "gamepad: the pointer is %s, the cursor %s\n", watched_captured ? "captured" : "free",
            cursor_hidden ? "hidden" : "shown");
    cursor_handler(watched_captured != 0, !cursor_hidden);
}

// A probe's answer: a capture is taken at once (not while a mouse button is held), a release once the cursor's shape
// changed, a menu key went by or two probes in a row said so. While the controller is the keyboard and mouse, it
// switches the layout; the cursor handler follows the same state either way.
static void captured_seen(int captured, bool cursor_changed, const char *reason, int mask, bool touch_now, uint64_t t) {
    int now = mapping ? layout_captured : watched_captured;
    int next = now;
    if (captured == 1) {
        free_streak = 0;
        if (!now && !mouse_button_held() && !touch_now) next = 1;
    } else if (captured == 0 && now) {
        bool menu_key = (t - last_menu_key_ns) < 600000000ull;
        if (cursor_changed || menu_key || ++free_streak >= 2) {
            free_streak = 0;
            next = 0;
        } else {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 80 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                if ((mapping && layout_captured) || (!mapping && cursor_handler && watched_captured))
                    probe_pointer(true, false, "confirm");
            });
        }
    }
    if (mapping && next != now) {
        switch_layout(next, reason, mask);
        apply();
    }
    watched_captured = mapping ? layout_captured : next;
    if (captured == 0 || captured == 1) captured_known = true;
}

// Checks X11 button state (QueryPointer, zero side effects) and pointer capture (atomic GrabPointer+UngrabPointer)
// off the main thread. Never calls GrabPointer while a mouse button is down in the free layout (X11's implicit
// active button grab would falsely report AlreadyGrabbed). Also acts as a stuck-button watchdog: if X11 still
// reports Button1Mask/Button3Mask down while neither the controller nor the touchscreen holds it, releases both
// XTEST and RFB buttons.
static void probe_pointer(bool force, bool cursor_changed, const char *reason) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!force && now - last_probe_ns < 100000000ull) return;
    if (atomic_exchange(&probing, true)) {
        if (cursor_changed) pending_cursor_probe = true;
        return;
    }
    last_probe_ns = now;
    bool cur_captured = (mapping ? layout_captured : watched_captured) != 0;
    bool local_btn_down = mouse_button_held() || screen_touch_down();
    bool read_shape = cursor_handler && (cursor_changed || cursor_hidden < 0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int mask = pinguin_native_x11_pointer_buttons();
        int captured = -2;  // skipped
        bool x11_btn_down = mask >= 0 && (mask & 0x0700) != 0;
        if (cur_captured || (!local_btn_down && !x11_btn_down)) {
            captured = pinguin_native_x11_pointer_captured();
        }
        // The shape, only when it changed: all transparent is a program hiding the cursor (mouse look).
        int hidden = -2;  // not read
        if (read_shape) {
            static uint32_t pixels[64 * 64];
            pinguin_native_cursor c;
            hidden = -1;
            if (pinguin_native_x11_cursor(&c, pixels, 64 * 64) == 0) {
                hidden = c.width && c.height;
                for (size_t i = 0; hidden == 1 && i < (size_t)c.width * c.height; i++)
                    if (pixels[i] >> 24) hidden = 0;
                if (!c.width || !c.height) hidden = 0;  // larger than read: a shape, shown
            }
        }
        atomic_store(&probing, false);
        dispatch_async(dispatch_get_main_queue(), ^{
            uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            bool touch_now = screen_touch_down();
            if (hidden != -2) cursor_hidden = hidden;
            if (mask >= 0 && mapping) {
                if ((mask & 0x0100) && !button_held(1) && !touch_now &&
                    (t - last_b1_edge_ns) > 120000000ull) {
                    fprintf(stderr, "gamepad: WATCHDOG X11 button1 stuck (mask=0x%x layout=%d rt=%u A=%d tp=%d) -> releasing\n",
                            mask, layout_captured, last.rt, !!(last.buttons & PINGUIN_PAD_A), touch_click);
                    pinguin_native_x11_button(1, 0);
                    if (release_touch_hook) release_touch_hook();
                    last_b1_edge_ns = t;
                }
                if ((mask & 0x0400) && !button_held(3) && !touch_now &&
                    (t - last_b3_edge_ns) > 120000000ull) {
                    fprintf(stderr, "gamepad: WATCHDOG X11 button3 stuck (mask=0x%x layout=%d lt=%u) -> releasing\n",
                            mask, layout_captured, last.lt);
                    pinguin_native_x11_button(3, 0);
                    if (release_touch_hook) release_touch_hook();
                    last_b3_edge_ns = t;
                }
            }
            if (mapping || cursor_handler) captured_seen(captured, cursor_changed, reason, mask, touch_now, t);
            tell_cursor();
            if (pending_cursor_probe) {
                pending_cursor_probe = false;
                if (mapping || cursor_handler) probe_pointer(true, true, "cursor-deferred");
            }
        });
    });
}

static void update_watch_timer(void) {
    bool need = active_pad != nil || screen_on || cursor_handler;
    if (need && !watch_timer) {
        watch_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(watch_timer, DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC, 15 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(watch_timer, ^{
            if (!mapping && !cursor_handler) return;
            unsigned changes = pinguin_native_x11_cursor_changes();
            if (changes != seen_cursor_changes) {
                seen_cursor_changes = changes;
                probe_pointer(true, true, "cursor");
                return;
            }
            uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (now - last_probe_ns >= 500000000ull) {
                probe_pointer(false, false, "poll");
            }
        });
        dispatch_resume(watch_timer);
    } else if (!need && watch_timer) {
        dispatch_source_cancel(watch_timer);
        watch_timer = nil;
    }
}

// The touchpad as a laptop's: the pointer follows the finger's movement. It reports (0, 0) with no finger on it, so a
// move from or to there is a touch starting or ending, not a movement.
static void follow_touchpad(GCExtendedGamepad *pad) {
    GCControllerDirectionPad *touchpad = nil;
    GCControllerButtonInput *press = nil;
    if ([pad isKindOfClass:GCDualShockGamepad.class]) {
        touchpad = ((GCDualShockGamepad *)pad).touchpadPrimary;
        press = ((GCDualShockGamepad *)pad).touchpadButton;
    } else if ([pad isKindOfClass:GCDualSenseGamepad.class]) {
        touchpad = ((GCDualSenseGamepad *)pad).touchpadPrimary;
        press = ((GCDualSenseGamepad *)pad).touchpadButton;
    }
    if (!touchpad) return;
    touch_click = press.isPressed;
    float x = touchpad.xAxis.value, y = touchpad.yAxis.value;
    bool now = x != 0 || y != 0;
    if (now && touching && mapping) {
        const double scale = 260;  // pixels for half the touchpad's width: about the screen's width for a full swipe
        carry_x += (x - touch_x) * scale;
        carry_y -= (y - touch_y) * scale;  // up is positive on iOS, down on Linux
        int dx = (int)carry_x, dy = (int)carry_y;
        carry_x -= dx;
        carry_y -= dy;
        pinguin_native_x11_motion(dx, dy);
    }
    touch_x = x;
    touch_y = y;
    touching = now;
}

// The guest's controller: the physical one merged with the app's on-screen one (pinguin_gamepad_set_onscreen).
static int16_t centred_less(int16_t a, int16_t b) { return a ? a : b; }

static pinguin_native_gamepad merged(void) {
    pinguin_native_gamepad m = phys;
    if (!screen_on) return m;
    const pinguin_native_gamepad *s = &screen_pad;
    m.buttons |= s->buttons;
    if (hypot(s->lx, s->ly) > hypot(m.lx, m.ly)) { m.lx = s->lx; m.ly = s->ly; }
    if (hypot(s->rx, s->ry) > hypot(m.rx, m.ry)) { m.rx = s->rx; m.ry = s->ry; }
    m.lt = MAX(m.lt, s->lt);
    m.rt = MAX(m.rt, s->rt);
    m.hat_x = (int8_t)centred_less(m.hat_x, s->hat_x);
    m.hat_y = (int8_t)centred_less(m.hat_y, s->hat_y);
    return m;
}

// Sends the merged controller on: to the guide handler for Home, then to the guest's controller or through the
// keyboard and mouse mapping. pad is the physical one that changed, for its touchpad, or nil.
static void feed(GCExtendedGamepad *pad) {
    pinguin_native_gamepad state = merged();
    bool guide = (state.buttons & PINGUIN_PAD_GUIDE) != 0;
    if (guide_handler) {
        state.buttons &= ~PINGUIN_PAD_GUIDE;
        if (guide != guide_down) {
            guide_down = guide;
            guide_handler(guide);
        }
    } else {
        guide_down = guide;
    }
    if (!guest_input) return;
    pinguin_native_set_gamepad(&state);  // also notices programs that stopped reading it
    last = state;
    if (state.rt < rt_rest) rt_rest = state.rt;
    if (state.lt < lt_rest) lt_rest = state.lt;
    rt_down = trigger_past(rt_down, state.rt, rt_rest);
    lt_down = trigger_past(lt_down, state.lt, lt_rest);
    if (pad) follow_touchpad(pad);
    int readers = pinguin_native_gamepad_readers();
    bool wanted = readers == 0 || !guest_pad;
    if (wanted != mapping && note)
        note([NSString stringWithFormat:@"PINGUIN gamepad: keyboard and mouse mapping %@ (%d program(s) read the "
                                        @"controller, the game %@ it)", wanted ? @"on" : @"off", readers,
                                        guest_pad ? @"may read" : @"has no support for"]);
    if (mapping && !wanted) {
        release_all();
        memset(latched, 0, sizeof(latched));
    }
    mapping = wanted;
    bool released_toggle = apply();
    if (mapping && released_toggle) {
        probe_pointer(true, false, "release");
        // Games that grab/ungrab without changing cursor shape often do so on their next frame (30-60 ms later).
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            if (mapping) probe_pointer(true, false, "post-release");
        });
    }
}

static void forward(GCExtendedGamepad *pad) {
    if (active_pad && pad != active_pad) return;
    pinguin_native_gamepad state = {0};
    struct { GCControllerButtonInput *button; uint32_t bit; } buttons[] = {
        {pad.buttonA, PINGUIN_PAD_A}, {pad.buttonB, PINGUIN_PAD_B}, {pad.buttonX, PINGUIN_PAD_X}, {pad.buttonY, PINGUIN_PAD_Y},
        {pad.leftShoulder, PINGUIN_PAD_LB}, {pad.rightShoulder, PINGUIN_PAD_RB}, {pad.buttonOptions, PINGUIN_PAD_BACK},
        {pad.buttonMenu, PINGUIN_PAD_START}, {pad.buttonHome, PINGUIN_PAD_GUIDE}, {pad.leftThumbstickButton, PINGUIN_PAD_LS},
        {pad.rightThumbstickButton, PINGUIN_PAD_RS}};
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
        if (buttons[i].button.isPressed) state.buttons |= buttons[i].bit;
    state.lx = (int16_t)(pad.leftThumbstick.xAxis.value * 32767);
    state.ly = (int16_t)(-pad.leftThumbstick.yAxis.value * 32767);
    state.rx = (int16_t)(pad.rightThumbstick.xAxis.value * 32767);
    state.ry = (int16_t)(-pad.rightThumbstick.yAxis.value * 32767);
    state.lt = (uint8_t)(pad.leftTrigger.value * 255);
    state.rt = (uint8_t)(pad.rightTrigger.value * 255);
    state.hat_x = (int8_t)(pad.dpad.right.isPressed - pad.dpad.left.isPressed);
    state.hat_y = (int8_t)(pad.dpad.down.isPressed - pad.dpad.up.isPressed);
    // With a guide handler the Home button is the app's, in a game too.
    bool guide = (state.buttons & PINGUIN_PAD_GUIDE) != 0;
    if (guide != phys_home) {
        phys_home = guide;
        // Each press is logged with what the app asked of iOS for the button and what iOS applies: when iOS opens its
        // Games app instead, this tells whether the press reached the app at all. Its length tells a short press from
        // a long one, which iOS may take for another gesture; after it the buttons are asked of iOS again.
        double now = CACurrentMediaTime();
        char held[48] = "";
        if (guide) home_down_at = now;
        else if (home_down_at) snprintf(held, sizeof(held), ", held %.2f s", now - home_down_at);
        fprintf(stderr, "gamepad: Home %s (%s)%s, system gesture asked %ld, bound to one %s, %s\n", guide ? "down" : "up",
                guide_handler ? "the app's guide handler takes it" : "no guide handler: the guest gets it", held,
                (long)pad.buttonHome.preferredSystemGestureState,
                pad.buttonHome.boundToSystemGesture ? "yes" : "no", since().UTF8String);
        if (!guide && pad.controller) refuse_system_gestures(pad.controller);
    }
    // Back (Share, View) and Start (Options, Menu) are logged the same way: iOS keeps Share for screenshots and
    // recordings unless the app asks for it, and holds a press back from the app while it takes it for one. A game
    // skips its cutscenes on Back (Tomb Raider): a press missing here never reached the app.
    struct { uint32_t bit; const char *name; GCControllerButtonInput *button; double *at; } logged[] = {
        {PINGUIN_PAD_BACK, "Back", pad.buttonOptions, &back_down_at}, {PINGUIN_PAD_START, "Start", pad.buttonMenu, &start_down_at}};
    for (size_t i = 0; i < sizeof(logged) / sizeof(logged[0]); i++) {
        bool down = (state.buttons & logged[i].bit) != 0;
        if (!logged[i].button || down == ((phys_logged & logged[i].bit) != 0)) continue;
        phys_logged ^= logged[i].bit;
        double now = CACurrentMediaTime();
        char held[48] = "";
        if (down) *logged[i].at = now;
        else if (*logged[i].at) snprintf(held, sizeof(held), ", held %.2f s", now - *logged[i].at);
        fprintf(stderr, "gamepad: %s (\"%s\") %s%s, system gesture asked %ld, bound to one %s, %s\n", logged[i].name,
                logged[i].button.localizedName.UTF8String ?: "?", down ? "down" : "up", held,
                (long)logged[i].button.preferredSystemGestureState, logged[i].button.boundToSystemGesture ? "yes" : "no",
                since().UTF8String);
    }
    phys = state;
    feed(pad);
}

// The controllers as they are now, sent on again (after a setting changed).
static void refeed(void) {
    if (active_pad) forward(active_pad);
    else if (screen_on) feed(nil);
}

static void release_on_main(void) {
    pinguin_native_gamepad released = {0};
    pinguin_native_set_gamepad(&released);
    last = released;
    phys = released;
    screen_pad = released;  // the app sends its state again at its next change
    phys_home = false;
    phys_logged = 0;
    rt_down = lt_down = false;
    free_streak = 0;
    pending_cursor_probe = false;
    touch_click = false;
    touching = false;
    memset(latched, 0, sizeof(latched));
    release_all();
    release_app_holds();
    // Defensively release primary mouse buttons in X11 in case a grab transition swallowed a release.
    pinguin_native_x11_button(1, 0);
    pinguin_native_x11_button(3, 0);
    update_motion();
}

void pinguin_gamepad_release(void) {
    if (NSThread.isMainThread) release_on_main();
    else dispatch_async(dispatch_get_main_queue(), ^{ release_on_main(); });
}

static void session_opened_on_main(void) {
    release_on_main();
    layout_captured = 0;
    watched_captured = 0;
    captured_known = false;
    cursor_hidden = -1;
    cursor_told = -1;
    b1_log_count = 0;
    seen_cursor_changes = pinguin_native_x11_cursor_changes();
    last_probe_ns = 0;
    if (active_pad || screen_on) refeed();
    if (mapping || cursor_handler) probe_pointer(true, false, "session-open");
}

static void on_main(void (^work)(void)) {
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

static void rumble_log(NSString *line) {
    fprintf(stderr, "gamepad: %s\n", line.UTF8String);
    on_main(^{ if (note) note([@"PINGUIN gamepad: " stringByAppendingString:line]); });
}

static void rumble_drop(void) {
    for (int i = 0; i < 2; i++) {
        if (players[i]) [players[i] stopAtTime:CHHapticTimeImmediate error:nil];
        [engines[i] stopWithCompletionHandler:nil];
        players[i] = nil;
        engines[i] = nil;
        playing[i] = false;
    }
    rumble_engines = 0;
    rumble_built = false;
}

// A looping continuous event at full intensity; the level is its intensity control. Sharper on the weak motor.
static id<CHHapticAdvancedPatternPlayer> rumble_player(CHHapticEngine *engine, float sharpness) {
    if (!engine) return nil;
    engine.playsHapticsOnly = YES;
    // iOS stopped or reset it (the app went to the background, the server restarted): built again at the next change.
    // Only while it is still in use, not after a newer one replaced it.
    __weak CHHapticEngine *weak = engine;
    void (^lost)(void) = ^{
        dispatch_async(rumble_queue, ^{
            CHHapticEngine *gone = weak;
            if (gone && (gone == engines[0] || gone == engines[1])) rumble_drop();
        });
    };
    engine.resetHandler = lost;
    engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
        (void)reason;
        lost();
    };
    NSError *error = nil;
    if (![engine startAndReturnError:&error]) {
        rumble_log([NSString stringWithFormat:@"rumble engine did not start: %@", error.localizedDescription]);
        return nil;
    }
    NSArray *parameters = @[
        [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1],
        [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness value:sharpness]
    ];
    CHHapticEvent *event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                                         parameters:parameters relativeTime:0 duration:1];
    CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:&error];
    id<CHHapticAdvancedPatternPlayer> player = pattern ? [engine createAdvancedPlayerWithPattern:pattern error:&error] : nil;
    if (!player) {
        rumble_log([NSString stringWithFormat:@"rumble pattern failed: %@", error.localizedDescription]);
        return nil;
    }
    player.loopEnabled = YES;
    return player;
}

static void rumble_build(void) {
    rumble_drop();
    rumble_built = true;
    rumble_built_for = rumble_pad;
    GCDeviceHaptics *haptics = rumble_pad.haptics;
    NSString *name = rumble_pad.vendorName ?: @"the controller";
    if (haptics) {
        NSSet<GCHapticsLocality> *places = haptics.supportedLocalities;
        if ([places containsObject:GCHapticsLocalityLeftHandle] && [places containsObject:GCHapticsLocalityRightHandle]) {
            engines[0] = [haptics createEngineWithLocality:GCHapticsLocalityLeftHandle];
            engines[1] = [haptics createEngineWithLocality:GCHapticsLocalityRightHandle];
            rumble_engines = 2;
            rumble_place = [NSString stringWithFormat:@"%@, strong motor left, weak right", name];
        } else {
            engines[0] = [haptics createEngineWithLocality:GCHapticsLocalityDefault];
            rumble_engines = 1;
            rumble_place = name;
        }
    }
    if (!engines[0] && CHHapticEngine.capabilitiesForHardware.supportsHaptics) {
        engines[0] = [[CHHapticEngine alloc] initAndReturnError:nil];
        rumble_engines = 1;
        rumble_place = haptics || !rumble_pad ? @"the phone" : [NSString stringWithFormat:@"the phone (%@ has no motors iOS drives)", name];
    }
    if (!engines[0]) {
        rumble_engines = 0;
        rumble_place = @"nothing: neither a controller nor the phone has haptics";
    }
    for (int i = 0; i < rumble_engines; i++)
        players[i] = rumble_player(engines[i], rumble_engines == 2 ? (i ? 0.6f : 0.2f) : 0.4f);
    if (![rumble_place isEqualToString:rumble_logged_place]) {
        rumble_logged_place = rumble_place;
        rumble_log([NSString stringWithFormat:@"a game rumbles; it plays on %@", rumble_place]);
    }
}

static void rumble_apply(void) {
    uint16_t strong = rumble_on ? rumble_strong : 0, weak = rumble_on ? rumble_weak : 0;
    if ((strong || weak) && (!rumble_built || rumble_built_for != rumble_pad)) rumble_build();
    float level[2] = {strong / 65535.0f, weak / 65535.0f};
    if (rumble_engines == 1) level[0] = MAX(level[0], level[1]);
    for (int i = 0; i < rumble_engines; i++) {
        if (!players[i]) continue;
        if (level[i] > 0) {
            if (!playing[i]) playing[i] = [players[i] startAtTime:CHHapticTimeImmediate error:nil];
            CHHapticDynamicParameter *intensity =
                [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                                value:level[i] relativeTime:0];
            [players[i] sendParameters:@[intensity] atTime:CHHapticTimeImmediate error:nil];
        } else if (playing[i]) {
            [players[i] stopAtTime:CHHapticTimeImmediate error:nil];
            playing[i] = false;
        }
    }
}

static void rumble_from_guest(uint16_t strong, uint16_t weak, void *context) {
    (void)context;
    dispatch_async(rumble_queue, ^{
        rumble_strong = strong;
        rumble_weak = weak;
        rumble_apply();
    });
}

// Called on main when the controller in use changes.
static void rumble_use(GCController *controller) {
    dispatch_async(rumble_queue, ^{
        if (rumble_pad == controller) return;
        rumble_pad = controller;
        if (rumble_built) rumble_drop();
        rumble_apply();  // a rumble already playing moves to it
    });
}

void pinguin_gamepad_set_rumble(bool on) {
    pinguin_gamepad_start();
    dispatch_async(rumble_queue, ^{
        if (rumble_on == on) return;
        rumble_on = on;
        fprintf(stderr, "gamepad: rumble %s\n", on ? "on" : "off");
        rumble_apply();
        if (!on) rumble_drop();
    });
}

void pinguin_gamepad_set_guest_input(bool on) {
    on_main(^{
        if (guest_input == on) return;
        guest_input = on;
        fprintf(stderr, "gamepad: %s\n", on ? "drives the guest again" : "no longer drives the guest");
        if (!on) release_on_main();
        else refeed();
    });
}

void pinguin_gamepad_set_guest_pad(bool offered) {
    on_main(^{
        if (guest_pad == offered) return;
        guest_pad = offered;
        if (note)
            note([NSString stringWithFormat:@"PINGUIN gamepad: the game %@", offered ? @"may read the controller"
                                                                                  : @"has no controller support: the "
                                                                                    @"controller stays the keyboard and mouse"]);
        refeed();
    });
}

void pinguin_gamepad_set_log(void (^log)(NSString *line)) {
    void (^copied)(NSString *) = [log copy];
    on_main(^{ note = copied; });
}

void pinguin_gamepad_set_guide_handler(void (^handler)(bool pressed)) {
    void (^copied)(bool) = [handler copy];
    on_main(^{
        guide_handler = copied;
        guide_down = (merged().buttons & PINGUIN_PAD_GUIDE) != 0;
        refeed();  // a Home button held for the guest is let go there
    });
}

void pinguin_gamepad_set_cursor_handler(void (^handler)(bool captured, bool cursor_shown)) {
    void (^copied)(bool, bool) = [handler copy];
    on_main(^{
        cursor_handler = copied;
        cursor_told = -1;
        update_watch_timer();
        if (copied) {
            if (!mapping) {
                watched_captured = layout_captured;
                captured_known = false;
            }
            probe_pointer(true, true, "cursor-handler");  // told once its probes answer
        }
    });
}

void pinguin_gamepad_set_onscreen(const pinguin_native_gamepad *state) {
    pinguin_native_gamepad copy = state ? *state : (pinguin_native_gamepad){0};
    bool on = state != NULL;
    on_main(^{
        screen_on = on;
        screen_pad = copy;
        update_watch_timer();
        feed(active_pad);
    });
}

int pinguin_gamepad_onscreen_key(uint32_t keysym, bool down) {
    return hold_set(KEY, keysym, true, down);
}

int pinguin_gamepad_onscreen_button(int button, bool down) {
    if (button == 4 || button == 5) {
        if (!down) return 0;
        int r = pinguin_native_x11_button(button, 1);
        pinguin_native_x11_button(button, 0);
        return r;
    }
    if (button < 1 || button > 3) return -1;
    int r = hold_set(BUTTON, (uint32_t)button, true, down);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (button == 1) last_b1_edge_ns = now;
    else if (button == 3) last_b3_edge_ns = now;
    return r;
}

void pinguin_gamepad_set_listener(void (^listener)(GCExtendedGamepad *pad, GCControllerElement *element)) {
    void (^copied)(GCExtendedGamepad *, GCControllerElement *) = [listener copy];
    on_main(^{ pad_listener = copied; });
}

void pinguin_gamepad_session_opened(void) {
    if (NSThread.isMainThread) session_opened_on_main();
    else dispatch_async(dispatch_get_main_queue(), ^{ session_opened_on_main(); });
}

// iOS keeps the Home (PS, Xbox) button for its Games app and Share/View for screenshots and recordings unless the app
// asks for them; Linux programs read them as MODE and SELECT. Asked through the gamepad profile and the physical input
// profile both, on connect and again shortly after and whenever the app comes back to the front: with the controller
// connecting during a game, iOS opened its Games app on the PS button (build 154).
// When the app was last made active and the controller in use connected (CACurrentMediaTime), for the Home lines: iOS
// took the PS button for its Games app on every press until the app had gone to the back and come again after the
// controller connected, then never (build 179). Each line says how long after both it came.
static double activated_at, connected_at;

static NSString *since(void) {
    double now = CACurrentMediaTime();
    return [NSString stringWithFormat:@"at %.1f s, %.1f s after the controller connected, %.1f s after the app was last "
                                      @"made active", now, connected_at ? now - connected_at : -1.0,
                                      activated_at ? now - activated_at : -1.0];
}

static void refuse_system_gestures(GCController *controller) {
    GCExtendedGamepad *pad = controller.extendedGamepad;
    NSMutableArray *elements = [NSMutableArray array];
    if (pad.buttonHome) [elements addObject:pad.buttonHome];
    if (pad.buttonOptions) [elements addObject:pad.buttonOptions];
    if (pad.buttonMenu) [elements addObject:pad.buttonMenu];
    NSDictionary<NSString *, GCControllerButtonInput *> *physical = controller.physicalInputProfile.buttons;
    for (NSString *name in @[GCInputButtonHome, GCInputButtonShare, GCInputButtonOptions, GCInputButtonMenu]) {
        GCControllerButtonInput *button = physical[name];
        if (button) [elements addObject:button];
    }
    // Set again when already set, through Enabled: if iOS passes the request on only when it changes, the same value
    // set again does not reach it.
    for (GCControllerElement *element in elements) {
        if (element.preferredSystemGestureState == GCSystemGestureStateDisabled)
            element.preferredSystemGestureState = GCSystemGestureStateEnabled;
        element.preferredSystemGestureState = GCSystemGestureStateDisabled;
    }
}

static void watch(GCController *controller) {
    GCExtendedGamepad *pad = controller.extendedGamepad;
    if (!pad) return;
    controller.handlerQueue = dispatch_get_main_queue();
    refuse_system_gestures(controller);
    for (NSNumber *delay in @[@0.5, @2.0]) {
        __weak GCController *weak = controller;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay.doubleValue * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            GCController *again = weak;
            if (again) refuse_system_gestures(again);
        });
    }
    if (active_pad && active_pad != pad) release_on_main();
    active_pad = pad;
    rumble_use(controller);
    uint8_t init_rt = (uint8_t)(pad.rightTrigger.value * 255);
    uint8_t init_lt = (uint8_t)(pad.leftTrigger.value * 255);
    rt_rest = init_rt < 120 ? init_rt : 0;
    lt_rest = init_lt < 120 ? init_lt : 0;
    connected_at = CACurrentMediaTime();
    fprintf(stderr, "gamepad: connected \"%s\" (%s) pad=%s (init rt=%u lt=%u), %s\n",
            controller.vendorName.UTF8String ?: "?", controller.productCategory.UTF8String ?: "?",
            NSStringFromClass(pad.class).UTF8String ?: "?", init_rt, init_lt, since().UTF8String);
    pad.valueChangedHandler = ^(GCExtendedGamepad *changed, GCControllerElement *element) {
        on_main(^{
            forward(changed);
            if (pad_listener) pad_listener(changed, element);
        });
    };
    update_watch_timer();
    forward(pad);
}

void pinguin_gamepad_start(void) {
    static BOOL started;
    if (started) return;
    started = YES;
    rumble_queue = dispatch_queue_create("pinguin.rumble", DISPATCH_QUEUE_SERIAL);
    pinguin_native_set_rumble_sink(rumble_from_guest, NULL);
    [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidConnectNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) { watch(note.object); }];
    [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidBecomeCurrentNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
        GCController *c = note.object;
        refuse_system_gestures(c);
        fprintf(stderr, "gamepad: \"%s\" became the current controller: the Home, Share and Menu buttons asked of iOS "
                "again, %s\n", c.vendorName.UTF8String ?: "?", since().UTF8String);
    }];
    // Made active, the app's and its scene's: what is asked of iOS then is what it kept on build 179.
    for (NSNotificationName name in @[UIApplicationDidBecomeActiveNotification, UISceneDidActivateNotification,
                                      UISceneWillEnterForegroundNotification]) {
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
                                                    usingBlock:^(NSNotification *note) {
            if (![note.name isEqualToString:UISceneWillEnterForegroundNotification]) activated_at = CACurrentMediaTime();
            for (GCController *controller in GCController.controllers) refuse_system_gestures(controller);
            fprintf(stderr, "gamepad: %s: the Home, Share and Menu buttons asked of iOS again, %s\n",
                    note.name.UTF8String, since().UTF8String);
        }];
    }
    [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidDisconnectNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
        GCController *c = note.object;
        fprintf(stderr, "gamepad: disconnected \"%s\"\n", c.vendorName.UTF8String ?: "?");
        release_on_main();
        if (c.extendedGamepad == active_pad) {
            active_pad = nil;
            rumble_use(nil);
            for (GCController *other in GCController.controllers) {
                if (other != c && other.extendedGamepad) { watch(other); break; }
            }
            update_watch_timer();
        }
    }];
    for (GCController *controller in GCController.controllers) watch(controller);
}
