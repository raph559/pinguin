// Pinguin's iOS test shell: runs the engine's self-test and its X11 sessions (Mines, GL gears) and shows the
// X server's screen through its RFB socket.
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

// The X server's screen, drawn with Metal. A frame is copied into one texture, the GPU copies that into the layer's
// drawable, and iOS shows it: at most one frame is in flight, and frames that arrive meanwhile are dropped, so
// nothing queues in the app or in the system's render server whatever the X server's rate (the previous UIImage per
// frame piled up at 1280x800 until backboardd aborted). Touches become pointer events, typed text key events. The
// screen comes without the pointer, which a layer above it draws where the X server says it is, in its shape (a
// controller moving it in menus must be seen); a program that hides it hides it here too.
typedef NS_ENUM(int, ScreenBenchOutput) {
    ScreenBenchOutputDefault, ScreenBenchOutputNative, ScreenBenchOutputLinear, ScreenBenchOutputMetalFX
};

typedef struct {
    double entered, beforeDrawable, acquired, encoded, shown;
} QuayFrame;

// Frame generation's presets (FrameGen.h), and none: the game's frames alone (playing, the game then paced to the rate
// shown; on the bench, at half the screen's, each for two refreshes). Playing, the one chosen
// (PinguinFrameGenerationPreset, in the same order) or none, from the HUD menu; on the bench, each in turn.
typedef enum { GenerationPerformance, GenerationBalanced, GenerationQuality, GenerationOff, GenerationModes } GenerationMode;
static NSString *const GenerationNames[GenerationModes] = {@"performance", @"balanced", @"quality", @"off"};
static NSString *const GenerationTitles[GenerationModes] = {@"Performance", @"Balanced", @"Quality", @"Off"};
static const FrameGenSetting GenerationSettings[GenerationOff] = {FrameGenSettingPerformance, FrameGenSettingBalanced,
                                                                  FrameGenSettingQuality};
// Auto's multiplier (Screen pace:gap:mode:): seconds after adding frames before trying fewer, and the most it waits.
static const double AutoFirstWait = 15, AutoLongestWait = 120;
// The generator's wide search and hold (FrameGen.h), on by default (registered in Home): the HUD menu's Made frames.
static NSString *const FrameGenWideKey = @"frameGenerationWide", *const FrameGenHoldKey = @"frameGenerationHold";
static NSString *const FrameGenCheckedBuildKey = @"frameGenerationCheckedBuild";  // the last build checked at launch
// The Scale button's choices (NSUserDefaults "upscaler"): MetalFX spatial (capped at 75% of the display), the
// display's own stretching, sharpening at render size, and AMD FSR 1.0 (EASU + RCAS, capped at 75% of the display).
enum { UpscalerMetalFX, UpscalerLinear, UpscalerSharp, UpscalerFSR, Upscalers };
// Their names and what each costs, on the home screen's Scale button and in the HUD menu.
static NSString *const ScaleNames[Upscalers] = {@"MetalFX", @"Linear", @"Sharp", @"FSR 1.0"};
static NSString *const ScaleNotes[Upscalers] = {@"Apple's upscaler to 75%, then display stretch",
                                                @"The display stretches the frame: no GPU work",
                                                @"Sharpened at render size, then display stretch",
                                                @"AMD FSR 1.0 (EASU + RCAS) to 75%, then display stretch"};

@interface Screen : UIView <UIKeyInput, PerformanceHUDSource>
@property(nonatomic) MDRFB *rfb;
@property(nonatomic, strong) dispatch_queue_t input;
@property(nonatomic, copy) void (^log)(NSString *line);
@property(atomic) CGSize frameSize;  // the X screen's size in pixels, (0, 0) before the first frame
@property(atomic) NSInteger benchFrameRate;
@property(atomic) BOOL benchPasses;  // the bench's plan asks for the game's passes and draws (GPUPasses.h)
- (void)askForFastRefresh;
// Called on the RFB thread for each frame; returns NO when the frame was dropped.
- (BOOL)showFrame:(const uint8_t *)bgra width:(unsigned)width height:(unsigned)height;
- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height;
- (void)clear;
// Left clicks at (x, y) of the X screen, as the bench's (Bench.h): one, or two quickly for a double click.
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
// shaders do not build on this device.
- (BOOL)generateFrames:(BOOL)generate screenRate:(NSInteger)screenRate cycle:(BOOL)cycle;
@property(atomic, readonly) BOOL generating;      // frames are being made this session (generateFrames:)
@property(atomic) int shownGeneration;            // while generating without cycle: the GenerationMode shown
// Playing: the frames shown for each of the game's, 2, 3 or 4, or 0 for auto, from the next game frame. The game is
// then paced to the screen's rate divided by it (md_native_set_pace). Every change is logged, auto's too.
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

static _Atomic bool gScreenTouchDown;
static __weak Screen *gActiveScreen;
static bool screen_is_touch_down(void) { return atomic_load_explicit(&gScreenTouchDown, memory_order_relaxed); }
static void screen_force_release_rfb(void) {
    Screen *s = gActiveScreen;
    if (s) [s forceReleaseRFBButtons];
}

// md_native_set_presenter's callback: guest Vulkan frames for the screen.
static int present_frame(void *texture, unsigned width, unsigned height, void *context) {
    @autoreleasepool {
        return [(__bridge Screen *)context presentTexture:(__bridge id<MTLTexture>)texture width:width height:height];
    }
}

// The GPU's real time on everything the app commits, KosmicKrisp's Metal 4 commits for guest Vulkan included: every
// Metal 3 command buffer gets a completion handler reading GPUStartTime and GPUEndTime (time_gpu replaces commit), and
// KosmicKrisp feeds its Metal 4 commit spans through md_vk_set_gpu_span_callback. Buffers that overlap on the GPU count
// once: busy is the exact union of their spans, even when Metal 3 and Metal 4 completion queues deliver callbacks out
// of order. The app's own buffers for frame generation name their part (GPUPartNames); the busy time is also split by
// part, the rest being the game's, so the parts add up to the whole.
enum { PartCopy, PartMade, PartMadeShown, PartGameShown, PartProbe, PartKeep };  // GPUPartNames' order
// "fg keep": KeepUp.h's fill and probes (KeepUpLabel).
static NSString *const GPUPartNames[] = {@"fg copy", @"fg made", @"fg made shown", @"fg game shown", @"fg probe",
                                         @"fg keep"};
enum { GPUParts = 1 + sizeof(GPUPartNames) / sizeof(GPUPartNames[0]) };  // [0]: the game's, [1 + PartCopy]...
typedef struct { CFTimeInterval start, end; int part; } GPUSpan;  // part: the part of its earliest work
enum { GPUSpanCap = 64 };
static os_unfair_lock gpu_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t gpu_busy_ns, gpu_buffers, gpu_part_ns[GPUParts];
static uint64_t gpu_reported_ns, gpu_reported_buffers, gpu_reported_parts[GPUParts];
static uint64_t gpu_taken_parts[GPUParts];  // the parts of what gpu_take last returned (its caller's thread)
static GPUSpan gpu_spans[GPUSpanCap];
static int gpu_span_count;
// The GPU's idle gaps between spans, counted once the span before a gap leaves the window (final by then): their
// time, split by whose work came after (the game's, or the app's own), and their number and time by length.
enum { GapLengths = 4 };  // under 0.5 ms, 0.5 to 2, 2 to 20, 20 or more
static uint64_t gpu_idle_ns[2], gpu_gaps[GapLengths], gpu_gap_ns[GapLengths];
static uint64_t gpu_reported_idle[2], gpu_reported_gaps[GapLengths], gpu_reported_gap_ns[GapLengths];
static uint64_t gpu_taken_idle[2], gpu_taken_gaps[GapLengths], gpu_taken_gap_ns[GapLengths];  // gpu_take's
static void (*original_commit)(id, SEL);

static int gpu_part(NSString *label) {
    if (![label hasPrefix:@"fg "]) return 0;
    for (int i = 0; i < GPUParts - 1; i++)
        if ([label isEqualToString:GPUPartNames[i]]) return i + 1;
    return 0;
}

static void gpu_count_gap(CFTimeInterval after, GPUSpan next) {  // under gpu_lock
    double gap = next.start - after;
    if (gap <= 0) return;
    uint64_t ns = (uint64_t)(gap * 1e9);
    int length = gap < 0.0005 ? 0 : gap < 0.002 ? 1 : gap < 0.02 ? 2 : 3;
    gpu_idle_ns[next.part != 0] += ns;
    gpu_gaps[length]++;
    gpu_gap_ns[length] += ns;
}

static void gpu_record_span(CFTimeInterval start, CFTimeInterval end, int part) {
    if (start <= 0 || end <= start) return;
    os_unfair_lock_lock(&gpu_lock);
    if (gpu_span_count > 0) {
        CFTimeInterval newest = gpu_spans[gpu_span_count - 1].end;
        if (end > newest) newest = end;
        CFTimeInterval cutoff = newest - 1.0;
        int drop = 0;
        while (drop < gpu_span_count && gpu_spans[drop].end < cutoff) drop++;
        for (int i = 0; i < drop && i + 1 < gpu_span_count; i++) gpu_count_gap(gpu_spans[i].end, gpu_spans[i + 1]);
        if (drop > 0) {
            gpu_span_count -= drop;
            if (gpu_span_count > 0)
                memmove(&gpu_spans[0], &gpu_spans[drop], (size_t)gpu_span_count * sizeof(GPUSpan));
        }
    }
    CFTimeInterval cur = start, added = 0;
    for (int i = 0; i < gpu_span_count && cur < end; i++) {
        if (gpu_spans[i].end <= cur) continue;
        if (gpu_spans[i].start >= end) break;
        if (gpu_spans[i].start > cur) added += gpu_spans[i].start - cur;
        if (gpu_spans[i].end > cur) cur = gpu_spans[i].end;
    }
    if (cur < end) added += end - cur;
    if (added > 0) {
        uint64_t ns = (uint64_t)(added * 1e9);
        gpu_busy_ns += ns;
        gpu_part_ns[part] += ns;
    }
    int first = 0;
    while (first < gpu_span_count && gpu_spans[first].end < start) first++;
    int last = first;
    CFTimeInterval ms = start, me = end;
    int mpart = part;
    while (last < gpu_span_count && gpu_spans[last].start <= end) {
        if (gpu_spans[last].start < ms) {
            ms = gpu_spans[last].start;
            mpart = gpu_spans[last].part;
        }
        if (gpu_spans[last].end > me) me = gpu_spans[last].end;
        last++;
    }
    if (last > first || gpu_span_count < GPUSpanCap || first > 0) {
        if (last == first && gpu_span_count == GPUSpanCap) {
            gpu_count_gap(gpu_spans[0].end, gpu_spans[1]);
            memmove(&gpu_spans[0], &gpu_spans[1], (size_t)(GPUSpanCap - 1) * sizeof(GPUSpan));
            gpu_span_count--;
            first--;
            last--;
        }
        int tail = gpu_span_count - last;
        if (tail > 0 && first + 1 != last)
            memmove(&gpu_spans[first + 1], &gpu_spans[last], (size_t)tail * sizeof(GPUSpan));
        gpu_spans[first] = (GPUSpan){ms, me, mpart};
        gpu_span_count = first + 1 + tail;
    }
    gpu_buffers++;
    os_unfair_lock_unlock(&gpu_lock);
}

static void kk_gpu_span(double start, double end) {
    gpu_record_span(start, end, 0);
    KeepUpGameSpan();
}

static void timed_commit(id buffer, SEL selector) {
    GPUPassesCommit(buffer);  // the game's passes, timed one by one (GPUPasses.h)
    BOOL counted = !KeepUpOwns(buffer);  // work KeepUp waits for (KeepUp.h)
    if (counted) KeepUpWorkCommitted();
    [(id<MTLCommandBuffer>)buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        gpu_record_span(done.GPUStartTime, done.GPUEndTime, gpu_part(done.label));
        if (counted) KeepUpWorkCompleted();
    }];
    original_commit(buffer, selector);
}

static void time_gpu(id<MTLCommandQueue> queue) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Method commit = class_getInstanceMethod(object_getClass([queue commandBuffer]), @selector(commit));
        if (commit) original_commit = (void (*)(id, SEL))method_setImplementation(commit, (IMP)timed_commit);
        md_vk_set_gpu_span_callback(kk_gpu_span);
    });
    GPUPassesInstall(queue);
}

// The GPU's busy time and command buffers since the last call (its parts and idle gaps in gpu_taken_*).
static void gpu_take(uint64_t *busy_ns, uint64_t *buffers) {
    os_unfair_lock_lock(&gpu_lock);
    *busy_ns = gpu_busy_ns - gpu_reported_ns;
    *buffers = gpu_buffers - gpu_reported_buffers;
    gpu_reported_ns = gpu_busy_ns;
    gpu_reported_buffers = gpu_buffers;
    for (int i = 0; i < GPUParts; i++) {
        gpu_taken_parts[i] = gpu_part_ns[i] - gpu_reported_parts[i];
        gpu_reported_parts[i] = gpu_part_ns[i];
    }
    for (int i = 0; i < 2; i++) {
        gpu_taken_idle[i] = gpu_idle_ns[i] - gpu_reported_idle[i];
        gpu_reported_idle[i] = gpu_idle_ns[i];
    }
    for (int i = 0; i < GapLengths; i++) {
        gpu_taken_gaps[i] = gpu_gaps[i] - gpu_reported_gaps[i];
        gpu_taken_gap_ns[i] = gpu_gap_ns[i] - gpu_reported_gap_ns[i];
        gpu_reported_gaps[i] = gpu_gaps[i];
        gpu_reported_gap_ns[i] = gpu_gap_ns[i];
    }
    os_unfair_lock_unlock(&gpu_lock);
}

// KeepUp's view of the GPU (KeepUp.h): its busy time so far, and the part of it that was KeepUp's own.
static void gpu_totals(uint64_t *busy_ns, uint64_t *keep_ns) {
    os_unfair_lock_lock(&gpu_lock);
    *busy_ns = gpu_busy_ns;
    *keep_ns = gpu_part_ns[1 + PartKeep];
    os_unfair_lock_unlock(&gpu_lock);
}


