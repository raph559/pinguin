// Forwards an iOS game controller (Xbox, PlayStation, MFi) to the guest's virtual Xbox 360 controller, which the
// engine serves at /dev/input/event0. Linux points Y down, iOS up.
#import <GameController/GameController.h>
#import "Gamepad.h"
#include "mdnative.h"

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
    md_native_set_gamepad(&state);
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
    }];
    for (GCController *controller in GCController.controllers) watch(controller);
}
