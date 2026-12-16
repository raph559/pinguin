#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import "PerformanceHUD.h"
#include "RFB.h"

// The X server's screen, drawn with Metal. A frame is copied into one texture, the GPU copies that into the layer's
// drawable, and iOS shows it: at most one frame is in flight, and frames that arrive meanwhile are dropped, so
// nothing queues in the app or in the system's render server whatever the X server's rate (the previous UIImage per
// frame piled up at 1280x800 until backboardd aborted). Touches become pointer events, typed text key events. The
// screen comes without the pointer, which a layer above it draws where the X server says it is, in its shape (a
// controller moving it in menus must be seen); a program that hides it hides it here too.
typedef NS_ENUM(int, ScreenBenchOutput) {
    ScreenBenchOutputDefault, ScreenBenchOutputNative, ScreenBenchOutputLinear, ScreenBenchOutputMetalFX
};

// finishQuayTrace's data: one per frame, the time it reached each step.
typedef struct {
    double entered, beforeDrawable, acquired, encoded, shown;
} QuayFrame;

// Frame generation's presets (FrameGen.h), and none: the game's frames alone (playing, the game then paced to the rate
// shown; on the bench, at half the screen's, each for two refreshes).
typedef enum { GenerationPerformance, GenerationBalanced, GenerationQuality, GenerationOff, GenerationModes } GenerationMode;
extern NSString *const GenerationTitles[GenerationModes];
// The generator's wide search and hold (FrameGen.h), on by default: the HUD menu's Made frames.
extern NSString *const FrameGenWideKey, *const FrameGenHoldKey;
// The Scale button's choices (NSUserDefaults "upscaler"): MetalFX spatial (to 75% of the display), the
// display's own stretching, sharpening at render size, and AMD FSR 1.0 (EASU + RCAS, to 75% of the display).
enum { UpscalerMetalFX, UpscalerLinear, UpscalerSharp, UpscalerFSR, Upscalers };
// Their names and what each costs, in the HUD menu.
extern NSString *const ScaleNames[Upscalers];
extern NSString *const ScaleNotes[Upscalers];