@implementation Screen {
    uint8_t _buttons;
    uint16_t _lastPx, _lastPy;
    unsigned _logged;
    id<MTLDevice> _device;
    id<MTLCommandQueue> _commands;
    id<MTLTexture> _texture;
    atomic_bool _inFlight;
    _Atomic uint64_t _directAt;  // when the last frame straight from the GPU came (presentTexture), in uptime ns
    CGSize _directSize;
    NSInteger _fastestRate;    // the screen's highest refresh rate
    _Atomic long _frameRate;   // the rate frames are shown at: the fastest, or the FPS button's cap
    _Atomic long _refreshRate;  // the screen's refresh as the link last saw it (iOS may not give the rate asked for)
    CADisplayLink *_rateLink;  // asks iOS for it while frames come from the GPU (askForFastRefresh)
    atomic_bool _rateWanted;
    unsigned _ticks;           // the link's calls since _ticksSince (its timestamps): how often the screen refreshed
    CFTimeInterval _ticksSince;
    _Atomic uint64_t _directFrames, _copyNs;  // frames shown straight from the GPU, and the GPU's time copying them
    _Atomic uint64_t _scaledFrames;           // of those, enlarged by MetalFX
    _Atomic uint64_t _fsrFrames;              // of those, enlarged by FSR 1.0
    _Atomic uint64_t _sharpenedFrames;        // of those, sharpened before the display stretched them
    _Atomic uint64_t _viewPixels;             // the view's size in pixels, width << 32 | height (layoutSubviews)
    _Atomic uint64_t _pendingDrawableSize;    // shared by the RFB and direct presenters
    _Atomic int _upscaler;                    // the Scale button (Upscalers): MetalFX, Linear, Sharp, or FSR 1.0
    id<MTLRenderPipelineState> _sharpenPipeline;
    atomic_bool _sharpenFailed;               // the pass could not be built: frames are copied as they are
    id<MTLComputePipelineState> _fsrPipeline;
    id<MTLTexture> _fsrOut;                   // fallback private write target if drawable lacks ShaderWrite
    atomic_bool _fsrFailed;                   // the FSR shader could not be built: falls back to Linear
    _Atomic ScreenBenchOutput _benchOutput;
    CGSize _benchSourceSize, _benchTargetSize;  // configured between sessions before publishing _benchOutput
    _Atomic uint64_t _benchFrames;            // successful requested path (high 32), direct frames (low 32)
    _Atomic uint64_t _benchDrawableNs, _benchCompletionNs;
    atomic_bool _benchScaleFailed;
    id<MTLRenderPipelineState> _linearPipeline;
    id<MTLTexture> _scaleTarget;              // private output when the drawable cannot be used directly
    atomic_bool _unpaced;                     // showUnpaced:
    _Atomic int _waiting;                     // frames handed to the display and not yet on screen (when unpaced)
    _Atomic uint64_t _dropped;                // frames not shown, unpaced, because the display had one waiting
    CGSize _outputSize;                       // the drawables' size: the frame's, or the view's with MetalFX
    id _scaler;                               // id<MTLFXSpatialScaler> for _scalerIn to _scalerOut
    CGSize _scalerIn, _scalerOut;
    os_unfair_lock _snapshotLock;
    NSString *_snapshotPath;  // where the next direct frame goes as a PNG file (snapshotTo:)
    os_unfair_lock _hudFrameLock;
    atomic_uint _hudEpoch;
    double _hudLastPresent;
    PerformanceFrameSample _hudFrames;
    atomic_bool _traceQuay;
    NSMutableData *_quayFrames;  // guarded by _hudFrameLock, written to disk after the walk
    CALayer *_pointer;
    dispatch_source_t _pointerTimer;
    uint32_t _pointerSerial;
    BOOL _pointerShown;
    // Frame generation (generateFrames:). The presenter thread alone uses _generatorWasMode, _lastGameFrameAt, the
    // dump and probe counters; the 5 s report reads the rest.
    FrameGenerator *_generator;
    NSString *_generatorCheck;
    atomic_bool _generate, _generationCycles;
    _Atomic int _generationMode;  // the GenerationMode now (on the bench, in this 5 s)
    _Atomic long _gameRate;       // the rate the game is paced to: the screen's divided by _factor (_pacedOff: the
                                  // screen's)
    _Atomic long _screenRate;     // the frames a second to show while generating (generateFrames:, useShownRate:)
    _Atomic long _screenRateWanted;  // a rate chosen since the last game frame (useShownRate:), 0 for none
    _Atomic int _multiplier;      // the setting (useMultiplier:): 2 to 4, or 0 for auto
    _Atomic int _factor;          // the frames shown for each of the game's now, 2 to 4: only the presenter thread
                                  // changes it once frames are made (changeFactor:)
    _Atomic int _factorWanted;    // a setting chosen since the last game frame (useMultiplier:), -1 for none
    atomic_bool _startNoted;      // the setting in use was logged at this session's first game frame (pace:gap:mode:)
    uint64_t _presenterLeftAt;    // presenter thread: uptime ns when it last finished a game frame's frames
    _Atomic uint64_t _presenterIdleNs, _sharedMilli;  // for the report: its waits for the game's next frame, and the
                                                      // refreshes each game frame's frames shared (thousandths)
    // Auto, on the presenter thread: the game's rate over windows of about a second in which it drew without a break.
    uint64_t _windowStart, _tryFewerAt;  // uptime ns; when auto next tries fewer frames
    unsigned _windowFrames, _slowWindows, _heldWindows;
    BOOL _windowBroken, _tryingFewer;
    double _autoWait;  // seconds after adding frames before trying fewer, doubled after each try that failed
    unsigned _generationReports;
    int _generatorWasMode;
    BOOL _pacedOff;  // presenter thread: the game is paced for made frames off in the HUD menu (pace:gap:mode:)
    uint64_t _lastGameFrameAt;
    double _gameInterval;      // the game's recent frame interval in seconds (a running mean), 0 after a break
    unsigned _madeSinceReset;  // made frames since the generator last started over (with no motion from before)
    double _lastDumpAt;
    unsigned _madeSinceProbe;
    _Atomic unsigned _dumps[GenerationOff];  // written, for each preset (once the pair is known to have moved)
    atomic_bool _dumping;                    // one is being made
    _Atomic uint64_t _generatedFrames, _measuredFrames, _motionMilli, _costMicro, _cutFrames, _presenterNs;
    _Atomic uint64_t _heldFrames, _farMicro, _peakMilli;  // frames held, the far share's sum, the largest motion
    _Atomic uint64_t _lastCostMicro;                       // the last made frame's match
    _Atomic uint64_t _dumpFloorMicro;                      // the best match among the dumps saved, 0 with a slot free
    atomic_bool _wideSearch, _hold;                        // useWideSearch:hold:
    double _worstCost[GenerationOff][8];                   // each saved dump's match, by slot (dumpFrom:); -1 empty
    _Atomic uint64_t _spanNs[2];  // the GPU spans of the copies and of the made frames' work
    _Atomic uint64_t _lastMotionMilli;
    os_unfair_lock _cadenceLock;  // what the display did with each frame, from its presented handlers; the probe
    double _lastShownAt, _gapSum[2], _gapMax, _gapMin, _latencySum;  // [0] before a game frame, [1] before a made one
    unsigned _gapCount[2], _gapLong, _latencyCount, _notShown;
    double _probeSum, _probeMin;  // microseconds
    unsigned _probeCount;
    // The screen's queue (watchQueue:, build 255), under _cadenceLock as well: game frames by the shown frames that
    // were ahead of them when they came (0, 1, 2, 3 or more), the game's later starts asked for, the time from a game
    // frame's coming to the screen, and the last 8 game frames with 3 or more ahead (a bit each); the game frames'
    // arrivals (presentTexture:), the intervals between them.
    unsigned _queueAhead[4], _queueDrains, _queueLateCount, _queueWindow;
    double _queueLateSum, _queueLateMin, _queueLateMax, _lastQueueDrainAt;
    double _arrivedAt, _arrivalSum, _arrivalSquares;
    unsigned _arrivals;
    atomic_bool _shortQueue;  // useShortQueue:
}

+ (Class)layerClass { return CAMetalLayer.class; }

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _device = MTLCreateSystemDefaultDevice();
        _commands = [_device newCommandQueue];
        if (_commands) {
            time_gpu(_commands);
            __weak Screen *weak = self;
            KeepUpInstall(_device, ^(NSString *line) { [weak note:line]; }, gpu_totals);
        }
        _fastestRate = UIScreen.mainScreen.maximumFramesPerSecond ?: 60;
        atomic_store(&_frameRate, (long)_fastestRate);
        atomic_store(&_refreshRate, (long)_fastestRate);
        NSInteger upscaler = [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"];
        atomic_store(&_upscaler, upscaler > 0 && upscaler < Upscalers ? (int)upscaler : UpscalerMetalFX);
        _snapshotLock = OS_UNFAIR_LOCK_INIT;
        _hudFrameLock = OS_UNFAIR_LOCK_INIT;
        _cadenceLock = OS_UNFAIR_LOCK_INIT;
        atomic_init(&_shortQueue, PinguinShortScreenQueue());
        atomic_init(&_hudEpoch, 0);
        CAMetalLayer *layer = (CAMetalLayer *)self.layer;
        layer.device = _device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;  // the drawable is a blit destination
        layer.opaque = YES;          // RFB's fourth byte is padding, not alpha
        layer.contentsGravity = kCAGravityResizeAspect;
        layer.allowsNextDrawableTimeout = YES;
        layer.maximumDrawableCount = 3;
        _pointer = [CALayer layer];
        _pointer.hidden = YES;
        _pointer.magnificationFilter = kCAFilterNearest;
        [layer addSublayer:_pointer];
        [self followPointer];
    }
    return self;
}

// Off the main thread, 30 times a second: the shape is read again only when the X server said it changed, the place
// only while the pointer is shown; while it is hidden (a game's mouse look) or no session runs, nothing is asked.
- (void)followPointer {
    __weak Screen *weakSelf = self;
    dispatch_queue_t queue = dispatch_queue_create("pinguin.pointer", DISPATCH_QUEUE_SERIAL);
    _pointerTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_timer(_pointerTimer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 30, NSEC_PER_SEC / 100);
    static uint32_t pixels[64 * 64];
    __block unsigned seen = 0;              // md_native_x11_cursor_changes() when the shape was read
    __block md_native_cursor shape = {0};   // the shape last read, at the place last known
    __block BOOL visible = NO, shown = NO;  // the shape has opaque pixels; the layer shows it
    dispatch_source_set_event_handler(_pointerTimer, ^{
        unsigned changes = md_native_x11_cursor_changes();
        CGImageRef image = NULL;
        BOOL moved = NO;
        if (changes != seen) {
            md_native_cursor c = {0};
            if (md_native_x11_cursor(&c, pixels, 64 * 64) == 0) {
                seen = changes;
                shape = c;
                moved = YES;
                visible = NO;
                for (size_t i = 0; i < (size_t)c.width * c.height && !visible; i++) visible = (pixels[i] >> 24) != 0;
                if (visible) {
                    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
                    CGContextRef context = CGBitmapContextCreate(pixels, c.width, c.height, 8, c.width * 4, rgb,
                                                                 kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
                    image = context ? CGBitmapContextCreateImage(context) : NULL;
                    if (context) CGContextRelease(context);
                    CGColorSpaceRelease(rgb);
                }
            } else {
                visible = NO;  // no session yet, or it ended: a new one counts as a change
            }
        } else if (visible) {
            int x, y;
            if (md_native_x11_pointer_position(&x, &y) != 0) visible = NO;
            else if (x != shape.x || y != shape.y) {
                shape.x = (int16_t)x;
                shape.y = (int16_t)y;
                moved = YES;
            }
        }
        if (!moved && !image && visible == shown) return;
        shown = visible;
        md_native_cursor at = shape;
        BOOL show = visible;
        dispatch_async(dispatch_get_main_queue(), ^{
            Screen *screen = weakSelf;
            if (screen) [screen placePointer:at show:show image:image serial:at.serial];
            if (image) CGImageRelease(image);
        });
    });
    dispatch_resume(_pointerTimer);
}

- (void)placePointer:(md_native_cursor)c show:(BOOL)show image:(CGImageRef)image serial:(uint32_t)serial {
    CGSize size = self.frameSize;
    CGFloat scale = size.width ? MIN(self.bounds.size.width / size.width, self.bounds.size.height / size.height) : 0;
    show = show && scale > 0;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (image) {
        _pointer.contents = (__bridge id)image;
        _pointerSerial = serial;
    }
    if (show) {
        CGFloat left = (self.bounds.size.width - size.width * scale) / 2;
        CGFloat top = (self.bounds.size.height - size.height * scale) / 2;
        _pointer.frame = CGRectMake(left + (c.x - c.xhot) * scale, top + (c.y - c.yhot) * scale, c.width * scale,
                                    c.height * scale);
    }
    _pointer.hidden = !show;
    [CATransaction commit];
}

// A guest Vulkan frame, straight from the GPU (md_native_set_presenter): the GPU copies it into a drawable, with no
// pass through the X server or the CPU. Called on the guest's presenting thread; returns once the copy is done, or NO
// for a texture this layer cannot take (that program's frames then go through the X server).
// A frame rendered smaller than the view (the Render button) is enlarged to the view's pixels by MetalFX's spatial
// scaler, which sharpens edges, unless the Scale button says linear or sharp (NSUserDefaults "upscaler" 1 or 2): the
// frame then keeps its size in the drawable (copied, or sharpened: placeFrame:) and the display stretches it. MetalFX
// needs iOS 16 and a frame the GPU can read in a shader.
// Spatial upscalers (MetalFX and FSR 1.0) target at most 75% of the display's native pixels (1966x904 on iPhone 16
// Pro: 44% fewer pixels written than 2622x1206, near-indistinguishable on a handheld screen, and the display stretches
// the remaining 1.33x for free). Linear and Sharp keep the rendered size in the drawable.
- (CGSize)outputFor:(unsigned)width height:(unsigned)height texture:(id<MTLTexture>)texture upscaler:(int)upscaler {
    CGSize same = CGSizeMake(width, height);
    // Not for the bench, whose frames compare from one device to another.
    if ((upscaler != UpscalerMetalFX && upscaler != UpscalerFSR) || atomic_load(&_unpaced) || self.benchFrameRate ||
        !(texture.usage & MTLTextureUsageShaderRead)) return same;
    uint64_t view = atomic_load(&_viewPixels);
    double capW = (double)(view >> 32) * 0.75, capH = (double)(view & 0xffffffffu) * 0.75;
    double k = MIN(capW / width, capH / height);
    if (k < 1.05) return same;
    if (upscaler == UpscalerFSR) {
        if (atomic_load(&_fsrFailed)) return same;
    } else if (@available(iOS 16.0, *)) {
        if (![MTLFXSpatialScalerDescriptor supportsDevice:_device]) return same;
    } else {
        return same;
    }
    return CGSizeMake((double)(((unsigned)lround(width * k)) & ~1u), (double)(((unsigned)lround(height * k)) & ~1u));
}

static BOOL copy_texture(id<MTLCommandBuffer> buffer, id<MTLTexture> source, id<MTLTexture> dest,
                         NSUInteger width, NSUInteger height) {
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    if (!blit) return NO;
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toTexture:dest destinationSlice:0
         destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    return YES;
}

- (BOOL)upscale:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height
             to:(id<MTLTexture>)output in:(id<MTLCommandBuffer>)buffer API_AVAILABLE(ios(16.0)) {
    if (!_scaler || _scalerIn.width != width || _scalerIn.height != height ||
        _scalerOut.width != output.width || _scalerOut.height != output.height) {
        MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
        d.inputWidth = width;
        d.inputHeight = height;
        d.outputWidth = output.width;
        d.outputHeight = output.height;
        d.colorTextureFormat = texture.pixelFormat;
        d.outputTextureFormat = output.pixelFormat;
        d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;  // sRGB values in a UNORM texture
        _scaler = [d newSpatialScalerWithDevice:_device];
        _scaleTarget = nil;
        _scalerIn = CGSizeMake(width, height);
        _scalerOut = CGSizeMake(output.width, output.height);
        if (!_scaler) return NO;
    }
    id<MTLFXSpatialScaler> scaler = _scaler;
    if ((texture.usage & scaler.colorTextureUsage) != scaler.colorTextureUsage) return NO;
    id<MTLTexture> target = output;
    if (output.storageMode != MTLStorageModePrivate ||
        (output.usage & scaler.outputTextureUsage) != scaler.outputTextureUsage) {
        if (!_scaleTarget) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:output.pixelFormat
                                            width:output.width height:output.height mipmapped:NO];
            d.storageMode = MTLStorageModePrivate;
            d.usage = scaler.outputTextureUsage;
            _scaleTarget = [_device newTextureWithDescriptor:d];
            if (!_scaleTarget) return NO;
        }
        target = _scaleTarget;
    }
    scaler.colorTexture = texture;
    scaler.outputTexture = target;
    scaler.inputContentWidth = width;
    scaler.inputContentHeight = height;
    [scaler encodeToCommandBuffer:buffer];
    scaler.colorTexture = nil;
    scaler.outputTexture = nil;
    return target == output || copy_texture(buffer, target, output, output.width, output.height);
}

