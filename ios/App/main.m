// Pinguin's iOS test shell: runs the engine's self-test and its X11 sessions (Mines, GL gears) and shows the
// X server's screen (Screen.h, in ios/Engine).
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
// MetalFX brings in <simd/math.h>, whose type-generic `log(x)` macro would take the screen's `log` blocks' calls.
#undef log
#import <QuartzCore/QuartzCore.h>
#import "Bench.h"
#import "FrameGen.h"
#import "Gamepad.h"
#import "GPUPasses.h"
#import "KeepUp.h"
#import "PerformanceHUD.h"
#import "PinguinEngine.h"
#import "Screen.h"
#include "host_vk.h"
#include "mdnative.h"
#include "RFB.h"
#include <stdatomic.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static NSString *const FrameGenCheckedBuildKey = @"frameGenerationCheckedBuild";  // the last build checked at launch

@interface Home : UIViewController
@end

static NSString *const HUDEnabledKey = @"performanceHUDEnabled";
static NSString *const HUDMetricsKey = @"performanceHUDMetrics";
static const PerformanceHUDMetrics HUDDefaultMetrics =
    PerformanceHUDFPS | PerformanceHUDFrameInterval | PerformanceHUDMemory | PerformanceHUDMemoryGraph;

@implementation Home {
    PinguinEngine *_engine;
    Screen *_screen;
    UITextView *_log;
    NSMutableString *_text;
    NSArray<UIButton *> *_buttons;
    BOOL _sessionStarted;
    BOOL _logPending;
    NSTimer *_stall;  // watches for a screen that stops changing
    UIStackView *_actions;
    NSArray<NSLayoutConstraint *> *_normalLayout, *_fullLayout, *_rotatedLayout;
    UIButton *_keyboardButton, *_fullHUDButton;
    UIButton *_renderPicker, *_scalePicker, *_fpsPicker, *_frameGenPicker;  // the settings (updateSettings)
    NSArray<UIButton *> *_playButtons, *_testButtons;
    BOOL _actionsWide;  // the buttons are arranged for a wide view (arrangeActions:)
    UIBarButtonItem *_hudButton, *_keyboardItem;
    PerformanceHUD *_hud;
    BOOL _fullScreen, _rotatedScreen, _benchUsesPanel;
    Bench *_bench;  // the bench running, which sees every line of the session
    NSMutableArray<NSString *> *_benchPlan;
}

static _Atomic unsigned frames_received;

static void receive_frame(void *context, unsigned width, unsigned height, const uint8_t *bgra) {
    Screen *screen = (__bridge Screen *)context;
    static unsigned frames, shown, reported_frames, reported_shown;
    static double last;
    frames++;
    atomic_fetch_add(&frames_received, 1);
    // The RFB reader stays on one dispatch block until disconnect. Release its Metal drawables after each frame.
    @autoreleasepool {
        if ([screen showFrame:bgra width:width height:height]) shown++;
    }
    // Every 5 seconds: frames received from the X server and frames shown, per second.
    double now = CFAbsoluteTimeGetCurrent();
    if (frames == 1 || now - last >= 5) {
        double seconds = frames == 1 ? 1 : now - last;
        NSString *line = [NSString stringWithFormat:@"MD NATIVE display: %.1f frames/s received, %.1f shown, %ux%u "
                                                    @"(%u received, %u shown in all)",
                                                    (frames - reported_frames) / seconds, (shown - reported_shown) / seconds,
                                                    width, height, frames, shown];
        reported_frames = frames;
        reported_shown = shown;
        last = now;
        void (^log)(NSString *) = screen.log;
        if (log) dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
    }
}

// A small header over a group of buttons.
static UILabel *section_label(NSString *text) {
    UILabel *label = [UILabel new];
    label.text = text.uppercaseString;
    label.font = [UIFont systemFontOfSize:11 weight:UIFontWeightSemibold];
    label.textColor = UIColor.secondaryLabelColor;
    return label;
}

// Rows of `columns` views of one width; the last row is padded so its views keep that width.
static UIStackView *button_grid(NSArray<UIView *> *views, NSUInteger columns, CGFloat spacing) {
    UIStackView *rows = [UIStackView new];
    rows.axis = UILayoutConstraintAxisVertical;
    rows.spacing = spacing;
    for (NSUInteger i = 0; i < views.count; i += columns) {
        NSMutableArray<UIView *> *row = [[views subarrayWithRange:NSMakeRange(i, MIN(columns, views.count - i))] mutableCopy];
        while (row.count < columns) [row addObject:[UIView new]];
        UIStackView *line = [[UIStackView alloc] initWithArrangedSubviews:row];
        line.axis = UILayoutConstraintAxisHorizontal;
        line.distribution = UIStackViewDistributionFillEqually;
        line.spacing = spacing;
        [rows addArrangedSubview:line];
    }
    return rows;
}

static UIConfigurationTextAttributesTransformer font_transformer(UIFont *font) {
    return ^NSDictionary<NSAttributedStringKey, id> *(NSDictionary<NSAttributedStringKey, id> *attributes) {
        NSMutableDictionary<NSAttributedStringKey, id> *changed = [attributes mutableCopy];
        changed[NSFontAttributeName] = font;
        return changed;
    };
}

