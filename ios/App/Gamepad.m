// Forwards an iOS game controller (Xbox, PlayStation, MFi) to the guest's virtual Xbox 360 controller, which the
// engine serves at /dev/input/event0. Linux points Y down, iOS up.
//
// While no guest program reads that controller (a game without controller support, such as Minecraft Java, or a
// desktop program), the controller drives the X session's keyboard and mouse instead, with a usual keyboard-and-mouse
// layout for a controller: left stick W/A/S/D, right stick moves the mouse (by amounts, so games that capture the pointer can be
// looked around in), right trigger left click, left trigger right click, bumpers the wheel, A space, B left shift,
// X e, Y q, Start Escape, Back Tab, left stick click left control, right stick click middle button, d-pad arrows. A
// front end with its own layouts uses the same engine calls (include/mdnative.h).
#import <GameController/GameController.h>
#import "Gamepad.h"
#include "mdnative.h"
#include <math.h>

enum { KEY, BUTTON, WHEEL };
typedef struct {
    int kind;
    uint32_t code;  // keysym, or button number
    bool down;
} Output;

enum { UP, DOWN, LEFT, RIGHT, JUMP, SNEAK, USE, DROP, MENU, LIST, SPRINT, MIDDLE, PRIMARY, SECONDARY, WHEEL_UP,
       WHEEL_DOWN, ARROW_UP, ARROW_DOWN, ARROW_LEFT, ARROW_RIGHT, OUTPUTS };
static Output outputs[OUTPUTS] = {
    [UP] = {KEY, 'w'}, [DOWN] = {KEY, 's'}, [LEFT] = {KEY, 'a'}, [RIGHT] = {KEY, 'd'},
    [JUMP] = {KEY, ' '}, [SNEAK] = {KEY, 0xffe1 /* Shift_L */}, [USE] = {KEY, 'e'}, [DROP] = {KEY, 'q'},
    [MENU] = {KEY, 0xff1b /* Escape */}, [LIST] = {KEY, 0xff09 /* Tab */}, [SPRINT] = {KEY, 0xffe3 /* Control_L */},
    [MIDDLE] = {BUTTON, 2}, [PRIMARY] = {BUTTON, 1}, [SECONDARY] = {BUTTON, 3}, [WHEEL_UP] = {WHEEL, 4},
    [WHEEL_DOWN] = {WHEEL, 5}, [ARROW_UP] = {KEY, 0xff52}, [ARROW_DOWN] = {KEY, 0xff54}, [ARROW_LEFT] = {KEY, 0xff51},
    [ARROW_RIGHT] = {KEY, 0xff53}};

static bool mapping;                  // the controller is the keyboard and mouse now
static double look_x, look_y;         // right stick, -1 to 1, Linux directions
static double carry_x, carry_y;       // fractions of a pixel not yet sent
static dispatch_source_t look_timer;  // moves the pointer while the right stick is off centre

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
    look_x = look_y = 0;
}

// A stick direction: on past 0.5 of the way, off again below 0.35, so it does not flicker at the edge.
static bool past(bool now, double value) { return now ? value > 0.35 : value > 0.5; }

static double shaped(double v) {
    double dead = 0.12, a = fabs(v);
    if (a < dead) return 0;
    a = (a - dead) / (1 - dead);
    return copysign(a * a, v);  // fine aim near the centre, fast turns at the edge
}

static void look_tick(void) {
    enum { RATE = 120 };              // updates a second
    const double full_speed = 1400;  // pixels a second with the stick all the way over
    carry_x += shaped(look_x) * full_speed / RATE;
    carry_y += shaped(look_y) * full_speed / RATE;
    int dx = (int)carry_x, dy = (int)carry_y;
    carry_x -= dx;
    carry_y -= dy;
    md_native_x11_motion(dx, dy);
}

static void update_look(void) {
    bool moving = mapping && (shaped(look_x) != 0 || shaped(look_y) != 0);
    if (moving && !look_timer) {
        look_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(look_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 120, NSEC_PER_SEC / 1000);
        dispatch_source_set_event_handler(look_timer, ^{ look_tick(); });
        dispatch_resume(look_timer);
    } else if (!moving && look_timer) {
        dispatch_source_cancel(look_timer);
        look_timer = nil;
        carry_x = carry_y = 0;
    }
}

static void map_to_keyboard_and_mouse(const md_native_gamepad *s) {
    double lx = s->lx / 32767.0, ly = s->ly / 32767.0;
    set_output(UP, past(outputs[UP].down, -ly));
    set_output(DOWN, past(outputs[DOWN].down, ly));
    set_output(LEFT, past(outputs[LEFT].down, -lx));
    set_output(RIGHT, past(outputs[RIGHT].down, lx));
    set_output(JUMP, s->buttons & MD_PAD_A);
    set_output(SNEAK, s->buttons & MD_PAD_B);
    set_output(USE, s->buttons & MD_PAD_X);
    set_output(DROP, s->buttons & MD_PAD_Y);
    set_output(MENU, s->buttons & MD_PAD_START);
    set_output(LIST, s->buttons & MD_PAD_BACK);
    set_output(SPRINT, s->buttons & MD_PAD_LS);
    set_output(MIDDLE, s->buttons & MD_PAD_RS);
    set_output(PRIMARY, s->rt > 77);
    set_output(SECONDARY, s->lt > 77);
    set_output(WHEEL_UP, s->buttons & MD_PAD_LB);
    set_output(WHEEL_DOWN, s->buttons & MD_PAD_RB);
    set_output(ARROW_UP, s->hat_y < 0);
    set_output(ARROW_DOWN, s->hat_y > 0);
    set_output(ARROW_LEFT, s->hat_x < 0);
    set_output(ARROW_RIGHT, s->hat_x > 0);
    look_x = s->rx / 32767.0;
    look_y = s->ry / 32767.0;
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
    bool wanted = md_native_gamepad_readers() == 0;
    if (mapping && !wanted) release_all();
    mapping = wanted;
    if (mapping) map_to_keyboard_and_mouse(&state);
    update_look();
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
        release_all();
        update_look();
    }];
    for (GCController *controller in GCController.controllers) watch(controller);
}