- (BOOL)linearScale:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height
                 to:(id<MTLTexture>)output in:(id<MTLCommandBuffer>)buffer {
    if (!(source.usage & MTLTextureUsageShaderRead)) return NO;
    if (!_linearPipeline) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
            @"vertex float4 scaleVertex(uint v [[vertex_id]]) {\n"
            @"    float2 p = float2((v << 1) & 2, v & 2);\n"
            @"    return float4(p * 2.0f - 1.0f, 0.0f, 1.0f);\n"
            @"}\n"
            @"fragment float4 scaleFragment(float4 pos [[position]], texture2d<float> image [[texture(0)]],\n"
            @"                              constant float2 &ratio [[buffer(0)]]) {\n"
            @"    constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::linear);\n"
            @"    return image.sample(s, pos.xy * ratio);\n"
            @"}";
        NSError *error = nil;
        id<MTLLibrary> library = [_device newLibraryWithSource:code options:nil error:&error];
        if (library) {
            MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [library newFunctionWithName:@"scaleVertex"];
            desc.fragmentFunction = [library newFunctionWithName:@"scaleFragment"];
            desc.colorAttachments[0].pixelFormat = output.pixelFormat;
            _linearPipeline = [_device newRenderPipelineStateWithDescriptor:desc error:&error];
        }
        if (!_linearPipeline) {
            [self failBenchScale:error.localizedDescription ?: @"could not build the bilinear pipeline"];
            return NO;
        }
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> draw = [buffer renderCommandEncoderWithDescriptor:pass];
    if (!draw) return NO;
    float ratio[2] = {(float)width / output.width, (float)height / output.height};
    [draw setRenderPipelineState:_linearPipeline];
    [draw setFragmentTexture:source atIndex:0];
    [draw setFragmentBytes:ratio length:sizeof(ratio) atIndex:0];
    [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [draw endEncoding];
    return YES;
}

// Scale: sharp. A frame rendered smaller than the view keeps its size, as with linear, and the display stretches it,
// which softens it; on its way into the drawable it is sharpened first, so it looks less blurred once stretched. Each
// pixel moves away from its four neighbours (an unsharp mask), by less where they already differ much (contrast
// adaptive, the idea of AMD's CAS): flat areas and soft edges gain detail, hard edges get no halo or clipping. One
// pass at the rendered size, five reads a pixel. Not for the bench, whose frames compare from one device to another.
- (BOOL)sharpens:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height {
    if (atomic_load(&_upscaler) != UpscalerSharp || atomic_load(&_sharpenFailed) || atomic_load(&_unpaced) || self.benchFrameRate ||
        atomic_load(&_benchOutput) || !(source.usage & MTLTextureUsageShaderRead) || !width || !height) return NO;
    uint64_t view = atomic_load(&_viewPixels);
    return MIN((double)(view >> 32) / width, (double)(view & 0xffffffffu) / height) >= 1.05;
}

- (BOOL)sharpen:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height to:(id<MTLTexture>)output
             in:(id<MTLCommandBuffer>)buffer {
    if (!_sharpenPipeline) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
            @"struct Sharpen { int2 last; float peak; };\n"
            @"vertex float4 sharpenVertex(uint v [[vertex_id]]) {\n"
            @"    float2 p = float2((v << 1) & 2, v & 2);\n"
            @"    return float4(p * 2.0f - 1.0f, 0.0f, 1.0f);\n"
            @"}\n"
            @"fragment half4 sharpenFragment(float4 pos [[position]], texture2d<half, access::read> image [[texture(0)]],\n"
            @"                               constant Sharpen &k [[buffer(0)]]) {\n"
            @"    int2 p = int2(pos.xy);\n"
            @"    half3 c = image.read(uint2(p)).rgb;\n"
            @"    half3 n = image.read(uint2(clamp(p + int2(0, -1), int2(0), k.last))).rgb;\n"
            @"    half3 s = image.read(uint2(clamp(p + int2(0, 1), int2(0), k.last))).rgb;\n"
            @"    half3 w = image.read(uint2(clamp(p + int2(-1, 0), int2(0), k.last))).rgb;\n"
            @"    half3 e = image.read(uint2(clamp(p + int2(1, 0), int2(0), k.last))).rgb;\n"
            @"    half3 lo = min(c, min(min(n, s), min(w, e)));\n"
            @"    half3 hi = max(c, max(max(n, s), max(w, e)));\n"
            // How far the pixel can move before it clips, against the local range: 1 where the five agree, 0 on a hard edge.
            @"    half3 room = sqrt(saturate(min(lo, 1.0h - hi) / max(hi, half3(1.0h / 256.0h))));\n"
            @"    half3 weight = room * half(k.peak);\n"
            @"    return half4(saturate((c + weight * (n + s + w + e)) / (1.0h + 4.0h * weight)), 1.0h);\n"
            @"}";
        NSError *error = nil;
        id<MTLLibrary> library = [_device newLibraryWithSource:code options:nil error:&error];
        if (library) {
            MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [library newFunctionWithName:@"sharpenVertex"];
            desc.fragmentFunction = [library newFunctionWithName:@"sharpenFragment"];
            desc.colorAttachments[0].pixelFormat = output.pixelFormat;
            _sharpenPipeline = [_device newRenderPipelineStateWithDescriptor:desc error:&error];
        }
        if (!_sharpenPipeline) {
            atomic_store(&_sharpenFailed, true);
            NSString *why = error.localizedDescription ?: @"no pipeline";
            void (^log)(NSString *) = self.log;
            if (log)
                dispatch_async(dispatch_get_main_queue(), ^{
                    log([@"MD NATIVE screen: the sharpening pass could not be built; frames are copied as they are: "
                         stringByAppendingString:why]);
                });
            return NO;
        }
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> draw = [buffer renderCommandEncoderWithDescriptor:pass];
    if (!draw) return NO;
    // The strength: the neighbours' weight where the five agree, -1/8 (light) to -1/5 (strong); here the middle.
    // Laid out as the shader's Sharpen, padded to its 16 bytes.
    struct { int32_t last[2]; float peak, pad; } k = {{(int32_t)width - 1, (int32_t)height - 1}, -1.0f / 6.5f, 0};
    [draw setRenderPipelineState:_sharpenPipeline];
    [draw setViewport:(MTLViewport){0, 0, width, height, 0, 1}];
    [draw setFragmentTexture:source atIndex:0];
    [draw setFragmentBytes:&k length:sizeof(k) atIndex:0];
    [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [draw endEncoding];
    return YES;
}

// A frame into a drawable of its own size (Render 100%, or Scale linear or sharp): sharpened when Scale says so and
// the display will stretch it, else copied.
- (BOOL)placeFrame:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height to:(id<MTLTexture>)output
                in:(id<MTLCommandBuffer>)buffer {
    if ([self sharpens:source width:width height:height] &&
        [self sharpen:source width:width height:height to:output in:buffer]) {
        atomic_fetch_add(&_sharpenedFrames, 1);
        return YES;
    }
    return copy_texture(buffer, source, output, width, height);
}

// Scale: FSR 1.0 (AMD FidelityFX EASU 12-tap edge-adaptive directional Lanczos2 + RCAS 5-tap contrast-adaptive
// sharpening, fused in a single FP16 compute dispatch via 2x2 pixels/thread on 16x16 threadgroups -> 32x32 SRAM
// -> 30x30 output tiles: halves RCAS halo waste vs 14x14 tiles, zero intermediate texture and zero DRAM round-trip).
- (BOOL)fsrScale:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height
              to:(id<MTLTexture>)output in:(id<MTLCommandBuffer>)buffer {
    if (atomic_load(&_fsrFailed) || !(source.usage & MTLTextureUsageShaderRead) || !width || !height) return NO;
    if (!_fsrPipeline) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
            @"struct FsrParams { float2 inOverOut; int2 inLast; int2 outLast; float sharpness; float pad; };\n"
            @"static inline half fsrLuma(half3 c) { return c.g * 0.5h + (c.r + c.b) * 0.25h; }\n"
            @"static inline half3 fsrTapRead(texture2d<half, access::read> img, int2 base, int2 off, int2 lim) {\n"
            @"    return img.read(uint2(clamp(base + off, int2(0), lim))).rgb;\n"
            @"}\n"
            @"static inline void fsrEasuSet(thread half2 &dir, thread half &len, half w,\n"
            @"                              half lT, half lL, half lC, half lR, half lB) {\n"
            @"    half dirX = lR - lL;\n"
            @"    half lenX = max(abs(lR - lC), abs(lC - lL));\n"
            @"    dir.x += dirX * w;\n"
            @"    lenX = (lenX > 0.0h) ? saturate(abs(dirX) / lenX) : 0.0h;\n"
            @"    lenX *= lenX;\n"
            @"    half dirY = lB - lT;\n"
            @"    half lenY = max(abs(lB - lC), abs(lC - lT));\n"
            @"    dir.y += dirY * w;\n"
            @"    lenY = (lenY > 0.0h) ? saturate(abs(dirY) / lenY) : 0.0h;\n"
            @"    lenY *= lenY;\n"
            @"    len += (lenX + lenY) * w;\n"
            @"}\n"
            @"static inline void fsrEasuTapV(thread half3 &aC, thread half &aW, half2 v,\n"
            @"                               half lob, half clp, half3 c) {\n"
            @"    half d2 = min(dot(v, v), clp);\n"
            @"    half wB = 0.4h * d2 - 1.0h;\n"
            @"    half wA = lob * d2 - 1.0h;\n"
            @"    wB *= wB;\n"
            @"    wA *= wA;\n"
            @"    wB = 1.5625h * wB - 0.5625h;\n"
            @"    half w = wB * wA;\n"
            @"    aC += c * w;\n"
            @"    aW += w;\n"
            @"}\n"
            @"static inline half3 fsrEasuPixel(texture2d<half, access::read> img, int2 outPos, constant FsrParams &k) {\n"
            @"    int2 clampedOut = clamp(outPos, int2(0), k.outLast);\n"
            @"    float2 pp = (float2(clampedOut) + 0.5f) * k.inOverOut - 0.5f;\n"
            @"    int2 base = int2(floor(pp));\n"
            @"    half2 f = half2(pp - float2(base));\n"
            @"    int2 lim = k.inLast;\n"
            @"    half3 cb = fsrTapRead(img, base, int2( 0, -1), lim);\n"
            @"    half3 cc = fsrTapRead(img, base, int2( 1, -1), lim);\n"
            @"    half3 ce = fsrTapRead(img, base, int2(-1,  0), lim);\n"
            @"    half3 cf = fsrTapRead(img, base, int2( 0,  0), lim);\n"
            @"    half3 cg = fsrTapRead(img, base, int2( 1,  0), lim);\n"
            @"    half3 ch = fsrTapRead(img, base, int2( 2,  0), lim);\n"
            @"    half3 ci = fsrTapRead(img, base, int2(-1,  1), lim);\n"
            @"    half3 cj = fsrTapRead(img, base, int2( 0,  1), lim);\n"
            @"    half3 ck = fsrTapRead(img, base, int2( 1,  1), lim);\n"
            @"    half3 cl = fsrTapRead(img, base, int2( 2,  1), lim);\n"
            @"    half3 cn = fsrTapRead(img, base, int2( 0,  2), lim);\n"
            @"    half3 co = fsrTapRead(img, base, int2( 1,  2), lim);\n"
            @"    half bL = fsrLuma(cb), cL = fsrLuma(cc), eL = fsrLuma(ce), fL = fsrLuma(cf);\n"
            @"    half gL = fsrLuma(cg), hL = fsrLuma(ch), iL = fsrLuma(ci), jL = fsrLuma(cj);\n"
            @"    half kL = fsrLuma(ck), lL = fsrLuma(cl), nL = fsrLuma(cn), oL = fsrLuma(co);\n"
            @"    half ox = 1.0h - f.x, oy = 1.0h - f.y;\n"
            @"    half2 dir = half2(0.0h);\n"
            @"    half len = 0.0h;\n"
            @"    fsrEasuSet(dir, len, ox * oy, bL, eL, fL, gL, jL);\n"
            @"    fsrEasuSet(dir, len, f.x * oy, cL, fL, gL, hL, kL);\n"
            @"    fsrEasuSet(dir, len, ox * f.y, fL, iL, jL, kL, nL);\n"
            @"    fsrEasuSet(dir, len, f.x * f.y, gL, jL, kL, lL, oL);\n"
            @"    half dirR = dot(dir, dir);\n"
            @"    if (dirR < (1.0h / 32768.0h)) dir = half2(1.0h, 0.0h);\n"
            @"    else dir *= rsqrt(dirR);\n"
            @"    len *= 0.5h;\n"
            @"    len *= len;\n"
            @"    half stretch = 1.0h / max(abs(dir.x), abs(dir.y));\n"
            @"    half2 len2 = half2(1.0h + (stretch - 1.0h) * len, 1.0h - 0.5h * len);\n"
            @"    half lob = 0.5h + ((0.25h - 0.04h) - 0.5h) * len;\n"
            @"    half clp = 1.0h / lob;\n"
            @"    half2 cx = half2(dir.x * len2.x, -dir.y * len2.y);\n"
            @"    half2 cy = half2(dir.y * len2.x,  dir.x * len2.y);\n"
            @"    half2 r0 = -(f.x * cx + f.y * cy);\n"
            @"    half2 rM1 = r0 - cy;\n"
            @"    half2 r1 = r0 + cy;\n"
            @"    half2 r2 = r1 + cy;\n"
            @"    half2 cx2 = cx + cx;\n"
            @"    half3 aC = half3(0.0h);\n"
            @"    half aW = 0.0h;\n"
            @"    fsrEasuTapV(aC, aW, rM1,      lob, clp, cb);\n"
            @"    fsrEasuTapV(aC, aW, rM1 + cx, lob, clp, cc);\n"
            @"    fsrEasuTapV(aC, aW, r0 - cx,  lob, clp, ce);\n"
            @"    fsrEasuTapV(aC, aW, r0,       lob, clp, cf);\n"
            @"    fsrEasuTapV(aC, aW, r0 + cx,  lob, clp, cg);\n"
            @"    fsrEasuTapV(aC, aW, r0 + cx2, lob, clp, ch);\n"
            @"    fsrEasuTapV(aC, aW, r1 - cx,  lob, clp, ci);\n"
            @"    fsrEasuTapV(aC, aW, r1,       lob, clp, cj);\n"
            @"    fsrEasuTapV(aC, aW, r1 + cx,  lob, clp, ck);\n"
            @"    fsrEasuTapV(aC, aW, r1 + cx2, lob, clp, cl);\n"
            @"    fsrEasuTapV(aC, aW, r2,       lob, clp, cn);\n"
            @"    fsrEasuTapV(aC, aW, r2 + cx,  lob, clp, co);\n"
            @"    half3 mn4 = min(min(cf, cg), min(cj, ck));\n"
            @"    half3 mx4 = max(max(cf, cg), max(cj, ck));\n"
            @"    return clamp(aC / max(aW, 1e-4h), mn4, mx4);\n"
            @"}\n"
            @"kernel void fsrFused(texture2d<half, access::read> img [[texture(0)]],\n"
            @"                     texture2d<half, access::write> dst [[texture(1)]],\n"
            @"                     constant FsrParams &k [[buffer(0)]],\n"
            @"                     uint2 tgid [[threadgroup_position_in_grid]],\n"
            @"                     uint2 lid [[thread_position_in_threadgroup]]) {\n"
            @"    threadgroup half3 tile[32][32];\n"
            @"    int2 tileOrigin = int2(tgid) * 30 - 1;\n"
            @"    uint2 lp0 = lid * 2u;\n"
            @"    for (uint dy = 0u; dy < 2u; dy++) {\n"
            @"        for (uint dx = 0u; dx < 2u; dx++) {\n"
            @"            uint2 lp = lp0 + uint2(dx, dy);\n"
            @"            tile[lp.y][lp.x] = fsrEasuPixel(img, tileOrigin + int2(lp), k);\n"
            @"        }\n"
            @"    }\n"
            @"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            @"    half sharp = half(k.sharpness);\n"
            @"    for (uint dy = 0u; dy < 2u; dy++) {\n"
            @"        for (uint dx = 0u; dx < 2u; dx++) {\n"
            @"            uint2 lp = lp0 + uint2(dx, dy);\n"
            @"            int2 outPos = tileOrigin + int2(lp);\n"
            @"            if (lp.x < 1u || lp.x > 30u || lp.y < 1u || lp.y > 30u ||\n"
            @"                outPos.x > k.outLast.x || outPos.y > k.outLast.y) continue;\n"
            @"            half3 e = tile[lp.y][lp.x];\n"
            @"            half3 b = tile[lp.y - 1u][lp.x];\n"
            @"            half3 d = tile[lp.y][lp.x - 1u];\n"
            @"            half3 r = tile[lp.y][lp.x + 1u];\n"
            @"            half3 h = tile[lp.y + 1u][lp.x];\n"
            @"            half bL2 = fsrLuma(b), dL2 = fsrLuma(d), eL2 = fsrLuma(e), rL2 = fsrLuma(r), hL2 = fsrLuma(h);\n"
            @"            half nz = 0.25h * (bL2 + dL2 + rL2 + hL2) - eL2;\n"
            @"            half rMax = max(max(max(bL2, dL2), max(rL2, hL2)), eL2);\n"
            @"            half rMin = min(min(min(bL2, dL2), min(rL2, hL2)), eL2);\n"
            @"            nz = -0.5h * saturate(abs(nz) / max(rMax - rMin, 1.0h / 256.0h)) + 1.0h;\n"
            @"            half3 rMn = min(min(b, d), min(r, h));\n"
            @"            half3 rMx = max(max(b, d), max(r, h));\n"
            @"            half3 hitMin = rMn / max(4.0h * rMx, half3(1.0h / 256.0h));\n"
            @"            half3 hitMax = (1.0h - rMx) / min(4.0h * rMn - 4.0h, half3(-1.0h / 256.0h));\n"
            @"            half3 lobeRGB = max(-hitMin, hitMax);\n"
            @"            half lobe = max(-0.1875h, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0h)) * sharp * nz;\n"
            @"            half3 outColor = saturate((lobe * (b + d + r + h) + e) / (4.0h * lobe + 1.0h));\n"
            @"            dst.write(half4(outColor, 1.0h), uint2(outPos));\n"
            @"        }\n"
            @"    }\n"
            @"}";
        NSError *error = nil;
        id<MTLLibrary> library = [_device newLibraryWithSource:code options:nil error:&error];
        if (library) {
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            desc.computeFunction = [library newFunctionWithName:@"fsrFused"];
            desc.threadGroupSizeIsMultipleOfThreadExecutionWidth = YES;
            desc.maxTotalThreadsPerThreadgroup = 256;
            _fsrPipeline = [_device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        }
        if (!_fsrPipeline) {
            atomic_store(&_fsrFailed, true);
            NSString *why = error.localizedDescription ?: @"no pipeline";
            void (^log)(NSString *) = self.log;
            if (log)
                dispatch_async(dispatch_get_main_queue(), ^{
                    log([@"MD NATIVE screen: FSR 1.0 shader could not be built; falling back to display stretch: "
                         stringByAppendingString:why]);
                });
            return NO;
        }
    }
    NSUInteger outW = output.width, outH = output.height;
    id<MTLTexture> target = output;
    if (!(output.usage & MTLTextureUsageShaderWrite)) {
        if (!_fsrOut || _fsrOut.width != outW || _fsrOut.height != outH || _fsrOut.pixelFormat != output.pixelFormat) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:output.pixelFormat
                                                                                         width:outW height:outH mipmapped:NO];
            d.storageMode = MTLStorageModePrivate;
            d.usage = MTLTextureUsageShaderWrite;
            _fsrOut = [_device newTextureWithDescriptor:d];
            if (!_fsrOut) return NO;
        }
        target = _fsrOut;
    }
    id<MTLComputeCommandEncoder> comp = [buffer computeCommandEncoder];
    if (!comp) return NO;
    // Sharpness exp2(-0.2) ~= 0.87 (AMD FSR 1.0 default: crisp detail without haloing).
    struct { float inOverOut[2]; int32_t inLast[2]; int32_t outLast[2]; float sharpness, pad; } fk = {
        {(float)width / (float)outW, (float)height / (float)outH},
        {(int32_t)width - 1, (int32_t)height - 1},
        {(int32_t)outW - 1, (int32_t)outH - 1},
        0.87f, 0.0f,
    };
    [comp setComputePipelineState:_fsrPipeline];
    [comp setTexture:source atIndex:0];
    [comp setTexture:target atIndex:1];
    [comp setBytes:&fk length:sizeof(fk) atIndex:0];
    [comp dispatchThreadgroups:MTLSizeMake((outW + 29) / 30, (outH + 29) / 30, 1)
         threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [comp endEncoding];
    return target == output || copy_texture(buffer, target, output, outW, outH);
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat scale = self.window.screen.nativeScale ?: UIScreen.mainScreen.nativeScale;
    uint64_t width = (uint64_t)lround(self.bounds.size.width * scale), height = (uint64_t)lround(self.bounds.size.height * scale);
    atomic_store(&_viewPixels, width << 32 | height);
}

// The Scale choice, at once (from the home screen or the HUD menu); a change goes to the session log, for the reports.
- (void)useUpscaler:(int)upscaler {
    if (upscaler < 0 || upscaler >= Upscalers) return;
    if (atomic_exchange(&_upscaler, upscaler) != upscaler)
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: Scale %@ from now", ScaleNames[upscaler]]];
}

- (BOOL)drawableSizeReady:(CGSize)size {
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    if (!atomic_load(&_pendingDrawableSize) && CGSizeEqualToSize(layer.drawableSize, size)) return YES;
    uint64_t key = (uint64_t)size.width << 32 | (uint32_t)size.height;
    if (atomic_exchange(&_pendingDrawableSize, key) != key) {
        dispatch_async(dispatch_get_main_queue(), ^{
            uint64_t expected = key;
            if (atomic_compare_exchange_strong(&self->_pendingDrawableSize, &expected, 0))
                layer.drawableSize = size;
        });
    }
    return NO;
}

- (void)setBenchOutput:(ScreenBenchOutput)output sourceSize:(CGSize)sourceSize targetSize:(CGSize)targetSize {
    _benchSourceSize = sourceSize;
    _benchTargetSize = targetSize;
    os_unfair_lock_lock(&_snapshotLock);
    _snapshotPath = nil;
    os_unfair_lock_unlock(&_snapshotLock);
    atomic_store(&_benchFrames, 0);
    atomic_store(&_benchDrawableNs, 0);
    atomic_store(&_benchCompletionNs, 0);
    atomic_store(&_benchScaleFailed, false);
    atomic_store(&_benchOutput, output);
}

- (NSString *)metalFXCapabilities {
    BOOL spatial = NO, temporal = NO, interpolation = NO;
    if (_device) {
        if (@available(iOS 16.0, *)) {
            spatial = [MTLFXSpatialScalerDescriptor supportsDevice:_device];
            temporal = [MTLFXTemporalScalerDescriptor supportsDevice:_device];
        }
        if (@available(iOS 26.0, *)) {
            Class descriptor = NSClassFromString(@"MTLFXFrameInterpolatorDescriptor");
            interpolation = [descriptor respondsToSelector:@selector(supportsDevice:)] && [descriptor supportsDevice:_device];
        }
    }
    return [NSString stringWithFormat:@"MD NATIVE MetalFX: %@, spatial %@, temporal %@, frame interpolation %@",
            _device.name ?: @"no Metal device", spatial ? @"yes" : @"no", temporal ? @"yes" : @"no",
            interpolation ? @"yes" : @"no"];
}

- (void)failBenchScale:(NSString *)reason {
    if (atomic_exchange(&_benchScaleFailed, true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.log) self.log([@"MD NATIVE FAIL bench: " stringByAppendingString:reason]);
    });
}