// A game or the bench: filled, with a symbol.
- (UIButton *)playButton:(NSString *)title image:(NSString *)symbol action:(SEL)action {
    UIButtonConfiguration *config = [UIButtonConfiguration filledButtonConfiguration];
    config.title = title;
    config.image = [UIImage systemImageNamed:symbol];
    config.imagePadding = 6;
    config.preferredSymbolConfigurationForImage = [UIImageSymbolConfiguration configurationWithPointSize:13];
    config.titleTextAttributesTransformer = font_transformer([UIFont systemFontOfSize:15 weight:UIFontWeightSemibold]);
    config.contentInsets = NSDirectionalEdgeInsetsMake(10, 6, 10, 6);
    UIButton *button = [UIButton buttonWithConfiguration:config primaryAction:nil];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

// A test: small and grey, four to a row.
- (UIButton *)testButton:(NSString *)title action:(SEL)action {
    UIButtonConfiguration *config = [UIButtonConfiguration grayButtonConfiguration];
    config.title = title;
    config.titleTextAttributesTransformer = font_transformer([UIFont systemFontOfSize:13 weight:UIFontWeightMedium]);
    if (@available(iOS 16.0, *)) config.titleLineBreakMode = NSLineBreakByTruncatingTail;
    config.contentInsets = NSDirectionalEdgeInsetsMake(7, 3, 7, 3);
    UIButton *button = [UIButton buttonWithConfiguration:config primaryAction:nil];
    button.titleLabel.adjustsFontSizeToFitWidth = YES;
    button.titleLabel.minimumScaleFactor = 0.8;
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

// A setting: its name and value (updateSettings), and a menu, built each time it opens, that sets it.
- (UIButton *)picker:(NSArray<UIMenuElement *> * (^)(void))items {
    UIButtonConfiguration *config = [UIButtonConfiguration tintedButtonConfiguration];
    config.image = [UIImage systemImageNamed:@"chevron.up.chevron.down"];
    config.imagePlacement = NSDirectionalRectEdgeTrailing;
    config.imagePadding = 4;
    config.preferredSymbolConfigurationForImage = [UIImageSymbolConfiguration configurationWithPointSize:10];
    config.titleAlignment = UIButtonConfigurationTitleAlignmentLeading;
    config.titleTextAttributesTransformer = font_transformer([UIFont systemFontOfSize:12 weight:UIFontWeightSemibold]);
    config.subtitleTextAttributesTransformer = font_transformer([UIFont systemFontOfSize:12 weight:UIFontWeightRegular]);
    if (@available(iOS 16.0, *)) {
        config.titleLineBreakMode = NSLineBreakByTruncatingTail;
        config.subtitleLineBreakMode = NSLineBreakByTruncatingTail;
    }
    config.contentInsets = NSDirectionalEdgeInsetsMake(7, 10, 7, 8);
    UIButton *button = [UIButton buttonWithConfiguration:config primaryAction:nil];
    button.contentHorizontalAlignment = UIControlContentHorizontalAlignmentFill;
    button.showsMenuAsPrimaryAction = YES;
    UIDeferredMenuElement *built = [UIDeferredMenuElement elementWithUncachedProvider:
        ^(void (^completion)(NSArray<UIMenuElement *> *)) { completion(items()); }];
    button.menu = [UIMenu menuWithChildren:@[built]];
    return button;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Pinguin";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    _engine = [PinguinEngine new];
    _text = [NSMutableString string];

    // The games, the tests in a grid, and the settings: each shows its value and its menu sets it.
    NSArray<UIButton *> *play = @[[self playButton:@"Minecraft" image:@"cube.fill" action:@selector(minecraft)],
                                  [self playButton:@"Steam" image:@"gamecontroller.fill" action:@selector(steam)],
                                  [self playButton:@"Bench" image:@"speedometer" action:@selector(bench)]];
    NSArray<UIButton *> *tests = @[[self testButton:@"Self-test" action:@selector(selfTest)],
                                   [self testButton:@"FEX test" action:@selector(fexTest)],
                                   [self testButton:@"Vulkan" action:@selector(vulkanTest)],
                                   [self testButton:@"OpenGL" action:@selector(openGL)],
                                   [self testButton:@"GL gears" action:@selector(gears)],
                                   [self testButton:@"Cube" action:@selector(cube)],
                                   [self testButton:@"x86 cube" action:@selector(x86Cube)],
                                   [self testButton:@"Mines" action:@selector(mines)],
                                   [self testButton:@"Java" action:@selector(java)],
                                   [self testButton:@"Godot game" action:@selector(godot)],
                                   [self testButton:@"Desktop" action:@selector(desktop)],
                                   [self testButton:@"Install Steam" action:@selector(installSteam)]];
    __weak Home *weakHome = self;
    _renderPicker = [self picker:^NSArray<UIMenuElement *> *{ return [weakHome renderItems] ?: @[]; }];
    _scalePicker = [self picker:^NSArray<UIMenuElement *> *{ return [weakHome scaleItems] ?: @[]; }];
    _fpsPicker = [self picker:^NSArray<UIMenuElement *> *{ return [weakHome fpsItems] ?: @[]; }];
    _frameGenPicker = [self picker:^NSArray<UIMenuElement *> *{ return [weakHome frameGenItems] ?: @[]; }];
    [self updateSettings];
    _buttons = [play arrayByAddingObjectsFromArray:tests];
    _playButtons = play;
    _testButtons = tests;
    UIStackView *actions = [[UIStackView alloc] init];
    actions.axis = UILayoutConstraintAxisVertical;
    actions.spacing = 6;
    _actions = actions;
    [self arrangeActions:NO];

    _screen = [Screen new];
    ScreenInstall(_screen);
    _screen.backgroundColor = UIColor.blackColor;
    _screen.userInteractionEnabled = YES;
    _screen.input = dispatch_queue_create("pinguin.input", DISPATCH_QUEUE_SERIAL);
    [NSUserDefaults.standardUserDefaults registerDefaults:@{HUDMetricsKey: @(HUDDefaultMetrics), FrameGenWideKey: @YES,
                                                            FrameGenHoldKey: @YES}];
    _hud = [[PerformanceHUD alloc] initWithSource:_screen];
    _hudButton = [[UIBarButtonItem alloc] initWithTitle:@"HUD" style:UIBarButtonItemStylePlain target:nil action:NULL];
    _hudButton.accessibilityLabel = @"Performance HUD settings";
    self.navigationItem.rightBarButtonItems = @[_hudButton];

    _log = [UITextView new];
    _log.editable = NO;
    _log.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
    _log.backgroundColor = UIColor.secondarySystemBackgroundColor;
    _log.layer.cornerRadius = 8;

    for (UIView *v in @[actions, _screen, _log, _hud]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [self.view addSubview:v];
    }
    // In landscape with a session running, the Linux screen takes the whole display; this button shows the keyboard.
    UIButtonConfiguration *keys = [UIButtonConfiguration grayButtonConfiguration];
    keys.image = [UIImage systemImageNamed:@"keyboard"];
    _keyboardButton = [UIButton buttonWithConfiguration:keys primaryAction:nil];
    [_keyboardButton addTarget:self action:@selector(fullScreenControl) forControlEvents:UIControlEventTouchUpInside];
    _keyboardButton.alpha = 0.6;
    _keyboardButton.hidden = YES;
    _keyboardButton.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_keyboardButton];
    UIButtonConfiguration *hudConfig = [UIButtonConfiguration grayButtonConfiguration];
    hudConfig.title = @"HUD";
    hudConfig.baseForegroundColor = UIColor.whiteColor;
    hudConfig.baseBackgroundColor = [UIColor colorWithWhite:0 alpha:0.80];
    _fullHUDButton = [UIButton buttonWithConfiguration:hudConfig primaryAction:nil];
    _fullHUDButton.showsMenuAsPrimaryAction = YES;
    _fullHUDButton.accessibilityLabel = @"Performance HUD settings";
    _fullHUDButton.hidden = YES;
    _fullHUDButton.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_fullHUDButton];
    [self updateHUDMenu];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(hudSceneActivated:)
                                                name:UISceneDidActivateNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(hudSceneDeactivated:)
                                                name:UISceneWillDeactivateNotification object:nil];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    NSLayoutConstraint *hudWidth = [_hud.widthAnchor constraintEqualToConstant:206];
    hudWidth.priority = UILayoutPriorityDefaultHigh;
    // The whole display, past the safe area: the X screen has the display's shape and size (2622x1206 on an iPhone
    // 16 Pro), and inside the safe area it was shown 2250 wide, smaller than it was drawn.
    UIView *all = self.view;
    _fullLayout = @[
        [_screen.topAnchor constraintEqualToAnchor:all.topAnchor],
        [_screen.leadingAnchor constraintEqualToAnchor:all.leadingAnchor],
        [_screen.trailingAnchor constraintEqualToAnchor:all.trailingAnchor],
        [_screen.bottomAnchor constraintEqualToAnchor:all.bottomAnchor],
        [_hud.topAnchor constraintEqualToAnchor:g.topAnchor constant:8],
    ];
    _rotatedLayout = @[
        [_screen.centerXAnchor constraintEqualToAnchor:all.centerXAnchor],
        [_screen.centerYAnchor constraintEqualToAnchor:all.centerYAnchor],
        [_screen.widthAnchor constraintEqualToAnchor:all.heightAnchor],
        [_screen.heightAnchor constraintEqualToAnchor:all.widthAnchor],
        [_hud.topAnchor constraintEqualToAnchor:g.topAnchor constant:8],
    ];
    [NSLayoutConstraint activateConstraints:@[
        [_keyboardButton.topAnchor constraintEqualToAnchor:g.topAnchor constant:4],
        [_keyboardButton.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-4],
        [_fullHUDButton.topAnchor constraintEqualToAnchor:g.topAnchor constant:4],
        [_fullHUDButton.trailingAnchor constraintEqualToAnchor:_keyboardButton.leadingAnchor constant:-6],
        [_fullHUDButton.heightAnchor constraintGreaterThanOrEqualToConstant:44],
        [_fullHUDButton.widthAnchor constraintGreaterThanOrEqualToConstant:44],
        [_hud.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:8],
        [_hud.trailingAnchor constraintLessThanOrEqualToAnchor:g.trailingAnchor constant:-8],
        hudWidth,
    ]];
    // The screen is 854x480's shape when there is room. On a wide display (an iPad in landscape) that is taller than
    // what the buttons and the log leave, and the broken constraint let the screen cover the buttons: it then gets
    // shorter instead (Screen letterboxes the X screen in it), and the log keeps a few lines.
    NSLayoutConstraint *shape = [_screen.heightAnchor constraintEqualToAnchor:_screen.widthAnchor multiplier:480.0 / 854.0];
    shape.priority = UILayoutPriorityDefaultHigh;
    _normalLayout = @[
        [actions.topAnchor constraintEqualToAnchor:g.topAnchor constant:8],
        [actions.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
        [actions.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
        [_screen.topAnchor constraintEqualToAnchor:actions.bottomAnchor constant:8],
        [_screen.leadingAnchor constraintEqualToAnchor:g.leadingAnchor],
        [_screen.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
        [_hud.topAnchor constraintEqualToAnchor:_screen.topAnchor constant:8],
        shape,
        [_screen.heightAnchor constraintLessThanOrEqualToAnchor:_screen.widthAnchor multiplier:480.0 / 854.0],
        [_log.heightAnchor constraintGreaterThanOrEqualToConstant:100],
        [_log.topAnchor constraintEqualToAnchor:_screen.bottomAnchor constant:8],
        [_log.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:8],
        [_log.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-8],
        [_log.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-8],
    ];
    [NSLayoutConstraint activateConstraints:_normalLayout];
    NSBundle *bundle = NSBundle.mainBundle;
    [self append:[NSString stringWithFormat:@"Pinguin %@ (%@). Open it with Launch with JIT in LiveContainer.",
                                            [bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                            [bundle objectForInfoDictionaryKey:@"CFBundleVersion"]]];
}

// ios/tools/device.py names a test to run as the app opens, so trying a build needs no taps here.
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    NSString *test = [_engine takeAutorun];
    if ([test isEqualToString:@"fextest"]) [self fexTest];
    else if ([test isEqualToString:@"selftest"]) [self selfTest];
    else if ([test isEqualToString:@"vktest"]) [self vulkanTest];
    else if ([test isEqualToString:@"vkcube"]) [self cube];
    else if ([test isEqualToString:@"x86cube"]) [self x86Cube];
    else if ([test isEqualToString:@"opengl"]) [self openGL];
    else if ([test isEqualToString:@"godot"]) [self godot];
    else if ([test isEqualToString:@"java"]) [self java];
    else if ([test isEqualToString:@"minecraft"]) [self minecraft];
    else if ([test isEqualToString:@"bench"]) [self bench];
    else if ([test isEqualToString:@"steam"]) [self steam];
    else if ([test isEqualToString:@"fgcheck"]) [self checkFrameGenerationForBuild:YES];
    if (!test) [self checkFrameGenerationForBuild:NO];
}

// The frame generator's check, aside on its own queue, at the first launch of each build (not under another test) and
// for device.py's fgcheck: on the newest saved game frame (Play-fg-*-1-before.png, else the bench's, else made-up
// blocks) at the size games draw at, so its tests run on this device without a bench (build 220: motion past build
// 219's reach). The report goes to the log here and to FrameGen-check.txt.
- (void)checkFrameGenerationForBuild:(BOOL)always {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSString *build = NSBundle.mainBundle.infoDictionary[@"CFBundleVersion"] ?: @"?";
    if (!always && [[defaults stringForKey:FrameGenCheckedBuildKey] isEqualToString:build]) return;
    [defaults setObject:build forKey:FrameGenCheckedBuildKey];
    NSURL *support = _engine.supportDirectory;
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *picture = nil;
    NSDate *newest = nil;
    for (NSString *name in [files contentsOfDirectoryAtPath:support.path error:nil]) {
        if (![name hasPrefix:@"Play-fg-"] || ![name hasSuffix:@"-1-before.png"]) continue;
        NSString *path = [support URLByAppendingPathComponent:name].path;
        NSDate *date = [files attributesOfItemAtPath:path error:nil].fileModificationDate;
        if (!picture || (date && newest && [date compare:newest] == NSOrderedDescending)) {
            picture = path;
            newest = date;
        }
    }
    NSString *world = [support URLByAppendingPathComponent:@"Bench-world-2.png"].path;
    if (!picture && [files fileExistsAtPath:world]) picture = world;
    CGSize pixels = UIScreen.mainScreen.nativeBounds.size;
    CGSize size = PinguinRenderSize(CGSizeMake(MAX(pixels.width, pixels.height), MIN(pixels.width, pixels.height)), 0);
    [self append:[NSString stringWithFormat:@"Checking frame generation at %.0fx%.0f (a few seconds)...", size.width,
                                            size.height]];
    __weak Home *weak = self;
    [_screen checkFrameGenerationAside:size picture:picture done:^(NSString *report, BOOL passed) {
        NSString *line = [NSString stringWithFormat:@"build %@ at %.0f (%@, %s): %@\n", build,
                                                    NSDate.date.timeIntervalSince1970,
                                                    always ? @"fgcheck" : @"first launch", passed ? "passed" : "failed",
                                                    report];
        [line writeToURL:[support URLByAppendingPathComponent:@"FrameGen-check.txt"] atomically:YES
                encoding:NSUTF8StringEncoding error:nil];
        [weak append:report];
    }];
}

// The home screen's buttons: in a tall view, under headers, tests four to a row and settings two; in a wide one (a
// phone in landscape, which leaves the screen and the log little height otherwise), without headers, tests six to a
// row and settings four.
- (void)arrangeActions:(BOOL)wide {
    _actionsWide = wide;
    for (UIView *view in _actions.arrangedSubviews) {
        [_actions removeArrangedSubview:view];
        [view removeFromSuperview];
    }
    NSArray<UIView *> *settings = @[_renderPicker, _scalePicker, _fpsPicker, _frameGenPicker];
    NSArray<NSArray *> *groups = @[@[@"Play", _playButtons, @3, @3], @[@"Tests", _testButtons, @4, @6],
                                   @[@"Settings", settings, @2, @4]];
    for (NSArray *group in groups) {
        if (!wide) [_actions addArrangedSubview:section_label(group[0])];
        [_actions addArrangedSubview:button_grid(group[1], [group[wide ? 3 : 2] unsignedIntegerValue], 6)];
        if (group != groups.lastObject) [_actions setCustomSpacing:wide ? 8 : 12 afterView:_actions.arrangedSubviews.lastObject];
    }
}

- (void)viewWillLayoutSubviews {
    [super viewWillLayoutSubviews];
    BOOL landscape = self.view.bounds.size.width > self.view.bounds.size.height;
    if (landscape != _actionsWide) [self arrangeActions:landscape];
    BOOL full = _sessionStarted && _screen.rfb && (landscape || _benchUsesPanel);
    BOOL rotated = full && !landscape;
    if (full == _fullScreen && rotated == _rotatedScreen) return;
    [NSLayoutConstraint deactivateConstraints:_rotatedScreen ? _rotatedLayout : _fullScreen ? _fullLayout : _normalLayout];
    _fullScreen = full;
    _rotatedScreen = rotated;
    _screen.transform = rotated ? CGAffineTransformMakeRotation(M_PI_2) : CGAffineTransformIdentity;
    [NSLayoutConstraint activateConstraints:rotated ? _rotatedLayout : full ? _fullLayout : _normalLayout];
    _actions.hidden = _log.hidden = full;
    _keyboardButton.hidden = !full;
    UIButtonConfiguration *control = _keyboardButton.configuration;
    control.image = [UIImage systemImageNamed:_bench ? @"stop.fill" : @"keyboard"];
    _keyboardButton.configuration = control;
    _keyboardButton.accessibilityLabel = _bench ? @"Stop benchmark" : @"Keyboard";
    _fullHUDButton.hidden = !full || _bench != nil;
    self.view.backgroundColor = full ? UIColor.blackColor : UIColor.systemBackgroundColor;
    [self.navigationController setNavigationBarHidden:full animated:NO];
    [self setNeedsStatusBarAppearanceUpdate];
    [self setNeedsUpdateOfHomeIndicatorAutoHidden];
}

- (BOOL)prefersStatusBarHidden { return _fullScreen; }
- (BOOL)prefersHomeIndicatorAutoHidden { return _fullScreen; }

- (void)updateHUDMenu {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    BOOL enabled = [defaults boolForKey:HUDEnabledKey];
    PerformanceHUDMetrics metrics = [defaults integerForKey:HUDMetricsKey];
    __weak Home *weak = self;
    UIAction *toggle = [UIAction actionWithTitle:@"Show in game" image:nil identifier:nil handler:^(UIAction *action) {
        [defaults setBool:![defaults boolForKey:HUDEnabledKey] forKey:HUDEnabledKey];
        [weak updateHUDMenu];
        [weak updateHUDVisibility];
    }];
    toggle.state = enabled ? UIMenuElementStateOn : UIMenuElementStateOff;
    // While frames are generated (the Frame gen button): the preset that makes them, at once, or none (the game's
    // frames alone, the game paced to the rate shown, as without frame generation). A preset chosen here is also the
    // next sessions'.
    Screen *screen = _screen;
    // Input lag (build 255): where the game waits for its turn, from the next game started, and the screen's queue,
    // at once; both saved for the next sessions.
    UIAction *lowLag = [UIAction actionWithTitle:@"Low input lag" image:nil identifier:nil handler:^(UIAction *action) {
        [defaults setBool:!PinguinLowInputLag() forKey:PinguinLowInputLagKey];
        [weak updateHUDMenu];
    }];
    lowLag.subtitle = @"The game waits for its turn before it reads input, not after. From the next game started";
    lowLag.state = PinguinLowInputLag() ? UIMenuElementStateOn : UIMenuElementStateOff;
    UIAction *shortQueue = [UIAction actionWithTitle:@"Short screen queue" image:nil identifier:nil
                                             handler:^(UIAction *action) {
        BOOL on = !PinguinShortScreenQueue();
        [defaults setBool:on forKey:PinguinShortScreenQueueKey];
        [screen useShortQueue:on];
        [weak updateHUDMenu];
    }];
    shortQueue.subtitle = @"At most one frame waits for the screen ahead of the game's next";
    shortQueue.state = PinguinShortScreenQueue() ? UIMenuElementStateOn : UIMenuElementStateOff;
    UIMenu *lag = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                               children:@[lowLag, shortQueue]];
    NSMutableArray<UIMenuElement *> *presets = [NSMutableArray array];
    // The generator's wide search and hold (build 220), at once and for the next sessions; first, to be seen.
    NSMutableArray<UIAction *> *switches = [NSMutableArray array];
    for (int i = 0; i < 2; i++) {
        NSString *key = i ? FrameGenHoldKey : FrameGenWideKey;
        UIAction *item = [UIAction actionWithTitle:i ? @"Hold when lost" : @"Wide search" image:nil identifier:nil
                                           handler:^(UIAction *action) {
            [defaults setBool:![defaults boolForKey:key] forKey:key];
            [screen useWideSearch:[defaults boolForKey:FrameGenWideKey] hold:[defaults boolForKey:FrameGenHoldKey]];
            [weak updateHUDMenu];
        }];
        item.subtitle = i ? @"The game's frame where the motion cannot be followed, not a scrambled one"
                          : @"Follows up to 256 px between game frames, not 128: fast turns";
        item.state = [defaults boolForKey:key] ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (!screen.generating) item.attributes = UIMenuElementAttributesDisabled;
        [switches addObject:item];
    }
    [presets addObject:[UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                                    children:switches]];
    for (int mode = 0; mode < GenerationModes; mode++) {
        UIAction *preset = [UIAction actionWithTitle:GenerationTitles[mode] image:nil identifier:nil
                                             handler:^(UIAction *action) {
            screen.shownGeneration = mode;
            if (mode != GenerationOff) [defaults setInteger:mode forKey:PinguinFrameGenerationPresetKey];
            [weak updateHUDMenu];
            [weak updateSettings];
        }];
        preset.state = screen.generating && screen.shownGeneration == mode ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (!screen.generating) preset.attributes = UIMenuElementAttributesDisabled;
        [presets addObject:preset];
    }
    // The multiplier, at once (the game's rate changes with it), and the next sessions'; not one that would leave the
    // game under 10 frames a second (x4 for 30 shown). Shown only while frames are made (not Off).
    NSInteger fastest = UIScreen.mainScreen.maximumFramesPerSecond, shown = PinguinShownRate();
    NSMutableArray<UIAction *> *multipliers = [NSMutableArray array];
    static const int MultiplierChoices[] = {2, 3, 4, 0};
    for (int i = 0; i < 4; i++) {
        int multiplier = MultiplierChoices[i];
        NSString *title = multiplier ? [NSString stringWithFormat:@"x%d", multiplier]
                        : screen.generating && screen.multiplier == 0 ? [NSString stringWithFormat:@"Auto (now x%d)", screen.factor]
                                                                      : @"Auto";
        UIAction *choice = [UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction *action) {
            [defaults setInteger:multiplier forKey:PinguinFrameGenerationMultiplierKey];
            [screen useMultiplier:multiplier];
            [weak updateHUDMenu];
            [weak updateSettings];
        }];
        choice.state = screen.generating && screen.multiplier == multiplier ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (!screen.generating || (multiplier && PinguinFactor(shown, multiplier) < multiplier))
            choice.attributes = UIMenuElementAttributesDisabled;
        [multipliers addObject:choice];
    }
    if (screen.generating && screen.shownGeneration != GenerationOff) {
        [presets addObject:[UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                                        children:multipliers]];
    }
    // The frames a second to show, at once (the game's rate changes with it), and the next sessions' (the FPS button).
    NSMutableArray<UIAction *> *rates = [NSMutableArray array];
    for (NSNumber *choice in @[@0, @80, @60]) {
        NSInteger cap = choice.integerValue, rate = cap ?: fastest;
        if (rate > fastest) continue;
        UIAction *item = [UIAction actionWithTitle:[NSString stringWithFormat:@"%ld shown a second", (long)rate] image:nil
                                        identifier:nil handler:^(UIAction *action) {
            [defaults setInteger:cap forKey:@"maxFps"];
            [screen useShownRate:rate];
            [weak updateHUDMenu];
            [weak updateSettings];
        }];
        item.state = screen.generating && shown == rate ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (!screen.generating) item.attributes = UIMenuElementAttributesDisabled;
        [rates addObject:item];
    }
    [presets addObject:[UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                                    children:rates]];
    UIMenu *made = [UIMenu menuWithTitle:@"Made frames" children:presets];
    // How a frame rendered smaller than the screen is enlarged (the Scale button), at once and for the next sessions.
    NSInteger upscaler = [defaults integerForKey:@"upscaler"];
    if (upscaler < 0 || upscaler >= Upscalers) upscaler = UpscalerMetalFX;
    NSMutableArray<UIAction *> *scales = [NSMutableArray array];
    for (int i = 0; i < Upscalers; i++) {
        UIAction *item = [UIAction actionWithTitle:ScaleNames[i] image:nil identifier:nil handler:^(UIAction *action) {
            [defaults setInteger:i forKey:@"upscaler"];
            [screen useUpscaler:i];
            [weak updateHUDMenu];
            [weak updateSettings];
        }];
        item.subtitle = ScaleNotes[i];
        item.state = upscaler == i ? UIMenuElementStateOn : UIMenuElementStateOff;
        [scales addObject:item];
    }
    UIMenu *scale = [UIMenu menuWithTitle:@"Scale" children:scales];
    scale.subtitle = ScaleNames[upscaler];
    static NSString *const titles[] = {
        @"Displayed FPS", @"Frame interval", @"Frame interval graph (30 s)", @"Process RAM",
        @"RAM graph (30 s)", @"RAM headroom", @"GPU busy time per displayed frame", @"Thermal state",
    };
    static const PerformanceHUDMetrics flags[] = {
        PerformanceHUDFPS, PerformanceHUDFrameInterval, PerformanceHUDFrameGraph, PerformanceHUDMemory,
        PerformanceHUDMemoryGraph, PerformanceHUDMemoryHeadroom, PerformanceHUDGPU, PerformanceHUDThermal,
    };
    NSMutableArray<UIAction *> *metricActions = [NSMutableArray array];
    for (NSUInteger index = 0; index < sizeof(flags) / sizeof(*flags); index++) {
        PerformanceHUDMetrics flag = flags[index];
        UIAction *metric = [UIAction actionWithTitle:titles[index] image:nil identifier:nil handler:^(UIAction *action) {
            [defaults setInteger:[defaults integerForKey:HUDMetricsKey] ^ flag forKey:HUDMetricsKey];
            [weak updateHUDMenu];
            [weak updateHUDVisibility];
        }];
        metric.state = metrics & flag ? UIMenuElementStateOn : UIMenuElementStateOff;
        [metricActions addObject:metric];
    }
    UIMenu *choices = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                                  children:metricActions];
    UIMenu *render = [UIMenu menuWithTitle:@"Render" image:nil identifier:nil options:0 children:[self renderItems]];
    // Minecraft's maximum JVM heap (build 257/258), read when Minecraft starts.
    NSInteger chosenRAM = [defaults integerForKey:PinguinMinecraftMemoryMBKey];
    NSInteger defaultRAM = PinguinMinecraftDefaultMemoryMB();
    NSInteger jetsamRAM = PinguinMinecraftMaxMemoryMB();
    NSInteger comfortableRAM = MAX(jetsamRAM - 1536, 1024);
    NSString * (^ramLabel)(NSInteger) = ^NSString *(NSInteger mb) {
        return mb >= 1024 ? (mb % 1024 ? [NSString stringWithFormat:@"%.1f GB", mb / 1024.0]
                                       : [NSString stringWithFormat:@"%ld GB", (long)(mb / 1024)])
                          : [NSString stringWithFormat:@"%ld MB", (long)mb];
    };
    NSMutableArray<UIAction *> *ramItems = [NSMutableArray array];
    for (NSNumber *choice in @[@0, @768, @1024, @1536, @2048, @3072, @4096, @5120, @6144]) {
        NSInteger mb = choice.integerValue;
        NSString *title = mb ? ramLabel(mb) : [NSString stringWithFormat:@"Auto (%@)", ramLabel(defaultRAM)];
        UIAction *item = [UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction *action) {
            [defaults setInteger:mb forKey:PinguinMinecraftMemoryMBKey];
            [weak updateHUDMenu];
        }];
        if (mb && mb > jetsamRAM) item.attributes = UIMenuElementAttributesDisabled;
        else if (mb && mb > comfortableRAM)
            item.subtitle = [NSString stringWithFormat:@"Near %@ iOS app limit", ramLabel(jetsamRAM)];
        item.state = chosenRAM == mb ? UIMenuElementStateOn : UIMenuElementStateOff;
        [ramItems addObject:item];
    }
    UIMenu *mcRAM = [UIMenu menuWithTitle:@"Minecraft RAM" children:ramItems];
    mcRAM.subtitle = chosenRAM ? [NSString stringWithFormat:@"%@ (next launch)", ramLabel(chosenRAM)]
                               : [NSString stringWithFormat:@"Auto (%@)", ramLabel(defaultRAM)];
    UIMenu *menu = [UIMenu menuWithTitle:@"Performance HUD" children:@[toggle, lag, made, scale, render, mcRAM, choices]];
    _hudButton.menu = _fullHUDButton.menu = menu;
}

