// Forwards an iOS game controller (Xbox, PlayStation, MFi) to the guest's virtual Xbox 360 controller, which the
// engine serves at /dev/input/event0. Linux points Y down, iOS up.
//
// While no guest program reads that controller (a game without controller support, such as Minecraft Java, or a
// desktop program), the controller drives the X session's keyboard and mouse instead, in one of two layouts:
// - a program has captured the pointer (a game's mouse look): left stick W/A/S/D, right stick looks (mouse motion by
//   amounts), right trigger left click, left trigger right click, bumpers the wheel, A space, B left shift, X e, Y q,
//   Start Escape, Back Tab, left stick click left control, right stick click middle button, d-pad arrows;
// - the pointer is free (menus, desktop programs, which are used with the mouse): either stick moves the pointer,
//   A or the right trigger left click, X or the left trigger right click, B or Start Escape, Y Return, Back Tab,
//   bumpers the wheel, d-pad arrows.
// In both, a PlayStation controller's touchpad is a laptop's: a finger moving on it moves the pointer, pressing it
// clicks.
// A front end with its own layouts uses the same engine calls (include/mdnative.h).
#import <GameController/GameController.h>
#import "Gamepad.h"
#include "mdnative.h"
#include <math.h>
#include <stdatomic.h>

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

static bool mapping;                   // the controller is the keyboard and mouse now
static int layout_captured = 1;        // the layout in use: 1 for a captured pointer, 0 for a free one
static _Atomic int pointer_captured = 1;  // what the X server last said (-1 unknown counts as captured)
static md_native_gamepad last;         // the controller's last state
static double move_x, move_y, speed;   // pointer motion: stick values (-1 to 1) and pixels a second at full tilt
static double carry_x, carry_y;        // fractions of a pixel not yet sent
static dispatch_source_t move_timer;   // moves the pointer while a stick that moves it is off centre
static uint64_t last_probe_ns;
static bool touch_click;               // the touchpad is pressed
static float touch_x, touch_y;         // where the finger was, -1 to 1
static bool touching;                  // a finger was on the touchpad at the last report
static atomic_bool probing;

static void set_output(int which, bool down) {
    Output *o = &outputs[which];
    if (o->down == down) return;
    o->down = down;
    if (o->kind == KEY) md_native_x11_key(o->code, down);
    else if (o->kind == BUTTON) md_native_x11_button((int)o->code, down);
    else if (down) {  // a wheel step per press
        md_native_x11_button((int)o->code, 1);
        md_native_x11_button((int)o->code, 0);
    }
}

static void release_all(void) {
    for (int i = 0; i < OUTPUTS; i++) set_output(i, false);
    move_x = move_y = 0;
}

// A stick direction: on past 0.5 of the way, off again below 0.35, so it does not flicker at the edge.
static bool past(bool now, double value) { return now ? value > 0.35 : value > 0.5; }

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
    md_native_x11_motion(dx, dy);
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

static void map_captured(const md_native_gamepad *s, bool want[OUTPUTS]) {
    double lx = s->lx / 32767.0, ly = s->ly / 32767.0;
    want[K_W] = past(outputs[K_W].down, -ly);
    want[K_S] = past(outputs[K_S].down, ly);
    want[K_A] = past(outputs[K_A].down, -lx);
    want[K_D] = past(outputs[K_D].down, lx);
    want[K_SPACE] = s->buttons & MD_PAD_A;
    want[K_SHIFT] = s->buttons & MD_PAD_B;
    want[K_E] = s->buttons & MD_PAD_X;
    want[K_Q] = s->buttons & MD_PAD_Y;
    want[K_ESCAPE] = s->buttons & MD_PAD_START;
    want[K_TAB] = s->buttons & MD_PAD_BACK;
    want[K_CONTROL] = s->buttons & MD_PAD_LS;
    want[B_MIDDLE] = s->buttons & MD_PAD_RS;
    want[B_LEFT] = s->rt > 77;
    want[B_RIGHT] = s->lt > 77;
    move_x = s->rx / 32767.0;
    move_y = s->ry / 32767.0;
    speed = 1400;  // a quick turn with the stick all the way over
}