- (void)showUnpaced:(BOOL)unpaced {
    atomic_store(&_unpaced, unpaced);
    atomic_store(&_dropped, 0);
}

- (void)snapshotTo:(NSString *)path {
    os_unfair_lock_lock(&_snapshotLock);
    _snapshotPath = [path copy];
    os_unfair_lock_unlock(&_snapshotLock);
}

static void write_png(id<MTLBuffer> pixels, unsigned width, unsigned height, NSUInteger rowBytes, NSString *path) {
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(pixels.contents, width, height, 8, rowBytes, rgb,
                                                 kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef image = context ? CGBitmapContextCreateImage(context) : NULL;
    if (image) [UIImagePNGRepresentation([UIImage imageWithCGImage:image]) writeToFile:path atomically:YES];
    if (image) CGImageRelease(image);
    if (context) CGContextRelease(context);
    CGColorSpaceRelease(rgb);
}

- (void)setHUDFrameTracking:(BOOL)enabled {
    os_unfair_lock_lock(&_hudFrameLock);
    unsigned epoch = atomic_load(&_hudEpoch);
    if ((epoch & 1) != enabled) {
        _hudFrames = (PerformanceFrameSample){0};
        _hudLastPresent = 0;
        atomic_store(&_hudEpoch, epoch + 1);
    }
    os_unfair_lock_unlock(&_hudFrameLock);
}

- (PerformanceFrameSample)takeHUDFrameSample {
    os_unfair_lock_lock(&_hudFrameLock);
    PerformanceFrameSample sample = _hudFrames;
    _hudFrames = (PerformanceFrameSample){0};
    os_unfair_lock_unlock(&_hudFrameLock);
    return sample;
}

- (void)startQuayTrace {
    os_unfair_lock_lock(&_hudFrameLock);
    _quayFrames = [NSMutableData dataWithCapacity:120 * 120 * sizeof(QuayFrame)];
    atomic_store(&_traceQuay, true);
    os_unfair_lock_unlock(&_hudFrameLock);
}

- (NSData *)finishQuayTrace {
    atomic_store(&_traceQuay, false);
    os_unfair_lock_lock(&_hudFrameLock);
    NSData *frames = _quayFrames;
    _quayFrames = nil;
    os_unfair_lock_unlock(&_hudFrameLock);
    return frames;
}

- (uint64_t)hudGPUBusyNanoseconds {
    os_unfair_lock_lock(&gpu_lock);
    uint64_t total = gpu_busy_ns;
    os_unfair_lock_unlock(&gpu_lock);
    return total;
}

- (void)trackHUDDrawable:(id<MTLDrawable>)drawable {
    unsigned epoch = atomic_load_explicit(&_hudEpoch, memory_order_relaxed);
    if (!(epoch & 1)) return;
    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        double now = shown.presentedTime;
        if (now <= 0) return;
        os_unfair_lock_lock(&self->_hudFrameLock);
        if (epoch == atomic_load(&self->_hudEpoch) && now > self->_hudLastPresent) {
            self->_hudFrames.frames++;
            if (self->_hudLastPresent) {
                double interval = now - self->_hudLastPresent;
                self->_hudFrames.intervals++;
                self->_hudFrames.intervalSeconds += interval;
                self->_hudFrames.longestSeconds = MAX(interval, self->_hudFrames.longestSeconds);
            }
            self->_hudLastPresent = now;
        }
        os_unfair_lock_unlock(&self->_hudFrameLock);
    }];
}

// A game frame shown without made frames, at the rate frames are shown (_frameRate): the game is paced to it.
// On a 60 Hz panel at full rate, Vulkan already paces the producer and the next refresh is the earliest slot.
// A cap the refresh is not a whole multiple of (90 while the screen keeps 120 Hz): the next refresh too, the
// guest pacing the frames (a minimum of 1/90 s would wait two refreshes each, 60 a second).
- (void)presentPaced:(id<CAMetalDrawable>)drawable in:(id<MTLCommandBuffer>)buffer {
    long hz = atomic_load(&_frameRate), refresh = atomic_load(&_refreshRate);
    if (_fastestRate == 60 && hz == 60) [buffer presentDrawable:drawable];
    else if (hz < refresh && refresh % hz) [buffer presentDrawable:drawable afterMinimumDuration:1.0 / (double)refresh];
    else if (hz < refresh) [buffer presentDrawable:drawable afterMinimumDuration:((double)refresh / (double)hz - 0.5) / (double)refresh];
    else [buffer presentDrawable:drawable afterMinimumDuration:1.0 / (double)hz];
}

- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height {
    double entered = atomic_load_explicit(&_traceQuay, memory_order_relaxed) ? CACurrentMediaTime() : 0;
    ScreenBenchOutput mode = atomic_load(&_benchOutput);
    if (!_device || texture.device != _device || texture.width < width || texture.height < height) {
        if (mode) [self failBenchScale:@"the swapchain texture is incompatible with the direct presenter"];
        return NO;
    }
    if (texture.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB &&
        (texture.usage & MTLTextureUsagePixelFormatView)) {
        texture = [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    }
    if (!texture || texture.pixelFormat != MTLPixelFormatBGRA8Unorm) {
        if (mode) [self failBenchScale:@"the swapchain texture is incompatible with the direct presenter"];
        return NO;
    }
    atomic_store(&_directAt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    double arrived = CACurrentMediaTime();  // the intervals between game frames (queueReport); a pause is no interval
    os_unfair_lock_lock(&_cadenceLock);
    if (_arrivedAt > 0 && arrived > _arrivedAt && arrived - _arrivedAt < 0.25) {
        double gap = arrived - _arrivedAt;
        _arrivalSum += gap;
        _arrivalSquares += gap * gap;
        _arrivals++;
    }
    _arrivedAt = arrived;
    os_unfair_lock_unlock(&_cadenceLock);
    KeepUpGameFrame(self.benchFrameRate || atomic_load(&_unpaced) ? 0
                    : atomic_load(&_generate)                  ? atomic_load(&_gameRate)
                                                              : atomic_load(&_frameRate));
    if (!atomic_exchange(&_rateWanted, true)) dispatch_async(dispatch_get_main_queue(), ^{ [self askForFastRefresh]; });
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    CGSize size = CGSizeMake(width, height);
    int upscaler = atomic_load(&_upscaler);
    CGSize output = mode ? _benchTargetSize : [self outputFor:width height:height texture:texture upscaler:upscaler];
    if (mode) {
        if (!CGSizeEqualToSize(size, _benchSourceSize)) {
            [self failBenchScale:[NSString stringWithFormat:@"unexpected input texture %ux%u, expected %.0fx%.0f",
                                  width, height, _benchSourceSize.width, _benchSourceSize.height]];
            return YES;
        }
        if (mode == ScreenBenchOutputNative && !CGSizeEqualToSize(size, output)) {
            [self failBenchScale:@"the native copy requires equal render and output dimensions"];
            return YES;
        }
    }
    _directSize = size;
    _outputSize = output;
    if (!CGSizeEqualToSize(self.frameSize, size)) self.frameSize = size;
    if (![self drawableSizeReady:output]) return YES;
    // Unpaced (the bench), a frame the display cannot take at once is dropped rather than waited for: one handed over
    // and not yet on screen is the most, so a drawable is always free.
    BOOL unpaced = atomic_load(&_unpaced);
    if (unpaced && atomic_load(&_waiting) > 0) {
        atomic_fetch_add(&_dropped, 1);
        atomic_fetch_add(&_directFrames, 1);
        if (mode) atomic_fetch_add(&_benchFrames, 1);
        return YES;
    }
    if (atomic_load(&_generate) && !unpaced && mode == ScreenBenchOutputDefault) {
        [self presentGenerating:texture width:width height:height output:output tracing:entered];
        return YES;
    }
    uint64_t drawableStart = mode ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    double beforeDrawable = entered ? CACurrentMediaTime() : 0;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    double acquired = entered ? CACurrentMediaTime() : 0;
    uint64_t drawableNs = mode ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - drawableStart : 0;
    if (!drawable || drawable.texture.width != output.width || drawable.texture.height != output.height) {
        if (mode) atomic_fetch_add(&_benchFrames, 1);
        return YES;
    }
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    BOOL scaled = NO, fsrScaled = NO;
    if (mode == ScreenBenchOutputLinear) {
        if (![self linearScale:texture width:width height:height to:drawable.texture in:buffer]) {
            [self failBenchScale:@"could not encode bilinear scaling"];
            return YES;
        }
    } else if (mode == ScreenBenchOutputMetalFX || output.width != width || output.height != height) {
        if (!mode && upscaler == UpscalerFSR) {
            fsrScaled = [self fsrScale:texture width:width height:height to:drawable.texture in:buffer];
            if (!fsrScaled) {
                atomic_store(&_upscaler, UpscalerLinear);
                return YES;
            }
        } else {
            if (@available(iOS 16.0, *)) scaled = [self upscale:texture width:width height:height to:drawable.texture in:buffer];
            if (!scaled) {
                if (mode) {
                    [self failBenchScale:[NSString stringWithFormat:
                        @"MetalFX could not encode %ux%u to %lux%lu (texture usages 0x%lx/0x%lx)",
                        width, height, (unsigned long)drawable.texture.width, (unsigned long)drawable.texture.height,
                        (unsigned long)texture.usage, (unsigned long)drawable.texture.usage]];
                    return YES;
                }
                // MetalFX would not take these textures: the frame is copied as it is from the next one on.
                atomic_store(&_upscaler, UpscalerLinear);
                void (^log)(NSString *) = self.log;
                if (log)
                    dispatch_async(dispatch_get_main_queue(), ^{
                        log(@"MD NATIVE screen: MetalFX would not take the game's frames; the display stretches them");
                    });
                return YES;
            }
        }
    } else if (!(mode ? copy_texture(buffer, texture, drawable.texture, width, height)
                      : [self placeFrame:texture width:width height:height to:drawable.texture in:buffer])) {
        if (mode) [self failBenchScale:@"could not encode the native frame copy"];
        return YES;
    }
    os_unfair_lock_lock(&_snapshotLock);
    NSString *snapshot = _snapshotPath;
    _snapshotPath = nil;
    os_unfair_lock_unlock(&_snapshotLock);
    id<MTLTexture> captured = mode ? drawable.texture : texture;
    unsigned pngW = mode ? (unsigned)output.width : width, pngH = mode ? (unsigned)output.height : height;
    NSUInteger rowBytes = ((NSUInteger)pngW * 4 + 255) & ~(NSUInteger)255;
    id<MTLBuffer> pixels = snapshot ? [_device newBufferWithLength:rowBytes * pngH
                                                           options:MTLResourceStorageModeShared] : nil;
    if (mode && snapshot && !pixels) [self failBenchScale:@"could not allocate the output capture"];
    if (pixels) {
        id<MTLBlitCommandEncoder> copy = [buffer blitCommandEncoder];
        if (mode && !copy) [self failBenchScale:@"could not encode the output capture"];
        [copy copyFromTexture:captured sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(pngW, pngH, 1) toBuffer:pixels destinationOffset:0
       destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * pngH];
        [copy endEncoding];
    }
    if (entered) {
        double encoded = CACurrentMediaTime();
        [drawable addPresentedHandler:^(id<MTLDrawable> displayed) {
            QuayFrame frame = {entered, beforeDrawable, acquired, encoded, displayed.presentedTime};
            if (frame.shown <= 0) return;
            os_unfair_lock_lock(&self->_hudFrameLock);
            [self->_quayFrames appendBytes:&frame length:sizeof(frame)];
            os_unfair_lock_unlock(&self->_hudFrameLock);
        }];
    }
    if (unpaced) {
        _Atomic int *waiting = &_waiting;
        atomic_fetch_add(waiting, 1);
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) { atomic_fetch_sub(waiting, 1); }];
        [buffer presentDrawable:drawable];
    } else {
        [self trackHUDDrawable:drawable];
        [self watchQueue:drawable entered:arrived ahead:0 hold:1.0 / (double)MAX(atomic_load(&_frameRate), 1)
                   drain:!mode];
        [self presentPaced:drawable in:buffer];
    }
    [buffer commit];
    uint64_t completionStart = mode ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    [buffer waitUntilCompleted];  // the guest may draw into its image again once this returns
    if (mode) {
        uint64_t completionNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - completionStart;
        if (buffer.status != MTLCommandBufferStatusCompleted) {
            [self failBenchScale:buffer.error.localizedDescription ?: @"the GPU failed the output command buffer"];
            return YES;
        }
        atomic_fetch_add(&_benchDrawableNs, drawableNs);
        atomic_fetch_add(&_benchCompletionNs, completionNs);
        atomic_fetch_add(&_benchFrames, (UINT64_C(1) << 32) + 1);
    }
    if (scaled) atomic_fetch_add(&_scaledFrames, 1);
    if (fsrScaled) atomic_fetch_add(&_fsrFrames, 1);
    if (buffer.GPUEndTime > buffer.GPUStartTime)
        atomic_fetch_add(&_copyNs, (uint64_t)((buffer.GPUEndTime - buffer.GPUStartTime) * 1e9));
    atomic_fetch_add(&_directFrames, 1);
    if (pixels)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ write_png(pixels, pngW, pngH, rowBytes, snapshot); });
    return YES;
}

- (NSString *)checkFrameGeneration:(CGSize)size picture:(NSString *)path passed:(BOOL *)passed {
    *passed = NO;
    NSString *error = nil;
    if (!_generator) _generator = [FrameGenerator generatorWithDevice:_device error:&error];
    if (!_generator) {
        _generatorCheck = [@"frame generation check: " stringByAppendingString:error ?: @"no generator"];
        return _generatorCheck;
    }
    UIImage *image = path ? [UIImage imageWithContentsOfFile:path] : nil;
    NSString *report = [_generator checkWithQueue:_commands width:(unsigned)size.width height:(unsigned)size.height
                                          picture:image.CGImage budget:4.0 passed:passed];
    if (_generator.checkProbeUs > 0)
        [NSUserDefaults.standardUserDefaults setDouble:_generator.checkProbeUs forKey:@"frameGenerationCheckProbeUs"];
    _generatorCheck = image ? report : [report stringByAppendingString:@" (on made-up blocks: no saved frame)"];
    return _generatorCheck;
}

- (void)checkFrameGenerationAside:(CGSize)size picture:(NSString *)path done:(void (^)(NSString *report, BOOL passed))done {
    // Its own queue, so a session starting meanwhile does not wait behind it; the picture read now, before a session
    // deletes it.
    id<MTLDevice> device = _device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    NSData *data = path ? [NSData dataWithContentsOfFile:path] : nil;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *error = nil, *report = nil;
        BOOL passed = NO;
        FrameGenerator *checker = queue ? [FrameGenerator generatorWithDevice:device error:&error] : nil;
        if (!checker) {
            report = [@"frame generation check: " stringByAppendingString:error ?: @"no generator"];
        } else {
            UIImage *image = data ? [UIImage imageWithData:data] : nil;
            report = [checker checkWithQueue:queue width:(unsigned)size.width height:(unsigned)size.height
                                     picture:image.CGImage budget:INFINITY passed:&passed];
            if (checker.checkProbeUs > 0)
                [NSUserDefaults.standardUserDefaults setDouble:checker.checkProbeUs forKey:@"frameGenerationCheckProbeUs"];
            report = [report stringByAppendingString:image ? [@" (on " stringByAppendingFormat:@"%@)", path.lastPathComponent]
                                                           : @" (on made-up blocks: no saved frame)"];
        }
        dispatch_async(dispatch_get_main_queue(), ^{ done(report, passed); });
    });
}

- (void)useWideSearch:(BOOL)wide hold:(BOOL)hold {
    BOOL wasWide = atomic_exchange(&_wideSearch, wide), wasHold = atomic_exchange(&_hold, hold);
    if (wasWide != wide || wasHold != hold)
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation's wide search %@, hold %@ from now",
                                              wide ? @"on" : @"off", hold ? @"on" : @"off"]];
}

- (BOOL)wideSearch { return atomic_load(&_wideSearch); }
- (BOOL)hold { return atomic_load(&_hold); }

- (void)useShortQueue:(BOOL)on {
    if (atomic_exchange(&_shortQueue, on) != on)
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: short screen queue %@ from now", on ? @"on" : @"off"]];
}

- (BOOL)generateFrames:(BOOL)generate screenRate:(NSInteger)screenRate cycle:(BOOL)cycle {
    if (generate && !_generator) {
        NSString *error = nil;
        _generator = [FrameGenerator generatorWithDevice:_device error:&error];
        if (!_generator) [self note:[@"MD NATIVE screen: no frame generation: " stringByAppendingString:error ?: @"?"]];
    }
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    atomic_store(&_wideSearch, [defaults boolForKey:FrameGenWideKey]);
    atomic_store(&_hold, [defaults boolForKey:FrameGenHoldKey]);
    for (int i = 0; i < GenerationOff; i++)
        for (int slot = 0; slot < 8; slot++) _worstCost[i][slot] = -1;
    atomic_store(&_dumpFloorMicro, 0);
    atomic_store(&_lastCostMicro, 0);
    // Playing, the multiplier chosen (auto starts at 2): the engine started the game at the screen's rate divided by
    // it (MD_DISPLAY_HZ). The bench makes one frame between each two, as always.
    int multiplier = cycle ? 2 : (int)PinguinFrameGenerationMultiplier();
    long shown = MAX((long)screenRate, 2);
    int factor = (int)PinguinFactor(shown, multiplier);
    atomic_store(&_screenRate, shown);
    atomic_store(&_screenRateWanted, 0);
    atomic_store(&_multiplier, multiplier);
    atomic_store(&_factor, factor);
    atomic_store(&_factorWanted, -1);
    atomic_store(&_startNoted, NO);
    _pacedOff = NO;
    atomic_store(&_gameRate, generate ? (long)PinguinGameRate(shown, factor) : (long)screenRate);
    [self restartAuto:0];
    if (!generate || cycle) md_native_set_pace(0);
    _generationReports = 0;
    for (int i = 0; i < GenerationOff; i++) atomic_store(&_dumps[i], 0);
    _madeSinceProbe = 0;
    _lastDumpAt = 0;
    _lastGameFrameAt = 0;
    _presenterLeftAt = 0;
    atomic_store(&_presenterIdleNs, 0);
    atomic_store(&_sharedMilli, 0);
    atomic_store(&_generationCycles, cycle);
    atomic_store(&_generationMode, cycle ? 0 : (int)PinguinFrameGenerationPreset());
    atomic_store(&_generate, generate && _generator != nil);
    return !generate || _generator != nil;
}

- (BOOL)generating { return atomic_load(&_generate); }
- (int)multiplier { return atomic_load(&_multiplier); }
- (int)factor { return atomic_load(&_factor); }

- (void)useMultiplier:(int)multiplier {
    if (multiplier != 0 && (multiplier < 2 || multiplier > 4)) multiplier = 2;
    atomic_store(&_multiplier, multiplier);
    if (atomic_load(&_generate) && !atomic_load(&_generationCycles)) atomic_store(&_factorWanted, multiplier);
}

- (void)useShownRate:(long)rate {
    if (rate < 24 || rate > _fastestRate) rate = _fastestRate;
    if (atomic_load(&_generate) && !atomic_load(&_generationCycles)) atomic_store(&_screenRateWanted, rate);
}

// A line for the log from any thread (the screen's log block runs on the main thread).
- (void)note:(NSString *)line {
    void (^log)(NSString *) = self.log;
    if (log) dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
}

static NSString *heat_name(void) {
    static NSString *const names[] = {@"nominal", @"fair", @"serious", @"critical"};
    NSInteger state = NSProcessInfo.processInfo.thermalState;
    return state >= 0 && state <= 3 ? names[state] : @"unknown";
}

// Auto's windows start over (a new setting or factor); the next try at fewer frames is `wait` seconds away.
- (void)restartAuto:(double)wait {
    _windowStart = 0;
    _windowFrames = _slowWindows = _heldWindows = 0;
    _windowBroken = _tryingFewer = NO;
    _autoWait = wait > 0 ? wait : AutoFirstWait;
    _tryFewerAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)(_autoWait * 1e9);
}

// The presenter thread: from the next frame, `factor` frames are shown for each of the game's, and the game is paced
// to the screen's rate divided by it; with made frames off in the HUD menu (_pacedOff), to the screen's rate itself,
// as without frame generation, the factor kept for when they are on again. Logged with why.
- (void)changeFactor:(int)factor because:(NSString *)why {
    long shown = atomic_load(&_screenRate);
    factor = (int)PinguinFactor(shown, factor);
    int was = atomic_exchange(&_factor, factor);
    long rate = _pacedOff ? shown : (long)PinguinGameRate(shown, factor);
    atomic_store(&_gameRate, rate);
    _gameInterval = 0;
    _windowStart = 0;
    md_native_set_pace((unsigned)rate);
    int multiplier = atomic_load(&_multiplier);
    if (_pacedOff) {
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation off: the game is paced to %ld "
                                              @"frames a second, the rate shown, and none are made (x%d %@ when they "
                                              @"are on again; the screen refreshing %ld times a second); %@; heat %@",
                                              rate, factor, multiplier ? @"chosen" : @"auto",
                                              atomic_load(&_refreshRate), why, heat_name()]];
        return;
    }
    [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation x%d -> x%d (%@): the game is paced to %ld "
                                          @"frames a second, %d made between each two of its frames, for %ld shown a "
                                          @"second (the screen refreshing %ld times a second); %@; heat %@",
                                          was, factor, multiplier ? @"chosen" : @"auto", rate, factor - 1, shown,
                                          atomic_load(&_refreshRate), why, heat_name()]];
}