- (void)updateHUDVisibility {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    BOOL active = _sessionStarted && _screen.rfb && _hudButton.enabled &&
                  self.view.window.windowScene.activationState == UISceneActivationStateForegroundActive;
    [_hud showMetrics:active && [defaults boolForKey:HUDEnabledKey] ? [defaults integerForKey:HUDMetricsKey] : 0];
}

- (void)hudSceneActivated:(NSNotification *)notification {
    if (notification.object == self.view.window.windowScene) [self updateHUDVisibility];
}

- (void)hudSceneDeactivated:(NSNotification *)notification {
    if (notification.object == self.view.window.windowScene) {
        [_hud showMetrics:0];
        [_screen releaseTouch];
        pinguin_gamepad_release();
    }
}

// Steam's X screen in the phone's landscape shape and 600 pixels high (its windows' minimum), so its interface is
// drawn as large as possible.
- (NSString *)steamGeometry {
    CGSize size = self.view.window.bounds.size;
    UIEdgeInsets insets = self.view.window.safeAreaInsets;
    CGFloat longSide = MAX(size.width, size.height), shortSide = MIN(size.width, size.height);
    CGFloat side = MAX(insets.top, MAX(insets.left, insets.right));  // landscape side insets match the portrait top
    CGFloat aspect = shortSide > 21 ? (longSide - 2 * side) / (shortSide - 21) : 1.6;
    unsigned width = ((unsigned)(600 * aspect) + 7) & ~7u;
    return [NSString stringWithFormat:@"%ux600", MIN(MAX(width, 1024u), 1600u)];
}