static void map_free(const md_native_gamepad *s, bool want[OUTPUTS]) {
    want[B_LEFT] = (s->buttons & MD_PAD_A) || s->rt > 77;
    want[B_RIGHT] = (s->buttons & MD_PAD_X) || s->lt > 77;
    want[K_ESCAPE] = s->buttons & (MD_PAD_B | MD_PAD_START);
    want[K_RETURN] = s->buttons & MD_PAD_Y;
    want[K_TAB] = s->buttons & MD_PAD_BACK;
    want[B_MIDDLE] = s->buttons & MD_PAD_RS;
    // Whichever stick is tilted further moves the pointer.
    bool left = hypot(s->lx, s->ly) >= hypot(s->rx, s->ry);
    move_x = (left ? s->lx : s->rx) / 32767.0;
    move_y = (left ? s->ly : s->ry) / 32767.0;
    speed = 900;  // across the screen in about a second
}

static void apply(void) {
    bool want[OUTPUTS] = {false};
    if (mapping) {
        if (layout_captured) map_captured(&last, want);
        else map_free(&last, want);
        want[B_LEFT] |= touch_click;
        want[WHEEL_UP] = last.buttons & MD_PAD_LB;
        want[WHEEL_DOWN] = last.buttons & MD_PAD_RB;
        want[K_UP] = last.hat_y < 0;
        want[K_DOWN] = last.hat_y > 0;
        want[K_LEFT] = last.hat_x < 0;
        want[K_RIGHT] = last.hat_x > 0;
    } else {
        move_x = move_y = 0;
    }
    for (int i = 0; i < OUTPUTS; i++) set_output(i, want[i]);
    update_motion();
}

// Asks the X server, off the main thread and at most four times a second while the controller is used, whether a
// program holds the pointer; a change of layout lets go of everything the other one held.
static void probe_pointer(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last_probe_ns < 250000000ull || atomic_exchange(&probing, true)) return;
    last_probe_ns = now;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int captured = md_native_x11_pointer_captured() != 0;
        atomic_store(&pointer_captured, captured);
        atomic_store(&probing, false);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!mapping || captured == layout_captured) return;
            release_all();
            layout_captured = captured;
            apply();
        });
    });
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
        md_native_x11_motion(dx, dy);
    }
    touch_x = x;
    touch_y = y;
    touching = now;
}

static void forward(GCExtendedGamepad *pad) {
    md_native_gamepad state = {0};
    struct { GCControllerButtonInput *button; uint32_t bit; } buttons[] = {
        {pad.buttonA, MD_PAD_A}, {pad.buttonB, MD_PAD_B}, {pad.buttonX, MD_PAD_X}, {pad.buttonY, MD_PAD_Y},
        {pad.leftShoulder, MD_PAD_LB}, {pad.rightShoulder, MD_PAD_RB}, {pad.buttonOptions, MD_PAD_BACK},
        {pad.buttonMenu, MD_PAD_START}, {pad.buttonHome, MD_PAD_GUIDE}, {pad.leftThumbstickButton, MD_PAD_LS},
        {pad.rightThumbstickButton, MD_PAD_RS}};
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
    md_native_set_gamepad(&state);  // also notices programs that stopped reading it
    last = state;
    follow_touchpad(pad);
    bool wanted = md_native_gamepad_readers() == 0;
    if (mapping && !wanted) release_all();
    mapping = wanted;
    if (mapping) {
        probe_pointer();
        int captured = atomic_load(&pointer_captured);
        if (captured != layout_captured) {
            release_all();
            layout_captured = captured;
        }
    }
    apply();
}

static void watch(GCController *controller) {
    GCExtendedGamepad *pad = controller.extendedGamepad;
    if (!pad) return;
    pad.valueChangedHandler = ^(GCExtendedGamepad *changed, GCControllerElement *element) { forward(changed); };
    forward(pad);
}

void pinguin_gamepad_start(void) {
    static BOOL started;
    if (started) return;
    started = YES;
    [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidConnectNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) { watch(note.object); }];
    [NSNotificationCenter.defaultCenter addObserverForName:GCControllerDidDisconnectNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *note) {
        md_native_gamepad released = {0};
        md_native_set_gamepad(&released);
        last = released;
        release_all();
        update_motion();
    }];
    for (GCController *controller in GCController.controllers) watch(controller);
}