// The presenter thread, at each game frame while playing: a setting chosen since the last frame, then auto's choice.
// Auto adds a frame when the game drew under 90% of its rate for two windows of a second in a row, and after a while
// (AutoFirstWait, doubled after each try that failed, up to AutoLongestWait) tries one frame fewer, unless the phone is
// hot (serious or critical): kept if the game holds the higher rate for three windows, given up at its first window
// under it. Windows with a break (a frame 150 ms or more after the one before) do not count, and a break of half a
// second or more (loading a world, a pause, the app in the background) starts auto over from x2: what came before
// says nothing of what comes next. Minecraft caps its menus at 30 frames a second, which takes auto to x4 there.
// gap: seconds since the game's frame before, 0 for its first; mode: the GenerationMode this frame is shown with.
- (void)pace:(uint64_t)now gap:(double)gap mode:(int)mode {
    // The setting the session starts with, in the session's log (the line on the home screen is written before the
    // log file is open): the changes that follow are logged from it.
    if (!atomic_exchange(&_startNoted, YES)) {
        int factor = atomic_load(&_factor), mode = atomic_load(&_generationMode);
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation x%d (%@) from the game's first "
                                              @"frame: the game is paced to %ld frames a second, %d made between each "
                                              @"two of its frames, for %ld shown a second (the screen refreshing %ld "
                                              @"times a second); preset %@; wide search %@, hold %@; scale %@; heat %@",
                                              factor, atomic_load(&_multiplier) ? @"chosen" : @"auto, which starts at x2",
                                              atomic_load(&_gameRate), factor - 1, atomic_load(&_screenRate),
                                              atomic_load(&_refreshRate),
                                              mode >= 0 && mode < GenerationModes ? GenerationNames[mode] : @"?",
                                              atomic_load(&_wideSearch) ? @"on" : @"off",
                                              atomic_load(&_hold) ? @"on" : @"off",
                                              ({ int u = atomic_load(&_upscaler); u >= 0 && u < Upscalers ? ScaleNames[u] : @"MetalFX"; }),
                                              heat_name()]];
    }
    // Made frames off in the HUD menu: the game is paced to the rate shown, as in a session without frame generation
    // (build 255; it kept its rate before), until a preset is chosen again: then to that rate divided by the factor,
    // which Off leaves as it was.
    BOOL off = mode == GenerationOff;
    if (off != _pacedOff) {
        _pacedOff = off;
        [self restartAuto:0];
        [self changeFactor:atomic_load(&_factor)
                   because:off ? @"made frames off in the menu" : @"made frames on again in the menu"];
        return;
    }
    long shownWanted = atomic_exchange(&_screenRateWanted, 0);
    if (shownWanted) {
        atomic_store(&_screenRate, shownWanted);
        dispatch_async(dispatch_get_main_queue(), ^{ [self askForFastRefresh]; });
        [self restartAuto:0];
        [self changeFactor:atomic_load(&_factor)
                   because:[NSString stringWithFormat:@"%ld frames a second to show, set in the menu", shownWanted]];
        return;
    }
    int wanted = atomic_exchange(&_factorWanted, -1);
    if (wanted >= 0) {
        int factor = wanted ?: atomic_load(&_factor);
        [self restartAuto:0];
        [self changeFactor:factor because:wanted ? @"set in the menu"
                                                 : @"auto set in the menu: it starts from the frames made now"];
        return;
    }
    // Nothing for auto to choose with a multiplier chosen, or with made frames off (the game paced to the rate shown).
    if (atomic_load(&_multiplier) != 0 || _pacedOff) {
        _windowStart = 0;
        return;
    }
    if (gap >= 0.5) {
        int factor = atomic_load(&_factor);
        [self restartAuto:0];
        if (factor != 2)
            [self changeFactor:2
                       because:[NSString stringWithFormat:@"the game stopped for %.1f s (loading or a pause): auto "
                                                          @"starts again from x2", gap]];
        return;
    }
    BOOL joined = gap > 0 && gap < 0.15;
    if (!_windowStart) {
        _windowStart = now;
        _windowFrames = 0;
        _windowBroken = NO;
        return;
    }
    _windowFrames++;
    if (!joined) _windowBroken = YES;
    double seconds = (now - _windowStart) / 1e9;
    if (seconds < 1.0) return;
    double rate = _windowFrames / seconds;
    BOOL broken = _windowBroken;
    _windowStart = now;
    _windowFrames = 0;
    _windowBroken = NO;
    if (broken) return;
    int factor = atomic_load(&_factor);
    double cap = (double)atomic_load(&_screenRate) / factor;
    BOOL slow = rate < cap * 0.9;
    if (_tryingFewer) {
        if (slow) {
            _tryingFewer = NO;
            _autoWait = MIN(_autoWait * 2, AutoLongestWait);
            _tryFewerAt = now + (uint64_t)(_autoWait * 1e9);
            [self changeFactor:factor + 1
                       because:[NSString stringWithFormat:@"the game drew %.1f frames a second trying x%d, under %.0f; "
                                                          @"next try in %.0f s", rate, factor, cap * 0.9, _autoWait]];
        } else if (++_heldWindows >= 3) {
            _tryingFewer = NO;
            _autoWait = AutoFirstWait;
            _tryFewerAt = now + (uint64_t)(_autoWait * 1e9);
            [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation x%d (auto): the game holds %.1f "
                                                  @"frames a second, staying", factor, rate]];
        }
        return;
    }
    if (slow) {
        if (factor < PinguinFactor(atomic_load(&_screenRate), 4) && ++_slowWindows >= 2) {
            _slowWindows = 0;
            _tryFewerAt = now + (uint64_t)(_autoWait * 1e9);
            [self changeFactor:factor + 1
                       because:[NSString stringWithFormat:@"the game drew %.1f frames a second, under %.0f",
                                                          rate, cap * 0.9]];
        }
        return;
    }
    _slowWindows = 0;
    if (factor > 2 && now >= _tryFewerAt && NSProcessInfo.processInfo.thermalState < NSProcessInfoThermalStateSerious) {
        _tryingFewer = YES;
        _heldWindows = 0;
        [self changeFactor:factor - 1
                   because:[NSString stringWithFormat:@"trying whether the game holds %.0f frames a second (it drew "
                                                      @"%.1f of %.0f)", (double)atomic_load(&_screenRate) / (factor - 1), rate, cap]];
    }
}

- (int)shownGeneration { return atomic_load(&_generationMode); }
- (void)setShownGeneration:(int)mode {
    if (!atomic_load(&_generationCycles) && mode >= 0 && mode < GenerationModes) atomic_store(&_generationMode, mode);
}

- (NSString *)frameGenerationCheck { return atomic_load(&_generate) ? _generatorCheck : nil; }

// The frame (or one made between two) into the drawable: copied or sharpened (placeFrame:), or enlarged by FSR 1.0 or
// MetalFX into a larger drawable.
- (BOOL)show:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height to:(id<CAMetalDrawable>)drawable
          in:(id<MTLCommandBuffer>)buffer {
    if (drawable.texture.width == width && drawable.texture.height == height)
        return [self placeFrame:source width:width height:height to:drawable.texture in:buffer];
    if (atomic_load(&_upscaler) == UpscalerFSR) {
        if ([self fsrScale:source width:width height:height to:drawable.texture in:buffer]) {
            atomic_fetch_add(&_fsrFrames, 1);
            return YES;
        }
        return NO;
    }
    if (@available(iOS 16.0, *)) {
        if ([self upscale:source width:width height:height to:drawable.texture in:buffer]) {
            atomic_fetch_add(&_scaledFrames, 1);
            return YES;
        }
    }
    return NO;
}

- (void)timeCopy:(id<MTLCommandBuffer>)buffer {
    _Atomic uint64_t *ns = &_copyNs;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.GPUEndTime > done.GPUStartTime) atomic_fetch_add(ns, (uint64_t)((done.GPUEndTime - done.GPUStartTime) * 1e9));
    }];
}

// Frame generation's copy (0) or a made frame's work (1): its GPU span goes to _spanNs.
- (void)timeSpan:(int)which buffer:(id<MTLCommandBuffer>)buffer {
    _Atomic uint64_t *ns = &_spanNs[which];
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.GPUEndTime > done.GPUStartTime) atomic_fetch_add(ns, (uint64_t)((done.GPUEndTime - done.GPUStartTime) * 1e9));
    }];
}

static NSUInteger pixel_row_bytes(unsigned width) { return ((NSUInteger)width * 4 + 255) & ~(NSUInteger)255; }

// Encodes copies of the textures' top-left width x height (BGRA) into new shared buffers, rows pixel_row_bytes apart;
// nil when they could not all be made.
- (NSArray<id<MTLBuffer>> *)copyOut:(NSArray<id<MTLTexture>> *)textures width:(unsigned)width height:(unsigned)height
                                 in:(id<MTLCommandBuffer>)buffer {
    NSUInteger rowBytes = pixel_row_bytes(width);
    NSMutableArray<id<MTLBuffer>> *pixels = [NSMutableArray array];
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    if (!blit) return nil;
    for (id<MTLTexture> texture in textures) {
        id<MTLBuffer> bytes = [_device newBufferWithLength:rowBytes * height options:MTLResourceStorageModeShared];
        if (!bytes) break;
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toBuffer:bytes destinationOffset:0
       destinationBytesPerRow:rowBytes destinationBytesPerImage:rowBytes * height];
        [pixels addObject:bytes];
    }
    [blit endEncoding];
    return pixels.count == textures.count ? pixels : nil;
}

// PNG files of the textures' top-left width x height, written once the buffer has completed.
- (void)save:(NSArray<id<MTLTexture>> *)textures to:(NSArray<NSString *> *)paths width:(unsigned)width
      height:(unsigned)height in:(id<MTLCommandBuffer>)buffer {
    NSArray<id<MTLBuffer>> *pixels = [self copyOut:textures width:width height:height in:buffer];
    if (!pixels) return;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status != MTLCommandBufferStatusCompleted) return;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            for (NSUInteger i = 0; i < pixels.count; i++)
                write_png(pixels[i], width, height, pixel_row_bytes(width), paths[i]);
        });
    }];
}

// With dumpDirectory set: the two game frames a made frame came from and the made frame as shown, kept for the made
// frames that matched worst (FrameGenTotals cost: where generation goes wrong), DumpsEach of each preset on the bench
// (Bench-fg-*.png), DumpsPlaying while playing (Play-fg-<preset>-x<n>-<slot>-*.png, the last of the frames made between
// the two: at 2/3 of the way with x3). A candidate is copied at most every DumpEvery seconds, when the frame before
// matched no better than the best-matched one kept; once it is known to match worse (and to have moved 3 px or more, not
// a cut), its files replace that one's, or fill a free slot, and a line in the log gives its numbers. Only frames made
// with motion carried from earlier ones are taken (WarmFrames since the generator last started over: the first after a
// start shows what playing rarely does). Encoded in a command buffer of its own after the made frame's.
enum { DumpsEach = 2, DumpsPlaying = 6, WarmFrames = 30 };
static const double DumpEvery = 0.5;
- (void)dumpFrom:(FrameGenerator *)generator made:(id<MTLTexture>)made mode:(int)mode factor:(int)factor
           width:(unsigned)width height:(unsigned)height {
    id<MTLTexture> previous = generator.previous, latest = generator.latest;
    NSString *directory = self.dumpDirectory;
    if (!previous || !latest || !directory || mode < 0 || mode >= GenerationOff) return;
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    NSArray<id<MTLBuffer>> *pixels = [self copyOut:@[previous, made, latest] width:width height:height in:buffer];
    // The made frame's totals, copied before the generator uses their buffer again.
    id<MTLBuffer> totals = [_device newBufferWithLength:FrameGenTotalsBytes options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = pixels && totals ? [buffer blitCommandEncoder] : nil;
    if (!blit) return;  // the buffer is dropped unsent
    [blit copyFromBuffer:generator.lastTotals sourceOffset:0 toBuffer:totals destinationOffset:0 size:FrameGenTotalsBytes];
    [blit endEncoding];
    NSArray<NSString *> *parts = @[@"1-before", @"2-shown", @"3-after"];
    BOOL cycle = atomic_load(&_generationCycles);
    NSString *name = cycle ? [@"Bench-fg-" stringByAppendingString:GenerationNames[mode]]
                           : [NSString stringWithFormat:@"Play-fg-%@-x%d", GenerationNames[mode], factor];
    int slots = cycle ? DumpsEach : DumpsPlaying;
    BOOL wide = generator.wide, hold = generator.hold;
    atomic_store(&_dumping, YES);
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        FrameGenTotals t = [FrameGenerator totalsIn:totals];
        // The slot to fill: a free one, else the best-matched; only for a frame that matched worse.
        int slot = 0;
        for (int i = 1; i < slots; i++)
            if (self->_worstCost[mode][i] < self->_worstCost[mode][slot]) slot = i;
        if (done.status != MTLCommandBufferStatusCompleted || t.cut || t.motion < 3.0 ||
            t.cost <= self->_worstCost[mode][slot]) {
            atomic_store(&self->_dumping, NO);
            return;
        }
        self->_worstCost[mode][slot] = t.cost;
        double least = INFINITY;
        for (int i = 0; i < slots; i++) least = MIN(least, self->_worstCost[mode][i]);
        atomic_store(&self->_dumpFloorMicro, least > 0 ? (uint64_t)(least * 1e6) : 0);
        atomic_fetch_add(&self->_dumps[mode], 1);
        [self note:[NSString stringWithFormat:@"MD NATIVE screen: frame generation dump %@-%d: match %.4f, motion %.1f px "
                                              @"(largest %.0f), %.1f%% of the coarse cells 128 px or more%@; wide search "
                                              @"%@, hold %@", name, slot + 1, t.cost, t.motion, t.peak, t.far * 100,
                                              t.held ? @", held (the later game frame shown)" : @"", wide ? @"on" : @"off",
                                              hold ? @"on" : @"off"]];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            for (NSUInteger i = 0; i < pixels.count; i++) {
                NSString *file = [NSString stringWithFormat:@"%@-%d-%@.png", name, slot + 1, parts[i]];
                write_png(pixels[i], width, height, pixel_row_bytes(width),
                          [directory stringByAppendingPathComponent:file]);
            }
            atomic_store(&self->_dumping, NO);
        });
    }];
    [buffer commit];
}

// When the display showed each frame: the intervals before game frames and before made ones, and how long a game frame
// took from the presenter to the screen.
- (void)watchShown:(id<MTLDrawable>)drawable made:(BOOL)made entered:(double)entered {
    [drawable addPresentedHandler:^(id<MTLDrawable> done) {
        double at = done.presentedTime;
        os_unfair_lock_lock(&self->_cadenceLock);
        if (at <= 0) {
            self->_notShown++;
        } else {
            if (self->_lastShownAt > 0 && at > self->_lastShownAt) {
                double gap = at - self->_lastShownAt;
                self->_gapSum[made] += gap;
                self->_gapCount[made]++;
                self->_gapMax = MAX(self->_gapMax, gap);
                self->_gapMin = self->_gapMin > 0 ? MIN(self->_gapMin, gap) : gap;
                if (gap > 0.025) self->_gapLong++;
            }
            self->_lastShownAt = MAX(self->_lastShownAt, at);
            if (!made) {
                self->_latencySum += at - entered;
                self->_latencyCount++;
            }
        }
        os_unfair_lock_unlock(&self->_cadenceLock);
    }];
}

// When a game frame reached the screen (build 255): how long after it came, and how many shown frames were ahead of
// it then, each a hold of lag: its time over a shown frame's hold, less the holds it waited behind for the same game
// frame (`ahead`: the made frames, or the game frame before when none was made). Normal steady-state latency includes
// ~30-40 ms of presenter GPU time plus CoreAnimation scanout across both 60 Hz and 120 Hz, so a frame only counts as
// backed up when waited >= 3 AND the excess beyond the made frames (`late - ahead * hold`) is at least 50 ms. With 6
// of the last 8 game frames backed up, the short queue on, and at least 1.5 s since the last drain, the game's
// schedule moves one hold later (md_native_delay_pace): the screen shows a waiting frame while the game sleeps longer,
// and every frame after waits a hold less.
- (void)watchQueue:(id<MTLDrawable>)drawable entered:(double)entered ahead:(int)ahead hold:(double)hold
             drain:(BOOL)drain {
    if (hold <= 0) return;
    [drawable addPresentedHandler:^(id<MTLDrawable> done) {
        double at = done.presentedTime;
        if (at <= 0 || at < entered) return;
        double late = at - entered;
        double excess = late - ahead * hold;
        int waited = MAX((int)floor(late / hold) - ahead, 0);
        BOOL backedUp = waited >= 3 && excess >= 0.050;
        BOOL ask = NO;
        os_unfair_lock_lock(&self->_cadenceLock);
        self->_queueAhead[MIN(waited, 3)]++;
        self->_queueLateSum += late;
        self->_queueLateMin = self->_queueLateCount ? MIN(self->_queueLateMin, late) : late;
        self->_queueLateMax = MAX(self->_queueLateMax, late);
        self->_queueLateCount++;
        self->_queueWindow = (self->_queueWindow << 1 | backedUp) & 0xff;
        if (drain && atomic_load(&self->_shortQueue) && __builtin_popcount(self->_queueWindow) >= 6 &&
            at - self->_lastQueueDrainAt >= 1.5) {
            ask = YES;
            self->_queueDrains++;
            self->_queueWindow = 0;
            self->_lastQueueDrainAt = at;
        }
        os_unfair_lock_unlock(&self->_cadenceLock);
        if (ask) md_native_delay_pace((unsigned)lround(hold * 1e6));
    }];
}