// Lines are shown at most 4 times a second and the view keeps the last 30000 characters: replacing a long text on
// every line (thousands a second with the error trace) crashed CoreGraphics' glyph drawing. The log files keep all.
- (void)append:(NSString *)line {
    // The failed-call trace (MD_NATIVE_TRACE_ERRORS) is for the session log: most of it is programs probing for
    // features, and on screen it hid everything else.
    if ([line rangeOfString:@") failed with -"].location != NSNotFound) return;
    [_text appendString:line];
    [_text appendString:@"\n"];
    if (_text.length > 40000) [_text deleteCharactersInRange:NSMakeRange(0, _text.length - 30000)];
    if (_logPending) return;
    _logPending = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 4), dispatch_get_main_queue(), ^{
        self->_logPending = NO;
        self->_log.text = self->_text;
        [self->_log scrollRangeToVisible:NSMakeRange(self->_text.length, 0)];
    });
}

- (void)selfTest {
    [self disableButtons];
    __weak Home *weak = self;
    [_engine runSelfTestWithLine:^(NSString *line) { [weak append:line]; } done:^{ [weak enableButtons]; }];
}

- (void)fexTest {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    [self disableButtons];
    __weak Home *weak = self;
    [_engine runFEXTestWithLine:^(NSString *line) { [weak append:line]; } done:^{ [weak enableButtons]; }];
}

- (void)vulkanTest {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    [self disableButtons];
    __weak Home *weak = self;
    [_engine runVulkanTestWithLine:^(NSString *line) { [weak append:line]; } done:^{ [weak enableButtons]; }];
}

// One thing at a time: a session runs until Stop, then anything can start again in the same launch.
- (void)disableButtons {
    for (UIButton *b in _buttons) b.enabled = NO;
}

- (void)enableButtons {
    for (UIButton *b in _buttons) b.enabled = YES;
}

// A game redraws all the time: when the screen has not changed for 10 s, the log gets what every thread is doing,
// once a session, so a freeze can be explained.
- (void)watchForStall {
    __block unsigned before = atomic_load(&frames_received), still = 0, drawn = 0;
    __weak Home *weak = self;
    [_stall invalidate];
    _stall = [NSTimer scheduledTimerWithTimeInterval:5 repeats:YES block:^(NSTimer *timer) {
        Home *view = weak;
        if (!view) { [timer invalidate]; return; }
        unsigned now = atomic_load(&frames_received);
        drawn += now - before;
        still = now == before && drawn > 300 ? still + 1 : 0;  // only after it has been drawing for a while
        before = now;
        if (still != 2) return;
        [timer invalidate];
        [view->_engine record:@"the screen has not changed for 10 s"];
        [view->_engine dumpState];
    }];
}

- (void)stop {
    _benchPlan = nil;
    [self stopThen:nil];
}

