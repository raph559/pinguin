// Pinguin's iOS test shell: runs the engine's self-test and its X11 sessions (Mines, GL gears) and shows the
// X server's screen through its RFB socket.
#import <UIKit/UIKit.h>
#import "PinguinEngine.h"
#include "RFB.h"

// The X server's screen. Touches become pointer events, typed text becomes key events.
@interface Screen : UIImageView <UIKeyInput>
@property(nonatomic) MDRFB *rfb;
@property(nonatomic, strong) dispatch_queue_t input;
@property(nonatomic, copy) void (^log)(NSString *line);
@end

@implementation Screen {
    uint8_t _buttons;
    unsigned _logged;
}
- (BOOL)canBecomeFirstResponder { return YES; }
- (BOOL)hasText { return YES; }
- (void)press:(uint32_t)keysym {
    MDRFB *rfb = self.rfb;
    if (!rfb) return;
    dispatch_async(self.input, ^{ md_rfb_key(rfb, keysym, 1); md_rfb_key(rfb, keysym, 0); });
}
- (void)deleteBackward { [self press:0xff08]; }
- (void)insertText:(NSString *)text {
    NSData *data = [text dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    const uint32_t *chars = data.bytes;
    for (NSUInteger i = 0; i < data.length / 4; i++) {
        uint32_t c = chars[i];
        [self press:c == '\n' || c == '\r' ? 0xff0d : c <= 255 ? c : 0x01000000 | c];
    }
}
- (void)sendTouch:(UITouch *)touch buttons:(uint8_t)buttons {
    MDRFB *rfb = self.rfb;
    if (!self.image || !rfb) return;
    CGSize size = self.image.size;
    CGFloat scale = MIN(self.bounds.size.width / size.width, self.bounds.size.height / size.height);
    if (scale <= 0) return;
    CGPoint p = [touch locationInView:self];
    CGFloat x = (p.x - (self.bounds.size.width - size.width * scale) / 2) / scale;
    CGFloat y = (p.y - (self.bounds.size.height - size.height * scale) / 2) / scale;
    if (buttons && !_buttons && (x < 0 || x >= size.width || y < 0 || y >= size.height)) return;
    _buttons = buttons;
    uint16_t px = (uint16_t)MIN(MAX(x, 0), size.width - 1), py = (uint16_t)MIN(MAX(y, 0), size.height - 1);
    // The first presses and releases are logged, and every failed send, to tell lost input from a stuck server.
    BOOL edge = buttons != 1 || touch.phase == UITouchPhaseBegan;
    BOOL logThis = edge && _logged < 6;
    if (logThis) _logged++;
    void (^log)(NSString *) = self.log;
    dispatch_async(self.input, ^{
        int r = md_rfb_pointer(rfb, px, py, buttons);
        if ((logThis || r) && log) {
            NSString *line = [NSString stringWithFormat:@"MD NATIVE input: pointer %u,%u buttons %u -> %d", px, py, buttons, r];
            dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
        }
    });
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self sendTouch:touches.anyObject buttons:1]; }
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (_buttons) [self sendTouch:touches.anyObject buttons:_buttons];
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (_buttons) [self sendTouch:touches.anyObject buttons:0];
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touchesEnded:touches withEvent:event];
}
@end

@interface Home : UIViewController
@end

@implementation Home {
    PinguinEngine *_engine;
    Screen *_screen;
    UITextView *_log;
    NSMutableString *_text;
    NSArray<UIButton *> *_buttons;
    BOOL _sessionStarted;
}

static void receive_frame(void *context, unsigned width, unsigned height, const uint8_t *bgra) {
    Screen *screen = (__bridge Screen *)context;
    // A frame count every 5 seconds shows whether the X server keeps sending updates.
    static unsigned frames, reported;
    static double last;
    double now = CFAbsoluteTimeGetCurrent();
    frames++;
    if (frames == 1 || now - last >= 5) {
        NSString *line = [NSString stringWithFormat:@"MD NATIVE display: %u frames (%u since the last report), %ux%u",
                                                    frames, frames - reported, width, height];
        reported = frames;
        last = now;
        void (^log)(NSString *) = screen.log;
        if (log) dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
    }
    NSData *data = [NSData dataWithBytes:bgra length:(size_t)width * height * 4];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGImageRef image = CGImageCreate(width, height, 8, 32, width * 4, rgb,
                                     kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, provider, NULL, false,
                                     kCGRenderingIntentDefault);
    if (image) {
        UIImage *frame = [UIImage imageWithCGImage:image];
        // Waiting for the main queue keeps frames from piling up while the view is suspended.
        dispatch_sync(dispatch_get_main_queue(), ^{ screen.image = frame; });
        CGImageRelease(image);
    }
    CGColorSpaceRelease(rgb);
    CGDataProviderRelease(provider);
}