// The 5 s report's part on the screen's queue (watchQueue:) and on the game frames' arrivals, for the window that
// ended (then the counts start over); nil when no game frame came.
- (NSString *)queueReport {
    os_unfair_lock_lock(&_cadenceLock);
    unsigned ahead[4] = {_queueAhead[0], _queueAhead[1], _queueAhead[2], _queueAhead[3]};
    unsigned drains = _queueDrains, count = _queueLateCount, arrivals = _arrivals;
    double late = count ? _queueLateSum / count : 0, shortest = _queueLateMin, longest = _queueLateMax;
    double interval = arrivals ? _arrivalSum / arrivals : 0;
    double spread = arrivals > 1 ? sqrt(MAX(_arrivalSquares / arrivals - interval * interval, 0.0)) : 0;
    memset(_queueAhead, 0, sizeof _queueAhead);
    _queueDrains = _queueLateCount = _arrivals = 0;
    _queueLateSum = _queueLateMin = _queueLateMax = _arrivalSum = _arrivalSquares = 0;
    os_unfair_lock_unlock(&_cadenceLock);
    if (!count && !arrivals) return nil;
    return [NSString stringWithFormat:@"; screen queue (short %@): game frames with 0, 1, 2, 3 or more shown frames "
                                      @"ahead %u, %u, %u, %u, %u later starts asked, game frame to screen %.1f ms "
                                      @"(%.1f to %.1f); game frames every %.1f ms (standard deviation %.1f)",
            atomic_load(&_shortQueue) ? @"on" : @"off", ahead[0], ahead[1], ahead[2], ahead[3], drains, late * 1e3,
            shortest * 1e3, longest * 1e3, interval * 1e3, spread * 1e3];
}

// Frame j of the `factor` shown for a game frame (the made ones in order, then the game's, last) goes up
// lround((j - 1) total / factor) refreshes after the first, total being the refreshes they share: the wait before it
// (j >= 2), as presentDrawable:afterMinimumDuration: takes it. Half a refresh short of a wait of several, so it lands on
// that refresh and not the next.
static double wait_before(int j, double total, int factor, double display) {
    long gap = lround((j - 1) * total / factor) - lround((j - 2) * total / factor);
    return gap <= 1 ? 1.0 / display : (gap - 0.5) / display;
}

// Wait before the first made frame (after the previous game frame): completes lround(total) refreshes alongside
// wait_before(2..factor), so e.g. 60 shown on a 120 Hz ProMotion panel spaces both made and game frames at 2 refreshes
// (16.7 ms each) rather than 8.3 ms + 25.0 ms.
static double wait_first(double total, int factor, double display) {
    long gap = lround(total) - lround((factor - 1) * total / factor);
    return gap <= 1 ? 1.0 / display : (gap - 0.5) / display;
}

// With generation on: the game's frame is copied (the guest waits for that copy alone), the frames between it and the
// previous one are made (one halfway with x2; at a third and two thirds with x3; at each quarter with x4) and each shown
// for a refresh, then the game's frame for a refresh. The motion is found once, each frame then only composed. Off in
// the HUD menu: the game's frame alone, the game paced to the rate shown (pace:gap:mode:), as without generation; on
// the bench, the game's frame alone at the game's rate, half the screen's.
- (void)presentGenerating:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height output:(CGSize)output
                  tracing:(double)traceEntered {
    double entered = CACurrentMediaTime();
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    FrameGenerator *generator = _generator;
    int mode = atomic_load(&_generationMode);
    BOOL on = generator && mode != GenerationOff;
    BOOL cycle = atomic_load(&_generationCycles);
    // Refreshes are counted at the rate the screen really refreshes while playing: asked for 90, iOS may keep 120.
    double display = (double)MAX(atomic_load(cycle ? &_frameRate : &_refreshRate), 1);
    double game = (double)MAX(atomic_load(&_gameRate), 1);
    double shownRate = (double)MAX(atomic_load(&_screenRate), 1);
    // A frame long after the previous one (the game loading, or compiling) is not joined to it.
    BOOL steady = _lastGameFrameAt && start - _lastGameFrameAt < (uint64_t)(2.5e9 / game);
    double sinceLast = _lastGameFrameAt ? (start - _lastGameFrameAt) / 1e9 : 0;
    if (steady && _presenterLeftAt && start > _presenterLeftAt)
        atomic_fetch_add(&_presenterIdleNs, start - _presenterLeftAt);
    if (steady) {
        double gap = (start - _lastGameFrameAt) / 1e9;
        _gameInterval = _gameInterval > 0 ? _gameInterval * 0.875 + gap * 0.125 : gap;
    } else {
        _gameInterval = 0;
    }
    _lastGameFrameAt = start;
    if (!cycle) {
        [self pace:start gap:sinceLast mode:mode];  // may change the factor and the game's rate from this frame on
        game = (double)MAX(atomic_load(&_gameRate), 1);
    }
    int factor = cycle ? 2 : MIN(MAX(atomic_load(&_factor), 2), 4);
    if (mode != _generatorWasMode || !steady) {
        [generator reset];
        if (mode < GenerationOff) generator.setting = GenerationSettings[mode];
        _madeSinceReset = 0;
    }
    _generatorWasMode = mode;
    generator.wide = atomic_load(&_wideSearch);
    generator.hold = atomic_load(&_hold);
    id<MTLCommandBuffer> copy = nil;
    id<MTLTexture> latest = texture, dumped = nil;  // dumped: the made frame, when it is dumped (after the game's frame)
    BOOL made = NO;
    if (on) {
        copy = [_commands commandBuffer];
        copy.label = GPUPartNames[PartCopy];
        if ([generator copyFrame:texture width:width height:height in:copy]) {
            latest = generator.latest;
        } else {
            [generator reset];
            _madeSinceReset = 0;
        }
        [self timeSpan:0 buffer:copy];
        [copy commit];
        made = latest != texture && generator.ready;
    }
    // The refreshes this game frame's frames share: one each, or the whole refreshes the game's recent interval holds
    // when it is slower, so a game at 32 frames a second with x2 has each shown about 2 refreshes rather than 8.3 ms
    // then 23 ms, which looks like stutter. Half a refresh short of the interval, rounded down: with the interval as
    // it is, frames spread over more refreshes than the game takes to draw them, the game waits for the screen (its
    // images come back once shown), its interval grows to the presenter's, and it stays held there (build 211: x4
    // held Minecraft at 24.0 frames a second, five refreshes of 120 Hz, its main thread 40% busy).
    // At least a refresh each, and as many as the frames a second to show leave them (80 shown while the screen stays at
    // 120 Hz: x3's three frames share four or five refreshes).
    double total = MAX(MAX((double)factor, factor * display / shownRate), floor(_gameInterval * display - 0.5));
    atomic_fetch_add(&_sharedMilli, (uint64_t)(total * 1e3));
    int shownMade = 0;
    for (int k = 1; made && k < factor; k++) {
        // The first with all stages, in one command buffer that carries the totals and any dump; the others composed
        // from the same motion, each after the one before was shown (they share the output texture).
        id<MTLCommandBuffer> work = [_commands commandBuffer];
        work.label = GPUPartNames[PartMade];
        id<MTLTexture> between = [generator encode:k == 1 ? FrameGenAll : FrameGenCompose at:(float)k / factor in:work];
        [self timeSpan:1 buffer:work];
        if (k == 1) {
            id<MTLBuffer> totals = generator.lastTotals;
            if (between) _madeSinceReset++;
            // A candidate for the dumps when the frame before matched no better than the best-matched one saved.
            if (between && self.dumpDirectory && !atomic_load(&_dumping) && _madeSinceReset >= WarmFrames &&
                entered - _lastDumpAt >= DumpEvery && atomic_load(&_lastMotionMilli) >= 3000 &&
                atomic_load(&_lastCostMicro) >= atomic_load(&_dumpFloorMicro))
                dumped = between;
            [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
                if (done.status != MTLCommandBufferStatusCompleted) return;
                FrameGenTotals t = [FrameGenerator totalsIn:totals];
                atomic_fetch_add(&self->_measuredFrames, 1);
                atomic_fetch_add(&self->_motionMilli, (uint64_t)(t.motion * 1e3));
                atomic_fetch_add(&self->_costMicro, (uint64_t)(t.cost * 1e6));
                if (t.cut) atomic_fetch_add(&self->_cutFrames, 1);
                if (t.held) atomic_fetch_add(&self->_heldFrames, 1);
                atomic_fetch_add(&self->_farMicro, (uint64_t)(t.far * 1e6));
                uint64_t peak = (uint64_t)(t.peak * 1e3), seen = atomic_load(&self->_peakMilli);
                while (peak > seen && !atomic_compare_exchange_weak(&self->_peakMilli, &seen, peak)) {}
                atomic_store(&self->_lastMotionMilli, (uint64_t)(t.motion * 1e3));
                atomic_store(&self->_lastCostMicro, (uint64_t)(t.cost * 1e6));
            }];
        }
        [work commit];
        // About every 60 made frames (~2 s), run the tiny SIMD clock probe right after the made frame's work.
        if (k == 1 && ++_madeSinceProbe >= 60) {
            _madeSinceProbe = 0;
            id<MTLCommandBuffer> probe = [_commands commandBuffer];
            probe.label = GPUPartNames[PartProbe];
            [generator encodeProbe:probe];
            [probe addCompletedHandler:^(id<MTLCommandBuffer> done) {
                if (done.status != MTLCommandBufferStatusCompleted || done.GPUEndTime <= done.GPUStartTime) return;
                double us = (done.GPUEndTime - done.GPUStartTime) * 1e6;
                os_unfair_lock_lock(&self->_cadenceLock);
                self->_probeMin = self->_probeCount ? MIN(self->_probeMin, us) : us;
                self->_probeSum += us;
                self->_probeCount++;
                os_unfair_lock_unlock(&self->_cadenceLock);
            }];
            [probe commit];
        }
        // With x3 and x4 more frames are on their way than the layer has drawables (3): this waits a refresh or two
        // for one, on the thread that shows the game's frames, while the game draws its next.
        id<CAMetalDrawable> drawable = between ? [layer nextDrawable] : nil;
        if (!drawable || drawable.texture.width != output.width || drawable.texture.height != output.height) break;
        id<MTLCommandBuffer> buffer = [_commands commandBuffer];
        buffer.label = GPUPartNames[PartMadeShown];
        if (![self show:between width:width height:height to:drawable in:buffer]) break;
        [self trackHUDDrawable:drawable];
        [self watchShown:drawable made:YES entered:0];
        [buffer presentDrawable:drawable
           afterMinimumDuration:shownMade ? wait_before(k, total, factor, display) : wait_first(total, factor, display)];
        [self timeCopy:buffer];
        [buffer commit];
        atomic_fetch_add(&_generatedFrames, 1);
        shownMade++;
    }
    double beforeDrawable = CACurrentMediaTime();
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    double acquired = CACurrentMediaTime();
    id<MTLCommandBuffer> buffer = nil;
    if (drawable && drawable.texture.width == output.width && drawable.texture.height == output.height) {
        buffer = [_commands commandBuffer];
        buffer.label = GPUPartNames[PartGameShown];
        if ([self show:latest width:width height:height to:drawable in:buffer]) {
            os_unfair_lock_lock(&_snapshotLock);
            NSString *snapshot = _snapshotPath;
            _snapshotPath = nil;
            os_unfair_lock_unlock(&_snapshotLock);
            if (snapshot) [self save:@[latest] to:@[snapshot] width:width height:height in:buffer];
            if (traceEntered) {
                double encoded = CACurrentMediaTime();
                [drawable addPresentedHandler:^(id<MTLDrawable> displayed) {
                    QuayFrame frame = {traceEntered, beforeDrawable, acquired, encoded, displayed.presentedTime};
                    if (frame.shown <= 0) return;
                    os_unfair_lock_lock(&self->_hudFrameLock);
                    [self->_quayFrames appendBytes:&frame length:sizeof(frame)];
                    os_unfair_lock_unlock(&self->_hudFrameLock);
                }];
            }
            [self trackHUDDrawable:drawable];
            [self watchShown:drawable made:NO entered:entered];
            if (!cycle && mode == GenerationOff) {
                [self watchQueue:drawable entered:entered ahead:0
                            hold:1.0 / (double)MAX(atomic_load(&_frameRate), 1) drain:YES];
                [self presentPaced:drawable in:buffer];
            } else {
                double after = shownMade ? wait_before(factor, total, factor, display) : 1.0 / game;
                // With none made, the game's frame keeps the hold of all `factor` after the one before it.
                [self watchQueue:drawable entered:entered ahead:shownMade ?: factor - 1 hold:total / factor / display
                           drain:!cycle];
                [buffer presentDrawable:drawable afterMinimumDuration:after];
            }
            [self timeCopy:buffer];
            [buffer commit];
        } else {
            buffer = nil;
        }
    }
    if (dumped) {
        _lastDumpAt = entered;
        [self dumpFrom:generator made:dumped mode:mode factor:factor width:width height:height];
    }
    if (latest == texture) [buffer waitUntilCompleted];  // the guest's own image was read: it may draw into it after
    [copy waitUntilCompleted];
    atomic_fetch_add(&_directFrames, 1);
    _presenterLeftAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    atomic_fetch_add(&_presenterNs, _presenterLeftAt - start);
}

// The 5 s report's part on frame generation, for the window that ended (then the counts start over).
- (NSString *)generationReport:(double)seconds gameFrames:(uint64_t)frames {
    int mode = atomic_load(&_generationMode);
    uint64_t made = atomic_exchange(&_generatedFrames, 0);
    uint64_t measured = atomic_exchange(&_measuredFrames, 0), motion = atomic_exchange(&_motionMilli, 0);
    uint64_t cost = atomic_exchange(&_costMicro, 0), cuts = atomic_exchange(&_cutFrames, 0);
    uint64_t held = atomic_exchange(&_heldFrames, 0), far = atomic_exchange(&_farMicro, 0);
    uint64_t peak = atomic_exchange(&_peakMilli, 0);
    uint64_t presenter = atomic_exchange(&_presenterNs, 0), idle = atomic_exchange(&_presenterIdleNs, 0);
    uint64_t shared = atomic_exchange(&_sharedMilli, 0);
    double span[2];  // ms a game frame: the copy, and the made frames' work (search once, then each composed)
    for (int i = 0; i < 2; i++) {
        uint64_t ns = atomic_exchange(&_spanNs[i], 0);
        span[i] = measured ? ns / 1e6 / measured : 0;
    }
    double part[GPUParts];  // gpu_take's split of the GPU busy time, ms a game frame
    for (int i = 0; i < GPUParts; i++) part[i] = frames ? gpu_taken_parts[i] / 1e6 / frames : 0;
    os_unfair_lock_lock(&_cadenceLock);
    double beforeGame = _gapCount[0] ? _gapSum[0] / _gapCount[0] : 0, beforeMade = _gapCount[1] ? _gapSum[1] / _gapCount[1] : 0;
    double longest = _gapMax, shortest = _gapMin, latency = _latencyCount ? _latencySum / _latencyCount : 0;
    unsigned over = _gapLong, missed = _notShown, shownGame = _gapCount[0], shownMade = _gapCount[1];
    double probeMin = _probeCount ? _probeMin : 0, probeMean = _probeCount ? _probeSum / _probeCount : 0;
    _gapSum[0] = _gapSum[1] = _gapMax = _gapMin = _latencySum = 0;
    _gapCount[0] = _gapCount[1] = _gapLong = _notShown = _latencyCount = 0;
    _probeSum = _probeMin = 0;
    _probeCount = 0;
    os_unfair_lock_unlock(&_cadenceLock);
    return [NSString stringWithFormat:
        @"; frame generation %@: %.1f made/s, their GPU %.2f ms each from start to end (copy %.2f), motion %.1f px, "
        @"match %.3f, %llu cuts, %llu held (wide search %@, hold %@), largest motion %.0f px, %.2f%% of the coarse "
        @"cells 128 px or more; GPU busy by part %.2f game, %.2f copy, %.2f made, %.2f made shown, %.2f game shown, "
        @"%.2f probe, %.2f keep ms a game frame; clock probe %.0f us fastest, %.0f us mean (check %.0f us); "
        @"shown %.1f game and %.1f made frames/s, %.1f ms after the frame before for game frames, %.1f for made ones, "
        @"longest %.0f ms, shortest %.1f, %u over 25 ms, %u not shown; game frame to screen %.1f ms; presenter %.2f ms "
        @"a game frame (GPU busy above is per game frame), %.2f ms waiting for the next (near 0: the game waits for the "
        @"screen), its frames over %.2f refreshes; multiplier x%d%@, game paced to %ld, %ld shown a second wanted, the "
        @"screen at %ld Hz",
        GenerationNames[mode], made / seconds, span[1], span[0],
        measured ? motion / 1e3 / measured : 0.0, measured ? cost / 1e6 / measured : 0.0, cuts, held,
        atomic_load(&_wideSearch) ? @"on" : @"off", atomic_load(&_hold) ? @"on" : @"off", peak / 1e3,
        measured ? far / 1e4 / measured : 0.0,
        part[0], part[1 + PartCopy], part[1 + PartMade], part[1 + PartMadeShown], part[1 + PartGameShown],
        part[1 + PartProbe], part[1 + PartKeep],
        probeMin, probeMean, _generator.checkProbeUs ?: [NSUserDefaults.standardUserDefaults doubleForKey:@"frameGenerationCheckProbeUs"],
        shownGame / seconds, shownMade / seconds, beforeGame * 1e3, beforeMade * 1e3, longest * 1e3, shortest * 1e3,
        over, missed,
        latency * 1e3, frames ? presenter / 1e6 / frames : 0.0, frames ? idle / 1e6 / frames : 0.0,
        frames ? shared / 1e3 / frames : 0.0, atomic_load(&_factor), atomic_load(&_generationCycles) ? @" (bench)" : atomic_load(&_multiplier) ? @"" : @" (auto)",
        atomic_load(&_gameRate), atomic_load(&_screenRate), atomic_load(&_refreshRate)];
}