- (void)stopThen:(dispatch_block_t)after {
    [_bench abandon:@"the session was stopped"];
    _bench = nil;
    [_screen showUnpaced:NO];
    [_screen generateFrames:NO screenRate:0 cycle:NO];
    _screen.dumpDirectory = nil;
    [self updateHUDMenu];
    if (_screen.benchFrameRate) [_screen setHUDFrameTracking:NO];
    _screen.benchFrameRate = 0;
    _screen.benchPasses = NO;
    [_hud showMetrics:0];
    _hudButton.enabled = _fullHUDButton.enabled = NO;
    [_stall invalidate];
    self.navigationItem.leftBarButtonItems = nil;
    _keyboardItem = nil;
    self.navigationItem.rightBarButtonItems = @[_hudButton];
    [_screen resignFirstResponder];
    [self append:@"Stopping the session..."];
    __weak Home *weak = self;
    [_engine stopWithDone:^{
        Home *view = weak;
        if (!view) return;
        [view->_screen setBenchOutput:ScreenBenchOutputDefault sourceSize:CGSizeZero targetSize:CGSizeZero];
        view->_benchUsesPanel = NO;
        view->_sessionStarted = NO;
        view->_engine.benchSettings = 0;
        view->_engine.benchFrameRate = 0;
        [view.view setNeedsLayout];
        [view->_screen clear];
        view->_hudButton.enabled = view->_fullHUDButton.enabled = YES;
        [view enableButtons];
        if (after) after();
    }];
}

- (void)recordBenchFootprint:(NSString *)phase {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        [_engine record:[NSString stringWithFormat:@"bench shutdown %@, footprint %llu MiB", phase, info.phys_footprint >> 20]];
}

- (void)startSession:(int)kind {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    _sessionStarted = YES;
    [self disableButtons];
    [self watchForStall];
    // Stop and Dump are there from the start, so a session that never shows its screen can still be ended.
    self.navigationItem.leftBarButtonItems = @[
        [[UIBarButtonItem alloc] initWithTitle:@"Stop" style:UIBarButtonItemStyleDone target:self action:@selector(stop)],
        [[UIBarButtonItem alloc] initWithTitle:@"Dump" style:UIBarButtonItemStylePlain target:self action:@selector(dump)]];
    __weak Home *weak = self;
    Bench *bench = _bench;
    void (^line)(NSString *) = ^(NSString *text) {
        [bench saw:text];
        [weak append:text];
    };
    void (^attach)(int) = ^(int fd) {
        Home *view = weak;
        if (bench && view) [view->_engine record:[view->_screen metalFXCapabilities]];
        NSString *check = bench && view ? [view->_screen frameGenerationCheck] : nil;
        if (check) [view->_engine record:check];
        [view attachScreen:fd];
    };
    // Frame generation while playing (the Frame gen setting): the engine paces the game to the frames a second to show
    // (the FPS button) divided by the multiplier (PinguinFrameGeneration; auto starts at 2); the HUD menu changes the
    // preset, the multiplier and the frames to show. When dumpPlayFrames is set, a few made frames are saved with their
    // game frames (Play-fg-*.png, the last session's only), to see what generation does where it goes wrong.
    if (!bench && PinguinFrameGeneration()) {
        NSInteger shown = PinguinShownRate();
        NSInteger multiplier = PinguinFrameGenerationMultiplier(), factor = PinguinFactor(shown, multiplier);
        NSString *line = [_screen generateFrames:YES screenRate:shown cycle:NO]
            ? [NSString stringWithFormat:@"Frame generation %@, %@, for %ld frames shown a second: games draw %ld and "
                                         @"%ld %@ made between each two (HUD menu: Made frames).",
                                         multiplier ? [NSString stringWithFormat:@"x%ld", (long)factor]
                                                    : @"auto (from x2)",
                                         GenerationTitles[PinguinFrameGenerationPreset()].lowercaseString, (long)shown,
                                         (long)PinguinGameRate(shown, factor), (long)(factor - 1),
                                         factor > 2 ? @"are" : @"is"]
            : @"Frame generation: its shaders do not build on this device; games draw at a fraction of the rate.";
        if ([NSUserDefaults.standardUserDefaults boolForKey:@"dumpPlayFrames"]) {
            NSURL *support = _engine.supportDirectory;
            NSFileManager *files = NSFileManager.defaultManager;
            for (NSString *name in [files contentsOfDirectoryAtPath:support.path error:nil])
                if (([name hasPrefix:@"Play-fg-"] || [name hasPrefix:@"Play-scale-"]) && [name hasSuffix:@".png"])
                    [files removeItemAtURL:[support URLByAppendingPathComponent:name] error:nil];
            _screen.dumpDirectory = support.path;
        } else {
            _screen.dumpDirectory = nil;
        }
        [self append:line];
        [_engine record:line];
        [self updateHUDMenu];
    }
    if (kind == 3) _engine.steamGeometry = [self steamGeometry];
    if (kind == 3) [_engine startSteamWithLine:line attach:attach];
    else if (kind == 2) [_engine startDesktopWithLine:line attach:attach];
    else if (kind == 1) [_engine startGearsWithLine:line attach:attach];
    else if (kind == 4) [_engine startCubeWithLine:line attach:attach];
    else if (kind == 5) [_engine startX86CubeWithLine:line attach:attach];
    else if (kind == 6) [_engine startGodotGameWithLine:line attach:attach];
    else if (kind == 7) [_engine startOpenGLWithLine:line attach:attach];
    else if (kind == 8) [_engine startJavaWithLine:line attach:attach];
    else if (kind == 9) [_engine startMinecraftWithLine:line attach:attach];
    else [_engine startMinesWithLine:line attach:attach];
}

- (void)mines { [self startSession:0]; }
- (void)gears { [self startSession:1]; }
- (void)desktop { [self startSession:2]; }
- (void)cube { [self startSession:4]; }
- (void)x86Cube { [self startSession:5]; }
- (void)godot { [self startSession:6]; }
- (void)openGL { [self startSession:7]; }
- (void)java { [self startSession:8]; }
- (void)minecraft { [self startSession:9]; }

static NSArray<NSString *> *benchOutputs(void) {
    return @[@"play", @"panelNative", @"panelLinear50", @"panelMetalFX50", @"panelLinear75", @"panelMetalFX75",
             @"reference720", @"native720", @"linear75", @"metalfx75"];
}