@interface Screen : UIView <UIKeyInput, PerformanceHUDSource>
@property(nonatomic) PinguinRFB *rfb;
@property(nonatomic, strong) dispatch_queue_t input;
@property(nonatomic, copy) void (^log)(NSString *line);
@property(atomic) CGSize frameSize;  // the X screen's size in pixels, (0, 0) before the first frame
@property(atomic) NSInteger benchFrameRate;
@property(atomic) BOOL benchPasses;  // the bench's plan asks for the game's passes and draws (GPUPasses.h)
- (void)askForFastRefresh;
// Called on the RFB thread for each frame; returns NO when the frame was dropped.
- (BOOL)showFrame:(const uint8_t *)bgra width:(unsigned)width height:(unsigned)height;
- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height;
// Frames that came straight from the GPU (presentTexture:) since the screen was made. X frames do not count.
@property(atomic, readonly) uint64_t gpuFrames;
// Runs done once, on the main queue, when the next frame comes straight from the GPU: a program drawing with Vulkan or
// OpenGL shows its first frame there and never in X. Each call adds a block; all wait for the same frame.
- (void)whenNextGPUFrame:(void (^)(void))done;
- (void)clear;
// Left clicks at (x, y) of the X screen, as an app's bench makes them: one, or two quickly for a double click.
- (void)clickAtX:(unsigned)x y:(unsigned)y times:(unsigned)times;
// The next frame straight from the GPU is saved as a PNG file at path (the bench's look at the menus).
- (void)snapshotTo:(NSString *)path;
- (void)startQuayTrace;
- (NSData *)finishQuayTrace;
// MetalFX (0) or the display's own stretching (1) for frames rendered smaller than the view, from the next frame.
- (void)useUpscaler:(int)upscaler;
- (void)setBenchOutput:(ScreenBenchOutput)output sourceSize:(CGSize)sourceSize targetSize:(CGSize)targetSize;
- (NSString *)metalFXCapabilities;
// The bench's frames: shown when the display can take one at once, else dropped, so a program draws as fast as it can
// whatever the screen's refresh rate (60 Hz on an iPad, 120 on an iPhone 16 Pro), and devices compare.
- (void)showUnpaced:(BOOL)unpaced;
// The bench's frame generation (FrameGen.h). The check runs before the game, at its size, on the picture at path (or
// made-up blocks when there is none); NO in *passed when it failed or was too slow.
- (NSString *)checkFrameGeneration:(CGSize)size picture:(NSString *)path passed:(BOOL *)passed;
// Frames made between each two of the game's, on a screen refreshing screenRate times a second. With cycle (the
// bench), one between each two (the game at half the screen's rate), the presets and none in turn, a screen report
// (5 s) each, so each 20 s of the run holds all four on much the same scene; without, the chosen preset and multiplier
// (playing: PinguinFrameGenerationPreset, PinguinFrameGenerationMultiplier). NO ends it. NO when the generator's
// shaders do not build on this device. It can be called while a game runs, on the main thread: generation starts or
// stops at the game's next frame, the game's pace and the screen's refresh rate follow, and the first call builds the
// generator's shaders there.
- (BOOL)generateFrames:(BOOL)generate screenRate:(NSInteger)screenRate cycle:(BOOL)cycle;
@property(atomic, readonly) BOOL generating;      // frames are being made this session (generateFrames:)
@property(atomic) int shownGeneration;            // while generating without cycle: the GenerationMode shown
// Playing: the frames shown for each of the game's, 2, 3 or 4, or 0 for auto, from the next game frame. The game is
// then paced to the screen's rate divided by it (pinguin_native_set_pace). Every change is logged, auto's too.
- (void)useMultiplier:(int)multiplier;
// Playing: the frames a second to show (the FPS button: 80 or 60 rather than the screen's 120), from the next game
// frame. The game is then paced to it divided by the multiplier. Logged.
- (void)useShownRate:(long)rate;
@property(atomic, readonly) int multiplier;  // the setting: 2, 3, 4, or 0 (auto)
@property(atomic, readonly) int factor;      // the frames shown for each of the game's now (auto's choice): 2 to 4
// The generator's wide search and hold (FrameGen.h), from the next frame made, playing or on the bench; logged.
// Sessions start with the saved ones (FrameGenWideKey, FrameGenHoldKey).
- (void)useWideSearch:(BOOL)wide hold:(BOOL)hold;
@property(atomic, readonly) BOOL wideSearch, hold;
// The short screen queue (watchQueue:), from the next game frame, playing or on the bench; logged. Sessions start with
// the saved one (PinguinShortScreenQueue).
- (void)useShortQueue:(BOOL)on;
// The generator's check on a generator of its own, off the main thread (it takes a few seconds), at size on the
// picture at path (or made-up blocks); done on the main queue with the report. Safe while frames are made.
- (void)checkFrameGenerationAside:(CGSize)size picture:(NSString *)path done:(void (^)(NSString *report, BOOL passed))done;
@property(atomic, copy) NSString *dumpDirectory;  // where a few made frames go with their neighbours (Bench-fg-*.png)
- (NSString *)frameGenerationCheck;               // the check's report while generating, else nil
// Releases any in-flight RFB touch button (e.g. when the scene deactivates mid-touch).
- (void)releaseTouch;
// Unconditionally sends an RFB button-up event (used by the X11 stuck-button watchdog).
- (void)forceReleaseRFBButtons;
@end

// Makes screen the engine's Vulkan presenter and the controller's touch hooks. Call once, before any session.
void ScreenInstall(Screen *screen);
// Whether the game follows the X screen's size (pinguin_native_set_follow_watcher): after each
// pinguin_native_x11_resize, and once a game that starts showing frames from the GPU has shown its first ones, handler
// runs once on the main queue with the size the game renders at, and followed when that is the screen's size (or,
// after a resize, changed in its proportion); as soon as three frames show it following, else 2 s after. A game can
// keep the size it started with while its swapchain follows the screen, or start at a size of its own from its
// settings. A resize or a new game before the answer replaces the one before it. NULL stops watching.
void pinguin_screen_set_follow_handler(void (^handler)(bool followed, int width, int height));