// A display link asking for the screen's fastest refresh (ProMotion's 120 Hz) while frames come from the GPU: iOS
// otherwise keeps an app's display at 60 Hz. It goes once they stop for a second, to spare the battery.
- (void)askForFastRefresh {
    // The FPS button's cap (NSUserDefaults "maxFps", which the engine passes on as MD_DISPLAY_HZ): the screen then
    // refreshes at that rate too. Generating frames, the frames a second to show (useShownRate:; the game at a fraction
    // of that); on the bench, the screen's fastest.
    NSInteger cap = self.benchFrameRate ?: [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    if (atomic_load(&_unpaced) || (atomic_load(&_generate) && atomic_load(&_generationCycles))) cap = _fastestRate;
    else if (atomic_load(&_generate)) cap = atomic_load(&_screenRate);
    atomic_store(&_frameRate, cap >= 24 && cap < _fastestRate ? cap : _fastestRate);
    BOOL create = _rateLink == nil;
    if (create) _rateLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(refreshTick:)];
    long want = atomic_load(&_frameRate);
    // No more than the rate wanted: asked for 80 to 120 preferring 90, iOS gave 80 and later 120 (build 213), which spreads
    // x3's frames unevenly. ProMotion's own rates (120, 80, 60...) are asked for exactly; any other is still spread over
    // the refreshes there are (refreshTick: measures them).
    _rateLink.preferredFrameRateRange = CAFrameRateRangeMake(want > 80 ? 80 : (float)want, (float)want, (float)want);
    if (create) [_rateLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)refreshTick:(CADisplayLink *)link {
    // The refresh now (iOS gives a rate near the one asked for, as it can, and lowers it when hot or in Low Power Mode).
    CFTimeInterval period = link.targetTimestamp - link.timestamp;
    long hz = period > 0 ? lround(1.0 / period) : 0;
    if (hz >= 10 && hz <= 240) atomic_store(&_refreshRate, hz);
    // Every 5 seconds: how often the screen really refreshed, and whether iOS holds the phone back (heat and Low Power
    // Mode both lower the refresh rate and the processors' speed).
    _ticks++;
    if (!_ticksSince) {
        _ticksSince = link.timestamp;
    } else if (link.timestamp - _ticksSince >= 5) {
        static NSString *const heat[] = {@"nominal", @"fair", @"serious", @"critical"};
        NSProcessInfo *info = NSProcessInfo.processInfo;
        NSInteger state = info.thermalState;
        double seconds = link.timestamp - _ticksSince;
        uint64_t frames = atomic_exchange(&_directFrames, 0), copy_ns = atomic_exchange(&_copyNs, 0), busy_ns, buffers;
        gpu_take(&busy_ns, &buffers);
        // The GPU's time per frame shown (all its work, the guest's through MoltenVK and the app's copy) against the
        // frame's whole time: near 100% busy, the GPU sets the rate.
        double per_frame = frames ? busy_ns / 1e6 / (double)frames : 0;
        uint64_t scaled = atomic_exchange(&_scaledFrames, 0), dropped = atomic_exchange(&_dropped, 0);
        uint64_t fsr = atomic_exchange(&_fsrFrames, 0), sharpened = atomic_exchange(&_sharpenedFrames, 0);
        NSString *shown = (fsr && fsr >= scaled && fsr >= sharpened)
                            ? [NSString stringWithFormat:@", shown at %.0fx%.0f by FSR 1.0", _outputSize.width,
                                                         _outputSize.height]
                        : (scaled && scaled >= sharpened)
                            ? [NSString stringWithFormat:@", shown at %.0fx%.0f by MetalFX", _outputSize.width,
                                                         _outputSize.height]
                        : sharpened ? [NSString stringWithFormat:@", sharpened at %.0fx%.0f (%.1f/s) and stretched by the display",
                                                                 _outputSize.width, _outputSize.height, sharpened / seconds]
                                    : @"";
        if (atomic_load(&_unpaced))
            shown = [shown stringByAppendingFormat:@", unpaced: %.1f/s not shown", dropped / seconds];
        if (atomic_load(&_generate)) {
            shown = [shown stringByAppendingString:[self generationReport:seconds gameFrames:frames]];
            _generationReports++;
            if (atomic_load(&_generationCycles))
                atomic_store(&_generationMode, (int)(_generationReports % GenerationModes));
        }
        NSString *queue = [self queueReport];
        if (queue) shown = [shown stringByAppendingString:queue];
        NSString *keep = KeepUpReport(seconds);  // KeepUp.h
        if (keep) shown = [shown stringByAppendingString:keep];
        ScreenBenchOutput mode = atomic_load(&_benchOutput);
        if (atomic_load(&_traceQuay)) {
            uint64_t view = atomic_load(&_viewPixels);
            shown = [shown stringByAppendingFormat:@"; game drawable %.0fx%.0f, view %ux%u, MetalFX frames %llu",
                     _outputSize.width, _outputSize.height, (unsigned)(view >> 32), (unsigned)view, scaled];
        }
        if (mode) {
            uint64_t counts = atomic_exchange(&_benchFrames, 0);
            unsigned completed = (unsigned)(counts >> 32);
            uint64_t drawableNs = atomic_exchange(&_benchDrawableNs, 0);
            uint64_t completionNs = atomic_exchange(&_benchCompletionNs, 0);
            NSString *filter = mode == ScreenBenchOutputNative ? @"native"
                             : mode == ScreenBenchOutputLinear ? @"linear" : @"MetalFX";
            UIScreen *display = self.window.screen;
            CGRect surface = display ? [self convertRect:self.bounds toCoordinateSpace:display.coordinateSpace] : CGRectZero;
            CGRect bounds = display.coordinateSpace.bounds;
            CGFloat tolerance = 0.51 / (display.nativeScale ?: 1);
            BOOL full = display && fabs(surface.origin.x - bounds.origin.x) <= tolerance &&
                        fabs(surface.origin.y - bounds.origin.y) <= tolerance &&
                        fabs(surface.size.width - bounds.size.width) <= tolerance &&
                        fabs(surface.size.height - bounds.size.height) <= tolerance;
            uint64_t view = atomic_load(&_viewPixels);
            shown = [shown stringByAppendingFormat:@"; bench output %.0fx%.0f by %@, %u/%u frames"
                                                   @"; host wait for drawable %.2f ms, GPU completion %.2f ms"
                                                   @"; view %ux%u pixels, full display %@",
                     _outputSize.width, _outputSize.height, filter, completed, (unsigned)counts,
                     completed ? drawableNs / 1e6 / completed : 0, completed ? completionNs / 1e6 / completed : 0,
                     (unsigned)(view >> 32), (unsigned)view, full ? @"yes" : @"no"];
        }
        // Where the GPU waited, per game frame (a gap is counted about a second late, once final): before whose work,
        // and in gaps of which length.
        double f = frames ? (double)frames : 1;
        NSString *idle = [NSString stringWithFormat:@"; GPU idle %.2f ms a frame before the game's work, %.2f before the "
                                                    @"app's, gaps a frame under 0.5 ms %.1f (%.2f ms), 0.5 to 2 ms %.1f "
                                                    @"(%.2f ms), 2 to 20 ms %.1f (%.2f ms), 20 ms or more %.2f (%.2f ms)",
                                                    gpu_taken_idle[0] / 1e6 / f, gpu_taken_idle[1] / 1e6 / f,
                                                    gpu_taken_gaps[0] / f, gpu_taken_gap_ns[0] / 1e6 / f,
                                                    gpu_taken_gaps[1] / f, gpu_taken_gap_ns[1] / 1e6 / f,
                                                    gpu_taken_gaps[2] / f, gpu_taken_gap_ns[2] / 1e6 / f,
                                                    gpu_taken_gaps[3] / f, gpu_taken_gap_ns[3] / 1e6 / f];
        NSString *line = [NSString stringWithFormat:@"MD NATIVE screen: refreshed %.1f times/s; heat %@%@; %.1f frames/s "
                                                    @"from the GPU at %.0fx%.0f, the GPU busy %.1f ms a frame (%.0f%% of "
                                                    @"the time, %.0f command buffers/s), the app's copy %.2f ms%@%@",
                                                    (_ticks - 1) / seconds, state >= 0 && state < 4 ? heat[state] : @"unknown",
                                                    info.lowPowerModeEnabled ? @", Low Power Mode on" : @"",
                                                    frames / seconds, _directSize.width, _directSize.height,
                                                    per_frame, busy_ns / 1e7 / seconds,
                                                    buffers / seconds, frames ? copy_ns / 1e6 / (double)frames : 0.0, idle,
                                                    shown];
        _ticks = 1;
        _ticksSince = link.timestamp;
        if (self.log) self.log(line);
        // The game's GPU time by pass (GPUPasses.h), timed every other window; on the bench only when its plan asks.
        NSString *passes = GPUPassesReport(seconds, frames, (!self.benchFrameRate || self.benchPasses) && !mode);
        if (passes && self.log) self.log([@"MD NATIVE screen: " stringByAppendingString:passes]);
    }
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - atomic_load(&_directAt) < 1000000000u) return;
    [_rateLink invalidate];
    _rateLink = nil;
    _ticks = 0;
    _ticksSince = 0;
    atomic_store(&_directFrames, 0);
    atomic_store(&_copyNs, 0);
    atomic_store(&_scaledFrames, 0);
    atomic_store(&_fsrFrames, 0);
    atomic_store(&_sharpenedFrames, 0);
    atomic_store(&_benchFrames, 0);
    atomic_store(&_benchDrawableNs, 0);
    atomic_store(&_benchCompletionNs, 0);
    uint64_t busy_ns, buffers;
    gpu_take(&busy_ns, &buffers);  // the next measure starts with the next direct frames
    GPUPassesReport(0, 0, NO);     // no passes recorded until the next session's first report
    KeepUpReport(0);               // its counts start over too
    atomic_store(&_rateWanted, false);
}

- (BOOL)showFrame:(const uint8_t *)bgra width:(unsigned)width height:(unsigned)height {
    // While a program's frames come straight from the GPU, the X server's screen behind them is not shown.
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - atomic_load(&_directAt) < 500000000u) return NO;
    if (!_device || atomic_exchange(&_inFlight, true)) return NO;
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    if (!_texture || _texture.width != width || _texture.height != height) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:width height:height
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        _texture = [_device newTextureWithDescriptor:d];
    }
    CGSize size = CGSizeMake(width, height);
    if (!CGSizeEqualToSize(self.frameSize, size)) self.frameSize = size;
    if (!_texture || ![self drawableSizeReady:size]) {
        atomic_store(&_inFlight, false);
        return NO;
    }
    // The texture is free: the previous frame's copy completed before _inFlight was cleared.
    [_texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bgra bytesPerRow:width * 4];
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable || drawable.texture.width != width || drawable.texture.height != height) {
        atomic_store(&_inFlight, false);
        return NO;
    }
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    [blit copyFromTexture:_texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toTexture:drawable.texture destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [self trackHUDDrawable:drawable];
    [buffer presentDrawable:drawable];
    atomic_bool *flag = &_inFlight;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) { atomic_store(flag, false); }];
    [buffer commit];
    return YES;
}

- (void)clear {
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) return;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
    [buffer presentDrawable:drawable];
    [buffer commit];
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
    CGSize size = self.frameSize;
    if (!size.width || !rfb) {
        if (!buttons) {
            _buttons = 0;
            atomic_store_explicit(&gScreenTouchDown, false, memory_order_relaxed);
        }
        return;
    }
    CGFloat scale = MIN(self.bounds.size.width / size.width, self.bounds.size.height / size.height);
    if (scale <= 0) {
        if (!buttons) {
            _buttons = 0;
            atomic_store_explicit(&gScreenTouchDown, false, memory_order_relaxed);
        }
        return;
    }
    CGPoint p = [touch locationInView:self];
    CGFloat x = (p.x - (self.bounds.size.width - size.width * scale) / 2) / scale;
    CGFloat y = (p.y - (self.bounds.size.height - size.height * scale) / 2) / scale;
    if (buttons && !_buttons && (x < 0 || x >= size.width || y < 0 || y >= size.height)) return;
    _buttons = buttons;
    atomic_store_explicit(&gScreenTouchDown, buttons != 0, memory_order_relaxed);
    uint16_t px = (uint16_t)MIN(MAX(x, 0), size.width - 1), py = (uint16_t)MIN(MAX(y, 0), size.height - 1);
    _lastPx = px;
    _lastPy = py;
    // The first presses and releases are logged, and every failed send, to tell lost input from a stuck server.
    BOOL edge = buttons != 1 || touch.phase == UITouchPhaseBegan;
    BOOL logThis = edge && _logged < 24;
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
- (void)releaseTouch {
    if (!_buttons) return;
    [self forceReleaseRFBButtons];
}
- (void)forceReleaseRFBButtons {
    _buttons = 0;
    atomic_store_explicit(&gScreenTouchDown, false, memory_order_relaxed);
    MDRFB *rfb = self.rfb;
    if (!rfb) return;
    uint16_t px = _lastPx, py = _lastPy;
    dispatch_async(self.input, ^{ md_rfb_pointer(rfb, px, py, 0); });
}
- (void)clickAtX:(unsigned)x y:(unsigned)y times:(unsigned)times {
    MDRFB *rfb = self.rfb;
    if (!rfb) return;
    void (^log)(NSString *) = self.log;
    dispatch_async(self.input, ^{
        // There first, then pressed and released: Minecraft reads buttons once a frame. A double click's two presses
        // come 150 ms apart, with the button up for two frames between (its lists take 250 ms at most).
        md_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 0);
        usleep(60000);
        int r = 0;
        for (unsigned i = 0; i < times; i++) {
            if (i) usleep(70000);
            r |= md_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 1);
            usleep(i + 1 < times ? 80000 : 100000);
            r |= md_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 0);
        }
        int px = -1, py = -1;
        md_native_x11_pointer_position(&px, &py);
        NSString *line = [NSString stringWithFormat:@"MD NATIVE bench: clicked %u,%u%@ -> %d; the X pointer is at %d,%d",
                                                    x, y, times > 1 ? @" twice" : @"", r, px, py];
        if (log) dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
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
    gActiveScreen = _screen;
    pinguin_gamepad_set_touch_hooks(screen_is_touch_down, screen_force_release_rfb);
    md_native_set_presenter(present_frame, (__bridge void *)_screen);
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
    NSString *preset = GenerationNames[PinguinFrameGenerationPreset()];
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
            [weak append:[NSString stringWithFormat:@"Frame generation preset %@.", GenerationNames[mode]]];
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