- (void)bench {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    NSURL *file = [_engine.supportDirectory URLByAppendingPathComponent:@"BenchPlan.txt"];
    NSString *plan = [NSString stringWithContentsOfURL:file encoding:NSUTF8StringEncoding error:nil];
    if (plan) {
        _benchPlan = [NSMutableArray array];
        // Older saved plans specify cache192 explicitly. The bundled FEX now uses it for every session.
        NSSet *allowed = [NSSet setWithArray:[benchOutputs() arrayByAddingObjectsFromArray:
            @[@"default", @"control", @"light", @"mesa", @"async", @"pools", @"push", @"60", @"120", @"eager", @"no-fbo", @"long",
              @"repeat-quay", @"repeat-world", @"cache-endurance", @"cache192", @"no-pc-sampler", @"pass-trace",
              @"zs-predict", @"framegen", @"passes", @"kosmickrisp"]]];
        for (NSString *entry in [plan componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
            if (!entry.length) continue;
            if (![[NSSet setWithArray:[entry componentsSeparatedByString:@"+"]] isSubsetOfSet:allowed]) {
                [self append:[@"Unknown bench profile: " stringByAppendingString:entry]];
                _benchPlan = nil;
                return;
            }
            [_benchPlan addObject:entry];
        }
        [NSFileManager.defaultManager removeItemAtURL:file error:nil];
    }
    [self runBenchProfile];
}

- (void)runBenchProfile {
    NSString *profile = _benchPlan.firstObject ?: @"default+play";
    if (_benchPlan.count) [_benchPlan removeObjectAtIndex:0];
    NSArray *options = [profile componentsSeparatedByString:@"+"];
    BOOL repeatQuay = [options containsObject:@"repeat-quay"];
    BOOL worldCopy = [options containsObject:@"repeat-world"];
    BOOL endurance = [options containsObject:@"cache-endurance"];
    if (!worldCopy && (endurance || [options containsObject:@"cache192"])) {
        [self append:@"The cache diagnostics require the repeat-world profile."];
        _benchPlan = nil;
        return;
    }
    BOOL traceFrames = repeatQuay || worldCopy;
    NSDictionary *routeConfig = nil;
    if (worldCopy) {
        NSURL *config = [_engine.supportDirectory URLByAppendingPathComponent:@"BenchWorldInput/config.json"];
        NSData *bytes = [NSData dataWithContentsOfURL:config];
        routeConfig = bytes ? [NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil] : nil;
        NSArray *start = [routeConfig isKindOfClass:NSDictionary.class] ? routeConfig[@"start"] : nil;
        BOOL valid = !repeatQuay && [start isKindOfClass:NSArray.class] && start.count == 4;
        if (valid) for (id coord in start) valid &= [coord isKindOfClass:NSNumber.class] && isfinite([coord doubleValue]);
        if (!valid || ![@[@5, @10, @40] containsObject:routeConfig[@"legSeconds"]]) {
            [self append:@"The saved-world replay needs a prepared copy and valid starting coordinates."];
            _benchPlan = nil;
            return;
        }
    }
    PinguinBenchSettings settings = [options containsObject:@"default"] ? _engine.defaultGLXSettings : 0;
    if ([options containsObject:@"light"]) settings |= PinguinBenchLightCounters;
    // Descriptor pools are zink's default since build 198: "pools" stays accepted, "push" measures the old way.
    if ([options containsObject:@"push"]) settings |= PinguinBenchPushDescriptors;
    if ([options containsObject:@"async"]) settings |= PinguinBenchAsyncPresent;
    if ([options containsObject:@"mesa"] || [options containsObject:@"async"]) settings |= PinguinBenchMesa;
    if ([options containsObject:@"control"]) settings &= ~(PinguinBenchMesa | PinguinBenchAsyncPresent);
    NSMutableSet *outputs = [NSMutableSet setWithArray:options];
    [outputs intersectSet:[NSSet setWithArray:benchOutputs()]];
    if (outputs.count > 1 || ([options containsObject:@"120"] && [options containsObject:@"60"])) {
        [self append:@"Choose one benchmark output and one refresh rate."];
        _benchPlan = nil;
        return;
    }
    NSString *choice = outputs.anyObject ?: (traceFrames ? @"panelLinear75" : @"play");
    if (traceFrames && ![choice isEqualToString:@"panelLinear75"]) {
        [self append:@"The repeated walk uses the game's 75% linear display setting."];
        _benchPlan = nil;
        return;
    }
    BOOL play = [choice isEqualToString:@"play"], panel = play || [choice hasPrefix:@"panel"];
    BOOL reference = [choice isEqualToString:@"reference720"];
    UIScreen *display = self.view.window.screen ?: UIScreen.mainScreen;
    NSInteger maxRate = display.maximumFramesPerSecond;
    NSInteger gameRate = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    NSInteger rate = [options containsObject:@"120"] ? 120 : [options containsObject:@"60"] ? 60
                     : reference ? 0 : gameRate > 0 ? MIN(gameRate, maxRate) : maxRate;
    if (rate > maxRate) {
        [self append:[NSString stringWithFormat:@"Bench needs a %ld Hz screen for this profile.", (long)rate]];
        _benchPlan = nil;
        return;
    }
    if ([options containsObject:@"eager"]) settings |= PinguinBenchEagerReadback;
    if (traceFrames) settings |= PinguinBenchQuayTrace;
    if (worldCopy) settings |= PinguinBenchWorldCopy;
    if ([options containsObject:@"no-pc-sampler"]) settings |= PinguinBenchNoPCSampling;
    if ([options containsObject:@"pass-trace"]) settings |= PinguinBenchPassTrace;
    if ([options containsObject:@"zs-predict"]) settings |= PinguinBenchDepthPredict;
    if ([options containsObject:@"no-fbo"]) settings |= PinguinBenchNoFramebuffer;
    CGSize pixels = display.nativeBounds.size;
    CGSize target = panel ? CGSizeMake(MAX(pixels.width, pixels.height), MIN(pixels.width, pixels.height)) : CGSizeMake(1280, 720);
    NSInteger percent = play ? 0 : [choice hasSuffix:@"75"] ? 75 : [choice hasSuffix:@"50"] ? 50 : 100;
    CGSize source = PinguinRenderSize(target, percent);
    NSInteger upscaler = [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"];
    BOOL linear = play ? upscaler == UpscalerLinear || upscaler == UpscalerSharp
                       : [choice.lowercaseString containsString:@"linear"];
    ScreenBenchOutput output = reference || traceFrames ? ScreenBenchOutputDefault : CGSizeEqualToSize(source, target) ? ScreenBenchOutputNative
                               : linear ? ScreenBenchOutputLinear : ScreenBenchOutputMetalFX;
    // Frame generation: the game draws at half the screen's rate and a frame is made between each two of its frames,
    // by each preset in turn, then none, 5 s each. Its check runs first, on the last run's frame from the world (deleted below), so a
    // generator that does not build, makes wrong frames or is too slow stops the bench before Minecraft starts. Its
    // result also goes to FrameGen-check.txt, since the session log only begins with the session.
    BOOL generate = [options containsObject:@"framegen"];
    if (generate) {
        if (!worldCopy || rate != 120) {
            [self append:@"Frame generation is measured on the saved-world replay at 120 Hz."];
            _benchPlan = nil;
            return;
        }
        BOOL passed = NO;
        NSURL *support = _engine.supportDirectory;
        NSString *check = [_screen checkFrameGeneration:source
                                                picture:[support URLByAppendingPathComponent:@"Bench-world-2.png"].path
                                                 passed:&passed];
        NSString *build = NSBundle.mainBundle.infoDictionary[@"CFBundleVersion"] ?: @"?";
        NSString *file = [NSString stringWithFormat:@"build %@ at %.0f: %@\n", build, NSDate.date.timeIntervalSince1970, check];
        [file writeToURL:[support URLByAppendingPathComponent:@"FrameGen-check.txt"] atomically:YES
                encoding:NSUTF8StringEncoding error:nil];
        [self append:check];
        if (!passed) {
            _benchPlan = nil;
            return;
        }
        settings |= PinguinBenchFrameGeneration;
    }
    _benchUsesPanel = panel;
    _engine.benchRenderSize = source;
    _engine.benchSettings = settings;
    _engine.benchFrameRate = generate ? rate / 2 : rate;  // the game's rate (MD_DISPLAY_HZ); the screen's stays rate
    __weak Home *weak = self;
    __block Bench *bench = nil;
    dispatch_semaphore_t client = dispatch_semaphore_create(0);
    __block int clientStatus = -1;
    _engine.benchClientDidExit = ^(int status) {
        clientStatus = status;
        dispatch_semaphore_signal(client);
    };
    // The frames the bench saves while it gets into the world (Bench-*.png): the last run's only.
    NSURL *support = _engine.supportDirectory;
    NSURL *traceFile = [support URLByAppendingPathComponent:worldCopy ? @"Bench-world-frames.csv" : @"Bench-quay-frames.csv"];
    NSFileManager *files = NSFileManager.defaultManager;
    for (NSString *name in [files contentsOfDirectoryAtPath:support.path error:nil])
        if ([name hasPrefix:@"Bench-"] && [name hasSuffix:@".png"])
            [files removeItemAtURL:[support URLByAppendingPathComponent:name] error:nil];
    bench = [[Bench alloc] initWithClick:^(unsigned x, unsigned y, unsigned times) {
        dispatch_async(dispatch_get_main_queue(), ^{ [[weak screen] clickAtX:x y:y times:times]; });
    } snapshot:^(NSString *name) {
        [[weak screen] snapshotTo:[support URLByAppendingPathComponent:
                                               [NSString stringWithFormat:@"Bench-%@.png", name]].path];
    } finish:^(NSString *summary, BOOL ok) {
        Bench *finished = bench;
        bench = nil;
        Home *view = weak;
        if (!view) return;
        if (traceFrames) {
            NSData *data = [view->_screen finishQuayTrace];
            const QuayFrame *frames = data.bytes;
            NSMutableString *csv = [NSMutableString stringWithString:@"presenter_enter_s,before_drawable_s,drawable_acquired_s,encoded_s,displayed_s\n"];
            for (NSUInteger i = 0; i < data.length / sizeof(QuayFrame); i++) {
                QuayFrame f = frames[i];
                [csv appendFormat:@"%.6f,%.6f,%.6f,%.6f,%.6f\n", f.entered, f.beforeDrawable, f.acquired, f.encoded, f.shown];
            }
            NSError *error = nil;
            if (!data.length || ![csv writeToURL:traceFile atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
                ok = NO;
                summary = [summary stringByAppendingFormat:@"; NOT FINISHED: %@", error.localizedDescription ?: @"no displayed frames recorded"];
            }
        }
        [view benchEnded:summary];
        if (view->_bench != finished) return;
        if (!ok) {
            view->_benchPlan = nil;
            [view stopThen:nil];
            return;
        }
        [view recordBenchFootprint:@"before closing Minecraft"];
        // Tie this request to the current X server before dispatching it. Stop can run while the worker is waiting.
        int fd = md_native_connect_unix("/tmp/.X11-unix/X0");
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            BOOL ended = dispatch_semaphore_wait(client, DISPATCH_TIME_NOW) == 0;
            BOOL sent = !ended && md_native_x11_close_window(fd, "Minecraft 1.7.10") == 0;
            if (fd >= 0) close(fd);
            if (!ended)
                ended = dispatch_semaphore_wait(client, sent ? dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)
                                                             : DISPATCH_TIME_NOW) == 0;
            int status = ended ? clientStatus : -1;
            BOOL graceful = ended && WIFEXITED(status) && WEXITSTATUS(status) == 0;
            dispatch_async(dispatch_get_main_queue(), ^{
                Home *view = weak;
                if (!view || view->_bench != finished) return;
                if (graceful) [view recordBenchFootprint:@"after Minecraft exited normally"];
                else {
                    NSString *reason = ended ? [NSString stringWithFormat:@"Minecraft returned status %d", status]
                        : sent ? @"Minecraft did not exit within 15 s" : @"no Minecraft window accepted a close request";
                    [view->_engine record:[NSString stringWithFormat:@"bench shutdown forced (%@), bench plan halted", reason]];
                    view->_benchPlan = nil;
                }
                [view stopThen:^{
                    [view recordBenchFootprint:@"after stopping the session"];
                    if (view->_engine.hasRunningGuests) {
                        view->_benchPlan = nil;
                        return;
                    }
                    if (view->_benchPlan.count) [view runBenchProfile];
                }];
            });
        });
    }];
    _bench = bench;
    bench.profile = profile;
    bench.frameRate = rate;
    if (worldCopy) {
        bench.personalStart = routeConfig[@"start"];
        bench.personalLegSeconds = [routeConfig[@"legSeconds"] integerValue];
        NSURL *path = [support URLByAppendingPathComponent:@"BenchWorldInput/options.txt"];
        NSString *prefs = [NSString stringWithContentsOfURL:path encoding:NSUTF8StringEncoding error:nil];
        for (NSString *line in [prefs componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet])
            if ([line hasPrefix:@"guiScale:"]) bench.personalGuiScale = [[line substringFromIndex:9] integerValue];
    }
    if (traceFrames) {
        [_screen startQuayTrace];
        PinguinEngine *engine = _engine;
        bench.record = ^(NSString *line) { [engine record:line]; };
        bench.quayBoundary = ^(NSUInteger pass, BOOL begin) {
            double host = CACurrentMediaTime();
            double mono = clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e9;
            double unixTime = NSDate.date.timeIntervalSince1970;
            [engine record:[NSString stringWithFormat:@"%@-window pass=%lu edge=%@ host_s=%.6f monotonic_s=%.6f unix_s=%.6f",
                            worldCopy ? @"world" : @"quay", (unsigned long)pass, begin ? @"begin" : @"end", host, mono, unixTime]];
        };
    } else if (!reference) {
        NSString *filter = output == ScreenBenchOutputNative ? @"native" : output == ScreenBenchOutputLinear ? @"linear" : @"MetalFX";
        [bench expectPresenter:filter sourceSize:source targetSize:target fullDisplay:panel];
    }
    _hudButton.enabled = NO;
    _fullHUDButton.hidden = YES;
    [_hud showMetrics:0];
    NSString *route = endurance ? @"six passes of 20 s stationary and 40 s walking"
                     : worldCopy ? @"two passes of 20 s stationary and 40 s walking" : repeatQuay ? @"two 20 s walks on the quay" : [options containsObject:@"long"] ? @"three 30 s scenes" : @"three 12 s scenes";
    [self append:[NSString stringWithFormat:@"%@: %.0fx%.0f rendered, %.0fx%.0f output; %@.",
                  worldCopy ? @"Saved-world replay" : @"Pinguin Port", source.width, source.height, target.width, target.height, route]];
    [_screen setBenchOutput:output sourceSize:source targetSize:target];
    _screen.benchFrameRate = rate;
    // "passes": the game's passes and draws are recorded (and timed every other window) as in play; the bench's own
    // numbers then carry that cost.
    _screen.benchPasses = [options containsObject:@"passes"];
    [_screen showUnpaced:!rate];
    [_screen generateFrames:generate screenRate:rate cycle:generate];
    _screen.dumpDirectory = generate ? support.path : nil;
    if (rate) {
        [_screen setHUDFrameTracking:YES];
        Screen *display = _screen;
        bench.takeDisplayedFrames = ^uint64_t { return [display takeHUDFrameSample].frames; };
    }
    [_screen askForFastRefresh];
    _engine.benchMinecraft = YES;
    [self startSession:9];
}