- (UIButton *)button:(NSString *)title action:(SEL)action {
    UIButtonConfiguration *config = [UIButtonConfiguration filledButtonConfiguration];
    config.title = title;
    UIButton *button = [UIButton buttonWithConfiguration:config primaryAction:nil];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Pinguin";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    _engine = [PinguinEngine new];
    _text = [NSMutableString string];

    NSArray<UIButton *> *tests = @[[self button:@"Self-test" action:@selector(selfTest)],
                                   [self button:@"Mines" action:@selector(mines)],
                                   [self button:@"GL gears" action:@selector(gears)],
                                   [self button:@"Desktop" action:@selector(desktop)]];
    NSArray<UIButton *> *steam = @[[self button:@"Install Steam" action:@selector(installSteam)],
                                   [self button:@"Steam" action:@selector(steam)]];
    _buttons = [tests arrayByAddingObjectsFromArray:steam];
    UIStackView *actions = [[UIStackView alloc] init];
    actions.axis = UILayoutConstraintAxisVertical;
    actions.spacing = 8;
    for (NSArray<UIButton *> *row in @[tests, steam]) {
        UIStackView *line = [[UIStackView alloc] initWithArrangedSubviews:row];
        line.axis = UILayoutConstraintAxisHorizontal;
        line.distribution = UIStackViewDistributionFillEqually;
        line.spacing = 8;
        [actions addArrangedSubview:line];
    }

    _screen = [Screen new];
    _screen.contentMode = UIViewContentModeScaleAspectFit;
    _screen.backgroundColor = UIColor.blackColor;
    _screen.userInteractionEnabled = YES;
    _screen.input = dispatch_queue_create("pinguin.input", DISPATCH_QUEUE_SERIAL);

    _log = [UITextView new];
    _log.editable = NO;
    _log.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
    _log.backgroundColor = UIColor.secondarySystemBackgroundColor;
    _log.layer.cornerRadius = 8;

    for (UIView *v in @[actions, _screen, _log]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [self.view addSubview:v];
    }
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [actions.topAnchor constraintEqualToAnchor:g.topAnchor constant:8],
        [actions.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
        [actions.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
        [_screen.topAnchor constraintEqualToAnchor:actions.bottomAnchor constant:8],
        [_screen.leadingAnchor constraintEqualToAnchor:g.leadingAnchor],
        [_screen.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
        [_screen.heightAnchor constraintEqualToAnchor:_screen.widthAnchor multiplier:480.0 / 854.0],
        [_log.topAnchor constraintEqualToAnchor:_screen.bottomAnchor constant:8],
        [_log.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:8],
        [_log.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-8],
        [_log.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-8],
    ]];
    NSBundle *bundle = NSBundle.mainBundle;
    [self append:[NSString stringWithFormat:@"Pinguin %@ (%@). Open it with Launch with JIT in LiveContainer.",
                                            [bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                            [bundle objectForInfoDictionaryKey:@"CFBundleVersion"]]];
}

- (void)append:(NSString *)line {
    [_text appendString:line];
    [_text appendString:@"\n"];
    if (_text.length > 200000) [_text deleteCharactersInRange:NSMakeRange(0, _text.length - 150000)];
    _log.text = _text;
    [_log scrollRangeToVisible:NSMakeRange(_text.length, 0)];
}

- (void)selfTest {
    [self disableButtons];
    __weak Home *weak = self;
    [_engine runSelfTestWithLine:^(NSString *line) { [weak append:line]; } done:^{ [weak enableButtons]; }];
}

// One thing at a time: a session runs until Stop, then anything can start again in the same launch.
- (void)disableButtons {
    for (UIButton *b in _buttons) b.enabled = NO;
}

- (void)enableButtons {
    for (UIButton *b in _buttons) b.enabled = YES;
}

- (void)stop {
    self.navigationItem.leftBarButtonItems = nil;
    self.navigationItem.rightBarButtonItem = nil;
    [_screen resignFirstResponder];
    [self append:@"Stopping the session..."];
    __weak Home *weak = self;
    [_engine stopWithDone:^{
        Home *view = weak;
        if (!view) return;
        view->_sessionStarted = NO;
        view->_screen.image = nil;
        [view enableButtons];
    }];
}

- (void)startSession:(int)kind {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    _sessionStarted = YES;
    [self disableButtons];
    // Stop and Dump are there from the start, so a session that never shows its screen can still be ended.
    self.navigationItem.leftBarButtonItems = @[
        [[UIBarButtonItem alloc] initWithTitle:@"Stop" style:UIBarButtonItemStyleDone target:self action:@selector(stop)],
        [[UIBarButtonItem alloc] initWithTitle:@"Dump" style:UIBarButtonItemStylePlain target:self action:@selector(dump)]];
    __weak Home *weak = self;
    void (^line)(NSString *) = ^(NSString *text) { [weak append:text]; };
    void (^attach)(int) = ^(int fd) { [weak attachScreen:fd]; };
    if (kind == 3) [_engine startSteamWithLine:line attach:attach];
    else if (kind == 2) [_engine startDesktopWithLine:line attach:attach];
    else if (kind == 1) [_engine startGearsWithLine:line attach:attach];
    else [_engine startMinesWithLine:line attach:attach];
}

- (void)mines { [self startSession:0]; }
- (void)gears { [self startSession:1]; }
- (void)desktop { [self startSession:2]; }

- (void)steam {
    if (![_engine steamInstalled]) { [self append:@"Steam is not installed yet: tap Install Steam first."]; return; }
    [self startSession:3];
}

// A download of about 650 MB: no guest code runs, so this needs no JIT (Steam then needs a launch with JIT).
- (void)installSteam {
    [self disableButtons];
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    [self append:@"Installing Steam (about 650 MB). Keep Pinguin open; the screen stays on."];
    __weak Home *weak = self;
    [_engine installSteamWithLine:^(NSString *text) { [weak append:text]; } done:^(NSString *error) {
        UIApplication.sharedApplication.idleTimerDisabled = NO;
        [weak append:error ? [@"Steam install failed: " stringByAppendingString:error]
                           : @"Steam is installed: tap Steam (Pinguin must have been opened with Launch with JIT)."];
        [weak enableButtons];
    }];
}

- (void)dump {
    [self append:@"MD NATIVE dumping guest processes"];
    [_engine dumpState];
}

- (void)toggleKeyboard {
    if (_screen.isFirstResponder) [_screen resignFirstResponder];
    else [_screen becomeFirstResponder];
}

- (void)attachScreen:(int)fd {
    MDRFB *rfb = md_rfb_new(fd);
    if (!rfb) { close(fd); [self append:@"MD NATIVE FAIL display: out of memory"]; return; }
    _screen.rfb = rfb;
    __weak Home *weakSelf = self;
    _screen.log = ^(NSString *line) {
        Home *strong = weakSelf;
        if (!strong) return;
        [strong append:line];
        [strong->_engine record:line];
    };
    // The keyboard only comes up on request: most sessions need only touches.
    self.navigationItem.rightBarButtonItem =
        [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"keyboard"] style:UIBarButtonItemStylePlain
                                        target:self action:@selector(toggleKeyboard)];
    Screen *screen = _screen;
    __weak Home *weak = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        char message[128] = "";
        md_rfb_run(rfb, receive_frame, (__bridge void *)screen, message, sizeof(message));
        NSString *line = [NSString stringWithFormat:@"MD NATIVE display closed: %s", message];
        // Input stops going to this connection before it is freed.
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (screen.rfb == rfb) screen.rfb = NULL;
            [weak append:line];
        });
        dispatch_async(screen.input, ^{ close(rfb->fd); md_rfb_free(rfb); });
    });
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:[Home new]];
    [self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class)); }
}