- (Screen *)screen { return _screen; }

- (void)benchEnded:(NSString *)summary {
    NSURL *file = [_engine.supportDirectory URLByAppendingPathComponent:@"Bench.log"];
    NSString *earlier = [NSString stringWithContentsOfURL:file encoding:NSUTF8StringEncoding error:nil] ?: @"";
    NSDateFormatter *format = [NSDateFormatter new];
    format.dateFormat = @"yyyy-MM-dd HH:mm";
    NSString *entry = [NSString stringWithFormat:@"%@  %@\n", [format stringFromDate:NSDate.date], summary];
    [[earlier stringByAppendingString:entry] writeToURL:file atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [_engine record:[@"bench: " stringByAppendingString:summary]];
    NSArray<NSString *> *lines = [earlier componentsSeparatedByString:@"\n"];
    NSMutableString *shown = [NSMutableString stringWithString:@"BENCH RESULT: "];
    [shown appendString:summary];
    NSUInteger from = lines.count > 6 ? lines.count - 6 : 0;
    BOOL header = NO;
    for (NSUInteger i = from; i < lines.count; i++) {
        if (!lines[i].length) continue;
        if (!header) [shown appendString:@"\nEarlier benches:"], header = YES;
        [shown appendFormat:@"\n  %@", lines[i]];
    }
    [self append:shown];
}

// The render scale of the next session's X screen (PinguinEngine's screen_geometry): DLSS's presets, by the same
// names and shares of the screen's width and height, and the screen's own size. Fewer pixels tell whether a game waits
// on them (fill rate) or on its draw calls.
static NSString *const RenderNames[] = {@"Native", @"Ultra Quality", @"Quality", @"Balanced", @"Performance",
                                        @"Ultra Performance"};
static const double RenderPercents[] = {100, 77, 200.0 / 3, 58, 50, 100.0 / 3};
enum { RenderPresets = sizeof(RenderPercents) / sizeof(RenderPercents[0]) };

static double render_setting(void) {
    double percent = [NSUserDefaults.standardUserDefaults doubleForKey:@"renderScale"];
    return percent >= 25 && percent <= 100 ? percent : 100;
}

static NSString *percent_text(double percent) {
    return fabs(percent - round(percent)) < 0.05 ? [NSString stringWithFormat:@"%.0f%%", percent]
                                                 : [NSString stringWithFormat:@"%.1f%%", percent];
}

// The screen's pixels in landscape, as the X screen takes them.
static CGSize native_landscape(void) {
    CGSize pixels = UIScreen.mainScreen.nativeBounds.size;
    return CGSizeMake(MAX(pixels.width, pixels.height), MIN(pixels.width, pixels.height));
}

- (NSString *)renderValue {
    double percent = render_setting();
    for (int i = 0; i < RenderPresets; i++)
        if (fabs(percent - RenderPercents[i]) < 0.05)
            return [NSString stringWithFormat:@"%@ %@", RenderNames[i], percent_text(percent)];
    return percent_text(percent);
}

- (NSArray<UIMenuElement *> *)renderItems {
    double now = render_setting();
    CGSize native = native_landscape();
    __weak Home *weak = self;
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
    for (int i = 0; i < RenderPresets; i++) {
        double percent = RenderPercents[i];
        NSString *name = RenderNames[i];
        CGSize size = PinguinRenderSizeAt(native, percent);
        UIAction *item = [UIAction actionWithTitle:name image:nil identifier:nil handler:^(UIAction *action) {
            [NSUserDefaults.standardUserDefaults setDouble:percent forKey:@"renderScale"];
            [weak updateSettings];
            [weak updateHUDMenu];
            Home *strong = weak;
            if (!strong) return;
            if (strong->_sessionStarted) {
                int w = (int)size.width, h = (int)size.height;
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    int r = md_native_x11_resize(w, h);
                    dispatch_async(dispatch_get_main_queue(), ^{
                        [weak append:[NSString stringWithFormat:@"Render %@ (%@, %dx%d) %@.", name, percent_text(percent),
                                                                w, h, r == 0 ? @"from now" : @"failed to resize X11 (applies next session)"]];
                    });
                });
            } else {
                [strong append:[NSString stringWithFormat:@"Render %@ (%@, %.0fx%.0f) from the next session, scaled up to "
                                                          @"fill the screen.", name, percent_text(percent), size.width,
                                                          size.height]];
            }
        }];
        item.subtitle = [NSString stringWithFormat:@"%@ · %.0fx%.0f", percent_text(percent), size.width, size.height];
        item.state = fabs(now - percent) < 0.05 ? UIMenuElementStateOn : UIMenuElementStateOff;
        [items addObject:item];
    }
    return @[[UIMenu menuWithTitle:@"Render scale" image:nil identifier:nil
                           options:UIMenuOptionsDisplayInline children:items]];
}

// How a frame rendered smaller than the screen is enlarged: MetalFX's spatial scaler, which sharpens edges; the
// display's own smooth stretching; that stretching after the app's sharpening pass (Screen sharpen:), much cheaper
// than MetalFX. Takes effect at once, also from the HUD menu during a session.
- (NSString *)scaleValue {
    NSInteger upscaler = [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"];
    return ScaleNames[upscaler >= 0 && upscaler < Upscalers ? upscaler : 0];
}

- (NSArray<UIMenuElement *> *)scaleItems {
    static NSString *const lines[Upscalers] = {
        @"Frames rendered smaller than 75% are enlarged by MetalFX to 75%, then stretched by the display.",
        @"Frames rendered smaller than the screen are stretched by the display.",
        @"Frames rendered smaller than the screen are sharpened, then stretched by the display.",
        @"Frames rendered smaller than 75% are enlarged by FSR 1.0 (EASU + RCAS) to 75%, then stretched by the display."};
    static const int order[Upscalers] = {UpscalerFSR, UpscalerMetalFX, UpscalerSharp, UpscalerLinear};
    NSInteger now = [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"];
    if (now < 0 || now >= Upscalers) now = UpscalerMetalFX;
    __weak Home *weak = self;
    Screen *screen = _screen;
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
    for (int j = 0; j < Upscalers; j++) {
        int i = order[j];
        UIAction *item = [UIAction actionWithTitle:ScaleNames[i] image:nil identifier:nil handler:^(UIAction *action) {
            [NSUserDefaults.standardUserDefaults setInteger:i forKey:@"upscaler"];
            [screen useUpscaler:i];
            [weak updateSettings];
            [weak updateHUDMenu];
            [weak append:lines[i]];
        }];
        item.subtitle = ScaleNotes[i];
        item.state = now == i ? UIMenuElementStateOn : UIMenuElementStateOff;
        [items addObject:item];
    }
    return @[[UIMenu menuWithTitle:@"Scaling under Native, at once" image:nil identifier:nil
                           options:UIMenuOptionsDisplayInline children:items]];
}

// The frames a second the screen shows (PinguinShownRate, NSUserDefaults "maxFps"): the screen's highest, 80, 60 or 30.
// Without frame generation a game that could draw more waits, and the GPU does less work and heats less; with it, the
// game draws that divided by the multiplier and the others are made. From the next session; while frames are made, at
// once too, as in the HUD menu.
- (NSString *)fpsValue {
    NSInteger shown = PinguinShownRate(), multiplier = PinguinFrameGenerationMultiplier();
    NSInteger cap = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    if (PinguinFrameGeneration())
        return multiplier ? [NSString stringWithFormat:@"%ld (game %ld)", (long)shown,
                                                       (long)PinguinGameRate(shown, PinguinFactor(shown, multiplier))]
                          : [NSString stringWithFormat:@"%ld (game auto)", (long)shown];
    return cap ? [NSString stringWithFormat:@"%ld", (long)cap]
               : [NSString stringWithFormat:@"Screen's (%ld)", (long)UIScreen.mainScreen.maximumFramesPerSecond];
}

- (NSArray<UIMenuElement *> *)fpsItems {
    NSInteger now = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    NSInteger fastest = UIScreen.mainScreen.maximumFramesPerSecond, multiplier = PinguinFrameGenerationMultiplier();
    BOOL generation = PinguinFrameGeneration();
    __weak Home *weak = self;
    Screen *screen = _screen;
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
    for (NSNumber *choice in @[@0, @80, @60, @30]) {
        NSInteger cap = choice.integerValue, rate = cap ?: fastest;
        if (rate > fastest) continue;
        NSString *title = cap ? [NSString stringWithFormat:@"%ld", (long)cap]
                              : [NSString stringWithFormat:@"Screen's (%ld)", (long)fastest];
        UIAction *item = [UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction *action) {
            [NSUserDefaults.standardUserDefaults setInteger:cap forKey:@"maxFps"];
            BOOL live = screen.generating;
            if (live) [screen useShownRate:rate];
            [weak updateSettings];
            [weak updateHUDMenu];
            [weak append:[NSString stringWithFormat:@"%ld frames shown a second from the next session%@.", (long)rate,
                                                    live ? @" and now in this one" : @""]];
        }];
        NSInteger factor = PinguinFactor(rate, multiplier), game = PinguinGameRate(rate, factor);
        if (generation)
            item.subtitle = !multiplier ? [NSString stringWithFormat:@"The game draws %ld or fewer (auto)", (long)game]
                          : factor < multiplier
                              ? [NSString stringWithFormat:@"x%ld here: the game draws %ld, %ld made", (long)factor,
                                                           (long)game, (long)(rate - game)]
                              : [NSString stringWithFormat:@"The game draws %ld, %ld made", (long)game, (long)(rate - game)];
        else if (fastest % rate)
            item.subtitle = @"Uneven if the screen stays at its fastest";
        item.state = now == cap ? UIMenuElementStateOn : UIMenuElementStateOff;
        [items addObject:item];
    }
    return @[[UIMenu menuWithTitle:@"Frames shown a second" image:nil identifier:nil
                           options:UIMenuOptionsDisplayInline children:items]];
}

// Frame generation (NSUserDefaults "frameGeneration", PinguinFrameGeneration), on any screen: off, or the
// multiplier (x2, x3, x4: the game draws the screen's rate divided by it and the others are made; auto: from x2, more
// when the game falls short) and the preset that finds the motion. On or off from the next session; the multiplier and
// the preset also at once in a session making frames, as in the HUD menu.
- (NSString *)frameGenValue {
    if (![NSUserDefaults.standardUserDefaults boolForKey:@"frameGeneration"]) return @"Off";
    NSInteger multiplier = PinguinFrameGenerationMultiplier();
    NSString *preset = GenerationTitles[PinguinFrameGenerationPreset()].lowercaseString;
    if (multiplier) return [NSString stringWithFormat:@"x%ld · %@", (long)multiplier, preset];
    if (_screen.generating && _screen.multiplier == 0)
        return [NSString stringWithFormat:@"Auto, x%d now · %@", _screen.factor, preset];
    return [NSString stringWithFormat:@"Auto · %@", preset];
}

- (NSArray<UIMenuElement *> *)frameGenItems {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSInteger fastest = PinguinShownRate();  // the frames a second to show (the FPS button)
    BOOL on = [defaults boolForKey:@"frameGeneration"];
    NSInteger now = PinguinFrameGenerationMultiplier();
    __weak Home *weak = self;
    Screen *screen = _screen;
    NSMutableArray<UIMenuElement *> *multipliers = [NSMutableArray array];
    UIAction *off = [UIAction actionWithTitle:@"Off" image:nil identifier:nil handler:^(UIAction *action) {
        [defaults setBool:NO forKey:@"frameGeneration"];
        [weak updateSettings];
        [weak append:@"No frame generation from the next session."];
    }];
    off.subtitle = @"The game's frames only";
    off.state = on ? UIMenuElementStateOff : UIMenuElementStateOn;
    [multipliers addObject:off];
    for (NSNumber *choice in @[@2, @3, @4, @0]) {
        int multiplier = choice.intValue;
        NSString *title = multiplier ? [NSString stringWithFormat:@"x%d", multiplier] : @"Auto";
        NSInteger game = PinguinGameRate(fastest, multiplier ?: 2);
        BOOL fits = !multiplier || PinguinFactor(fastest, multiplier) == multiplier;
        UIAction *item = [UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction *action) {
            [defaults setBool:YES forKey:@"frameGeneration"];
            [defaults setInteger:multiplier forKey:PinguinFrameGenerationMultiplierKey];
            BOOL live = screen.generating;
            if (live) [screen useMultiplier:multiplier];
            [weak updateSettings];
            [weak updateHUDMenu];
            NSString *what = multiplier ? [NSString stringWithFormat:@"x%d: the game draws %ld frames a second and %d "
                                                                      @"are made between each two",
                                                                      multiplier, (long)game, multiplier - 1]
                                        : @"auto: x2 to x4, more made frames when the game falls short of the screen's rate";
            [weak append:[NSString stringWithFormat:@"Frame generation %@, from the next session%@.", what,
                                                    live ? @" and now in this one" : @""]];
        }];
        item.subtitle = !fits ? [NSString stringWithFormat:@"Not at %ld shown: the game would draw under 10", (long)fastest]
                      : multiplier ? [NSString stringWithFormat:@"%ld drawn + %ld made a second", (long)game,
                                                                (long)(fastest - game)]
                                   : [NSString stringWithFormat:@"x2 to x%ld, to keep %ld a second",
                                                                (long)PinguinFactor(fastest, 4), (long)fastest];
        item.state = on && now == multiplier ? UIMenuElementStateOn : UIMenuElementStateOff;
        if (!fits) item.attributes = UIMenuElementAttributesDisabled;
        [multipliers addObject:item];
    }
    NSMutableArray<UIMenuElement *> *presets = [NSMutableArray array];
    static NSString *const notes[] = {@"Cheapest: motion for 16x16 pixels", @"16x16 pixels, checks bad matches",
                                      @"8x8 pixels and both checks: sharpest"};
    for (int mode = 0; mode < GenerationOff; mode++) {
        UIAction *item = [UIAction actionWithTitle:GenerationTitles[mode] image:nil identifier:nil
                                           handler:^(UIAction *action) {
            [defaults setInteger:mode forKey:PinguinFrameGenerationPresetKey];
            if (screen.generating) screen.shownGeneration = mode;
            [weak updateSettings];
            [weak updateHUDMenu];
            [weak append:[NSString stringWithFormat:@"Frame generation preset %@.", GenerationTitles[mode].lowercaseString]];
        }];
        item.subtitle = notes[mode];
        item.state = PinguinFrameGenerationPreset() == mode ? UIMenuElementStateOn : UIMenuElementStateOff;
        [presets addObject:item];
    }
    return @[[UIMenu menuWithTitle:@"Frames shown for each of the game's" image:nil identifier:nil
                           options:UIMenuOptionsDisplayInline children:multipliers],
             [UIMenu menuWithTitle:@"How motion is found" image:nil identifier:nil options:UIMenuOptionsDisplayInline
                          children:presets]];
}

// Each setting's button: its name, and its value under it.
- (void)updateSettings {
    NSArray<UIButton *> *pickers = @[_renderPicker, _scalePicker, _fpsPicker, _frameGenPicker];
    NSArray<NSString *> *names = @[@"Render", @"Scale", @"FPS max", @"Frame gen"];
    NSArray<NSString *> *values = @[[self renderValue], [self scaleValue], [self fpsValue], [self frameGenValue]];
    for (NSUInteger i = 0; i < pickers.count; i++) {
        UIButtonConfiguration *config = pickers[i].configuration;
        config.title = names[i];
        config.subtitle = values[i];
        pickers[i].configuration = config;
    }
}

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

- (void)fullScreenControl {
    if (_bench) [self stop];
    else [self toggleKeyboard];
}

- (void)attachScreen:(int)fd {
    MDRFB *rfb = md_rfb_new(fd);
    if (!rfb) { close(fd); [self append:@"MD NATIVE FAIL display: out of memory"]; return; }
    _screen.rfb = rfb;
    [self updateHUDVisibility];
    [self.view setNeedsLayout];
    __weak Home *weakSelf = self;
    _screen.log = ^(NSString *line) {
        Home *strong = weakSelf;
        if (!strong) return;
        [strong->_bench saw:line];
        [strong append:line];
        [strong->_engine record:line];
    };
    // The keyboard only comes up on request: most sessions need only touches.
    _keyboardItem = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"keyboard"] style:UIBarButtonItemStylePlain
                                                  target:self action:@selector(toggleKeyboard)];
    self.navigationItem.rightBarButtonItems = @[_keyboardItem, _hudButton];
    Screen *screen = _screen;
    __weak Home *weak = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        char message[128] = "";
        md_rfb_run(rfb, receive_frame, (__bridge void *)screen, message, sizeof(message));
        NSString *line = [NSString stringWithFormat:@"MD NATIVE display closed: %s", message];
        // Input stops going to this connection before it is freed.
        dispatch_sync(dispatch_get_main_queue(), ^{
            Home *view = weak;
            if (screen.rfb == rfb) {
                screen.rfb = NULL;
                [view updateHUDVisibility];
            }
            [view append:line];
        });
        dispatch_async(screen.input, ^{ close(rfb->fd); md_rfb_free(rfb); });
    });
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation SceneDelegate
// iOS refuses graphics work from an app that is not in front, and kills apps that burn CPU in the background: both
// graphics work and guest CPU threads pause cleanly at safe points until Pinguin is in front again.
- (void)sceneWillResignActive:(UIScene *)scene {
    fprintf(stderr, "Pinguin: not in front, guest paused\n");
    pinguin_gamepad_release();
    md_native_set_paused(1);
}
- (void)sceneDidBecomeActive:(UIScene *)scene {
    fprintf(stderr, "Pinguin: in front, guest resumed\n");
    md_native_set_paused(0);
}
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

// What the app itself and the libraries in it (KosmicKrisp says why it refused something) write to standard error, kept
// in Pinguin's directory: guest programs have their own, in the session log. Written straight to the file, so it is
// there after a crash.
static void keepHostErrors(void) {
    NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                          inDomains:NSUserDomainMask].firstObject;
    NSString *dir = [support URLByAppendingPathComponent:@"Pinguin" isDirectory:YES].path;
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    NSString *path = [dir stringByAppendingPathComponent:@"NativeHost.log"];
    // The run before this one stays: a crash is read after Pinguin has been opened again.
    rename(path.fileSystemRepresentation,
           [dir stringByAppendingPathComponent:@"NativeHost.1.log"].fileSystemRepresentation);
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    dup2(fd, STDERR_FILENO);
    close(fd);
    setvbuf(stderr, NULL, _IONBF, 0);
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        keepHostErrors();
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
    }
}
