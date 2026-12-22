// The X server's screen (Screen.h): Metal presentation, MetalFX and FSR scaling, frame generation and pacing.
#import "Screen.h"
#import <MetalFX/MetalFX.h>
// MetalFX brings in <simd/math.h>, whose type-generic `log(x)` macro would take the screen's `log` blocks' calls.
#undef log
#import <QuartzCore/QuartzCore.h>
#import "FrameGen.h"
#import "Gamepad.h"
#import "GPUPasses.h"
#import "KeepUp.h"
#import "PinguinEngine.h"
#include "host_vk.h"
#include "pinguin.h"
#include <stdatomic.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static NSString *const GenerationNames[GenerationModes] = {@"performance", @"balanced", @"quality", @"off"};
NSString *const GenerationTitles[GenerationModes] = {@"Performance", @"Balanced", @"Quality", @"Off"};
static const FrameGenSetting GenerationSettings[GenerationOff] = {FrameGenSettingPerformance, FrameGenSettingBalanced,
                                                                  FrameGenSettingQuality};
// Auto's multiplier (Screen pace:gap:mode:): seconds after adding frames before trying fewer, and the most it waits.
static const double AutoFirstWait = 15, AutoLongestWait = 120;
// The generator's wide search and hold (FrameGen.h), on by default (registered by the app): the HUD menu's Made frames.
NSString *const FrameGenWideKey = @"frameGenerationWide", *const FrameGenHoldKey = @"frameGenerationHold";
NSString *const ScaleNames[Upscalers] = {@"MetalFX", @"Linear", @"Sharp", @"FSR 1.0"};
NSString *const ScaleNotes[Upscalers] = {@"Apple's upscaler to 75%, then display stretch",
                                         @"The display stretches the frame: no GPU work",
                                         @"Sharpened at render size, then display stretch",
                                         @"AMD FSR 1.0 (EASU + RCAS) to 75%, then display stretch"};

static _Atomic bool gScreenTouchDown;
static __weak Screen *gActiveScreen;
static bool screen_is_touch_down(void) { return atomic_load_explicit(&gScreenTouchDown, memory_order_relaxed); }
static void screen_force_release_rfb(void) {
    Screen *s = gActiveScreen;
    if (s) [s forceReleaseRFBButtons];
}

// pinguin_native_set_presenter's callback: guest Vulkan frames for the screen.
static int present_frame(void *texture, unsigned width, unsigned height, void *context) {
    @autoreleasepool {
        return [(__bridge Screen *)context presentTexture:(__bridge id<MTLTexture>)texture width:width height:height];
    }
}

// The GPU's real time on everything the app commits, KosmicKrisp's Metal 4 commits for guest Vulkan included: every
// Metal 3 command buffer gets a completion handler reading GPUStartTime and GPUEndTime (time_gpu replaces commit), and
// KosmicKrisp feeds its Metal 4 commit spans through pinguin_vk_set_gpu_span_callback. Buffers that overlap on the GPU count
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
        pinguin_vk_set_gpu_span_callback(kk_gpu_span);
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


// What the fingers on the screen stand for (touchesBegan: and the rest): one finger is the left button, two the right
// button (a tap), the middle button (a drag) or the wheel (a pinch).
typedef NS_ENUM(int, TouchGesture) {
    GestureNone,     // no finger down
    GesturePending,  // one finger, not yet pressed: a second may still come
    GestureLeft,     // one finger holding the left button
    GestureTwo,      // two fingers, not yet a tap or a move
    GestureCamera,   // two fingers moving: the middle button drags, the pinch turns the wheel
    GestureDone,     // over: the fingers left down do nothing
};

@implementation Screen {
    uint8_t _buttons;
    uint16_t _lastPx, _lastPy;
    unsigned _logged;
    NSMutableArray<UITouch *> *_fingers;  // the first two fingers down, in the order they landed
    TouchGesture _gesture;
    CGPoint _gestureStart;    // where the first finger landed, or the two fingers' midpoint when the second did
    CGFloat _pinchLast;       // the distance between the two fingers at the last wheel step
    // A two-finger gesture's wheel steps up and down, and its fingers' distance at the start, least, most and last:
    // logged once when it ends, to tell a game's zoom from steps lost on one side.
    unsigned _pinchUps, _pinchDowns;
    // Wheel steps waiting to go (up positive), sent one every WheelPace at the fingers' last midpoint; and when each of
    // a gesture's steps came, for the log.
    int _wheelQueue;
    CGPoint _wheelAt;
    dispatch_source_t _wheelTimer;
    CFTimeInterval _stepTimes[512];
    unsigned _stepCount;
    CGFloat _pinchStart, _pinchLeast, _pinchMost, _pinchApart;
    CFTimeInterval _secondAt;  // when the second finger landed
    CGPoint _aim;              // where the first finger landed: a two-finger tap right-clicks there
    CGPoint _hovered;          // where the pointer was last sent without a button (hoverAt:), and when
    CFTimeInterval _hoveredAt;
    unsigned _gestureSerial;  // bumped at each first finger, for the press GesturePending makes after a moment
    id<MTLDevice> _device;
    id<MTLCommandQueue> _commands;
    id<MTLTexture> _texture;
    atomic_bool _inFlight;
    _Atomic uint64_t _directAt;  // when the last frame straight from the GPU came (presentTexture), in uptime ns
    _Atomic uint64_t _gpuFrames;  // frames straight from the GPU since the screen was made (gpuFrames)
    atomic_bool _gpuWaiting;      // whenNextGPUFrame: blocks wait in _gpuWaiters, under _gpuWaitersLock
    NSMutableArray<void (^)(void)> *_gpuWaiters;
    os_unfair_lock _gpuWaitersLock;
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
    // The part of the X screen shown, as gamescope does with a window smaller than the screen: the box around the
    // windows (pinguin_native_x11_shown_area), x << 48 | y << 32 | width << 16 | height, 0 for the whole screen. Wanted:
    // the latest asked of the X server; shown: the one the last X screen frame used, which input and the pointer follow
    // (0 while frames come from the GPU).
    _Atomic uint64_t _wantedArea, _shownArea;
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
    atomic_bool _presenterRestart;  // generateFrames: was called: the presenter thread starts its own counts over
    _Atomic uint64_t _presenterIdleNs, _sharedMilli;  // for the report: its waits for the game's next frame, and the
                                                      // refreshes each game frame's frames shared (thousandths)
    // Auto, on the presenter thread: the game's rate over windows of about a second in which it drew without a break.
    uint64_t _windowStart, _tryFewerAt;  // uptime ns; when auto next tries fewer frames
    unsigned _windowFrames, _slowWindows, _heldWindows;
    BOOL _windowBroken, _tryingFewer;
    double _autoWait;  // seconds after adding frames before trying fewer, doubled after each try that failed
    unsigned _generationReports;
    int _generatorWasMode;
    uint64_t _depthNoted;  // the game's depth last noted: width, height, format and flags (noteDepth:), 0 for none,
                           // UINT64_MAX before the first frame made since frame generation was set up
    BOOL _pacedOff;  // presenter thread: the game is paced for made frames off in the HUD menu (pace:gap:mode:)
    uint64_t _lastGameFrameAt;
    double _gameInterval;      // the game's recent frame interval in seconds (a running mean), 0 after a break
    unsigned _madeSinceReset;  // made frames since the generator last started over (with no motion from before)
    id<MTLTexture> _earlier;   // with dumps on: the game frame before the generator's two (dumpFrom:)
    BOOL _earlierKept;         // _earlier holds the frame before the current pair
    double _lastDumpAt;
    unsigned _madeSinceProbe;
    _Atomic unsigned _dumps[GenerationOff];  // written, for each preset (once the pair is known to have moved)
    atomic_bool _dumping;                    // one is being made
    _Atomic uint64_t _generatedFrames, _measuredFrames, _motionMilli, _costMicro, _cutFrames, _presenterNs;
    _Atomic uint64_t _heldFrames, _farMicro, _peakMilli;  // frames held, the far share's sum, the largest motion
    _Atomic uint64_t _litMilli;                           // the lighting pass's weights, summed (FrameGenTotals lit)
    _Atomic uint64_t _cameraFrames, _cameraShareMilli;    // made with the camera's motion from depth, and its share
    double _depthOffUntil;                                // the game's depth not asked for until then (it came flat)
    int _depthFlatRun;                                    // flat verdicts running: each one waits twice as long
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
        self.multipleTouchEnabled = YES;
        _fingers = [NSMutableArray array];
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
        _gpuWaitersLock = OS_UNFAIR_LOCK_INIT;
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
    __block unsigned seen = 0;              // pinguin_native_x11_cursor_changes() when the shape was read
    __block pinguin_native_cursor shape = {0};   // the shape last read, at the place last known
    __block BOOL visible = NO, shown = NO;  // the shape has opaque pixels; the layer shows it
    __block unsigned ticks = 0;
    dispatch_source_set_event_handler(_pointerTimer, ^{
        // Twice a second, while the X screen comes over RFB: where its windows are.
        if (++ticks % 15 == 0) {
            Screen *screen = weakSelf;
            if (screen && screen.rfb) {
                int fd = pinguin_native_connect_unix("/tmp/.X11-unix/X0");
                int x = 0, y = 0, w = 0, h = 0;
                static char why[1024], logged[1024];
                int found = fd >= 0 ? pinguin_native_x11_shown_area_why(fd, &x, &y, &w, &h, why, sizeof(why)) : -1;
                if (fd >= 0) close(fd);
                // Each change of what the box is made of, with each window's geometry, size hints and part shown.
                if (found >= 0 && strcmp(why, logged)) {
                    memcpy(logged, why, sizeof(logged));
                    [screen note:[NSString stringWithFormat:@"PINGUIN screen: shown %@ of the X screen; windows: %s",
                                                            found > 0 ? [NSString stringWithFormat:@"%dx%d%+d%+d", w, h, x, y]
                                                                      : @"all", why[0] ? why : "none"]];
                }
                uint64_t area = found > 0 ? (uint64_t)x << 48 | (uint64_t)y << 32 | (uint64_t)w << 16 | (uint64_t)h : 0;
                id<MTLTexture> last = screen->_texture;
                if (found >= 0 && atomic_exchange(&screen->_wantedArea, area) != area && last)
                    [screen showFrame:NULL width:(unsigned)last.width height:(unsigned)last.height];
            }
        }
        unsigned changes = pinguin_native_x11_cursor_changes();
        CGImageRef image = NULL;
        BOOL moved = NO;
        if (changes != seen) {
            pinguin_native_cursor c = {0};
            if (pinguin_native_x11_cursor(&c, pixels, 64 * 64) == 0) {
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
            if (pinguin_native_x11_pointer_position(&x, &y) != 0) visible = NO;
            else if (x != shape.x || y != shape.y) {
                shape.x = (int16_t)x;
                shape.y = (int16_t)y;
                moved = YES;
            }
        }
        if (!moved && !image && visible == shown) return;
        shown = visible;
        pinguin_native_cursor at = shape;
        BOOL show = visible;
        dispatch_async(dispatch_get_main_queue(), ^{
            Screen *screen = weakSelf;
            if (screen) [screen placePointer:at show:show image:image serial:at.serial];
            if (image) CGImageRelease(image);
        });
    });
    dispatch_resume(_pointerTimer);
}

// The part of the X screen the view shows, in X pixels: what touches and the pointer are placed in.
- (CGRect)shownArea {
    uint64_t area = atomic_load(&_shownArea);
    if (area)
        return CGRectMake((CGFloat)(area >> 48), (CGFloat)(area >> 32 & 0xffff), (CGFloat)(area >> 16 & 0xffff),
                          (CGFloat)(area & 0xffff));
    CGSize size = self.frameSize;
    return CGRectMake(0, 0, size.width, size.height);
}

- (void)placePointer:(pinguin_native_cursor)c show:(BOOL)show image:(CGImageRef)image serial:(uint32_t)serial {
    CGRect area = [self shownArea];
    CGSize size = area.size;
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
        _pointer.frame = CGRectMake(left + (c.x - c.xhot - area.origin.x) * scale,
                                    top + (c.y - c.yhot - area.origin.y) * scale, c.width * scale, c.height * scale);
    }
    _pointer.hidden = !show;
    [CATransaction commit];
}

// A guest Vulkan frame, straight from the GPU (pinguin_native_set_presenter): the GPU copies it into a drawable, with no
// pass through the X server or the CPU. Called on the guest's presenting thread; returns once the copy is done, or NO
// for a texture this layer cannot take (that program's frames then go through the X server).
// A frame rendered smaller than the view (the Render button) is enlarged to the view's pixels by MetalFX's spatial
// scaler, which sharpens edges, unless the Scale button says linear or sharp (NSUserDefaults "upscaler" 1 or 2): the
// frame then keeps its size in the drawable (copied, or sharpened: placeFrame:) and the display stretches it. MetalFX
// needs iOS 16 and a frame the GPU can read in a shader.
// Spatial upscalers (MetalFX and FSR 1.0) target at most 75% of the view's pixels (1966x904 on an iPhone 16 Pro),
// with frame generation or without: 44% fewer pixels written than the whole view, for the upscaler and for frame
// generation, which works on its output, and the display stretches the remaining 1.33x for free. Enlarging to the
// whole view (360b300d) cost 3.5 ms a game frame cool and 9-12 ms hot in Rocket League, ~25% of the GPU's time, and
// the phone heated fast. Linear and Sharp keep the rendered size in the drawable.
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
                    log([@"PINGUIN screen: the sharpening pass could not be built; frames are copied as they are: "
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
// sharpening, fused in a single FP16 compute dispatch via 2x2 pixels/thread on 16x16 threadgroups -> 30x30 output
// tiles). Whenever the tile's input footprint fits in 36x36 texels (every upscale), the 256 threads cooperatively
// preload the input patch and its luma once into bank-conflict-free threadgroup SRAM (36x37 half4, 10.6 KiB, reused
// for EASU -> RCAS), cutting texture reads from 48/thread to ~2.5-3.5/thread and luma evaluations ~11x.
- (BOOL)fsrScale:(id<MTLTexture>)source width:(unsigned)width height:(unsigned)height
              to:(id<MTLTexture>)output in:(id<MTLCommandBuffer>)buffer {
    if (atomic_load(&_fsrFailed) || !(source.usage & MTLTextureUsageShaderRead) || !width || !height) return NO;
    if (!_fsrPipeline) {
        NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
            @"struct FsrParams { float2 inOverOut; int2 inLast; int2 outLast; float sharpness; float pad; };\n"
            @"static inline half fsrLuma(half3 c) { return c.g * 0.5h + (c.r + c.b) * 0.25h; }\n"
            @"static inline half4 fsrTapRead(texture2d<half, access::read> img, int2 base, int2 off, int2 lim) {\n"
            @"    half3 c = img.read(uint2(clamp(base + off, int2(0), lim))).rgb;\n"
            @"    return half4(c, fsrLuma(c));\n"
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
            @"static inline half4 fsrEasuEval(half2 f, half4 tb, half4 tc, half4 te, half4 tf,\n"
            @"                                half4 tg, half4 th, half4 ti, half4 tj,\n"
            @"                                half4 tk, half4 tl, half4 tn, half4 to) {\n"
            @"    half ox = 1.0h - f.x, oy = 1.0h - f.y;\n"
            @"    half2 dir = half2(0.0h);\n"
            @"    half len = 0.0h;\n"
            @"    fsrEasuSet(dir, len, ox * oy, tb.w, te.w, tf.w, tg.w, tj.w);\n"
            @"    fsrEasuSet(dir, len, f.x * oy, tc.w, tf.w, tg.w, th.w, tk.w);\n"
            @"    fsrEasuSet(dir, len, ox * f.y, tf.w, ti.w, tj.w, tk.w, tn.w);\n"
            @"    fsrEasuSet(dir, len, f.x * f.y, tg.w, tj.w, tk.w, tl.w, to.w);\n"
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
            @"    fsrEasuTapV(aC, aW, rM1,      lob, clp, tb.rgb);\n"
            @"    fsrEasuTapV(aC, aW, rM1 + cx, lob, clp, tc.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r0 - cx,  lob, clp, te.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r0,       lob, clp, tf.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r0 + cx,  lob, clp, tg.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r0 + cx2, lob, clp, th.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r1 - cx,  lob, clp, ti.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r1,       lob, clp, tj.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r1 + cx,  lob, clp, tk.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r1 + cx2, lob, clp, tl.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r2,       lob, clp, tn.rgb);\n"
            @"    fsrEasuTapV(aC, aW, r2 + cx,  lob, clp, to.rgb);\n"
            @"    half3 mn4 = min(min(tf.rgb, tg.rgb), min(tj.rgb, tk.rgb));\n"
            @"    half3 mx4 = max(max(tf.rgb, tg.rgb), max(tj.rgb, tk.rgb));\n"
            @"    half3 res = clamp(aC / max(aW, 1e-4h), mn4, mx4);\n"
            @"    return half4(res, fsrLuma(res));\n"
            @"}\n"
            @"static inline half4 fsrEasuDirect(texture2d<half, access::read> img, int2 outPos, constant FsrParams &k) {\n"
            @"    int2 clampedOut = clamp(outPos, int2(0), k.outLast);\n"
            @"    float2 pp = (float2(clampedOut) + 0.5f) * k.inOverOut - 0.5f;\n"
            @"    int2 base = int2(floor(pp));\n"
            @"    half2 f = half2(pp - float2(base));\n"
            @"    int2 lim = k.inLast;\n"
            @"    return fsrEasuEval(f,\n"
            @"                       fsrTapRead(img, base, int2( 0, -1), lim),\n"
            @"                       fsrTapRead(img, base, int2( 1, -1), lim),\n"
            @"                       fsrTapRead(img, base, int2(-1,  0), lim),\n"
            @"                       fsrTapRead(img, base, int2( 0,  0), lim),\n"
            @"                       fsrTapRead(img, base, int2( 1,  0), lim),\n"
            @"                       fsrTapRead(img, base, int2( 2,  0), lim),\n"
            @"                       fsrTapRead(img, base, int2(-1,  1), lim),\n"
            @"                       fsrTapRead(img, base, int2( 0,  1), lim),\n"
            @"                       fsrTapRead(img, base, int2( 1,  1), lim),\n"
            @"                       fsrTapRead(img, base, int2( 2,  1), lim),\n"
            @"                       fsrTapRead(img, base, int2( 0,  2), lim),\n"
            @"                       fsrTapRead(img, base, int2( 1,  2), lim));\n"
            @"}\n"
            @"kernel void fsrFused(texture2d<half, access::read> img [[texture(0)]],\n"
            @"                     texture2d<half, access::write> dst [[texture(1)]],\n"
            @"                     constant FsrParams &k [[buffer(0)]],\n"
            @"                     uint2 tgid [[threadgroup_position_in_grid]],\n"
            @"                     uint2 lid [[thread_position_in_threadgroup]]) {\n"
            @"    threadgroup half4 tile[36][37];\n"
            @"    int2 tileOrigin = int2(tgid) * 30 - 1;\n"
            @"    int2 minOut = clamp(tileOrigin, int2(0), k.outLast);\n"
            @"    int2 maxOut = clamp(tileOrigin + 31, int2(0), k.outLast);\n"
            @"    int2 srcMin = int2(floor((float2(minOut) + 0.5f) * k.inOverOut - 0.5f)) - 1;\n"
            @"    int2 srcMax = int2(floor((float2(maxOut) + 0.5f) * k.inOverOut - 0.5f)) + 2;\n"
            @"    int2 span = srcMax - srcMin + 1;\n"
            @"    bool preload = span.x <= 36 && span.y <= 36;\n"
            @"    if (preload) {\n"
            @"        uint linear = lid.y * 16u + lid.x;\n"
            @"        uint count = uint(span.x * span.y);\n"
            @"        for (uint idx = linear; idx < count; idx += 256u) {\n"
            @"            uint sy = idx / uint(span.x);\n"
            @"            uint sx = idx - sy * uint(span.x);\n"
            @"            int2 coord = clamp(srcMin + int2(int(sx), int(sy)), int2(0), k.inLast);\n"
            @"            half3 rgb = img.read(uint2(coord)).rgb;\n"
            @"            tile[sy][sx] = half4(rgb, fsrLuma(rgb));\n"
            @"        }\n"
            @"        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            @"    }\n"
            @"    uint2 lp0 = lid * 2u;\n"
            @"    half4 easu[4];\n"
            @"    for (uint dy = 0u; dy < 2u; dy++) {\n"
            @"        for (uint dx = 0u; dx < 2u; dx++) {\n"
            @"            uint i = dy * 2u + dx;\n"
            @"            uint2 lp = lp0 + uint2(dx, dy);\n"
            @"            if ((lp.x == 0u || lp.x == 31u) && (lp.y == 0u || lp.y == 31u)) {\n"
            @"                easu[i] = half4(0.0h);\n"
            @"                continue;\n"
            @"            }\n"
            @"            int2 outPos = tileOrigin + int2(lp);\n"
            @"            if (outPos.x > k.outLast.x + 1 || outPos.y > k.outLast.y + 1) {\n"
            @"                easu[i] = half4(0.0h);\n"
            @"                continue;\n"
            @"            }\n"
            @"            if (preload) {\n"
            @"                int2 clampedOut = clamp(outPos, int2(0), k.outLast);\n"
            @"                float2 pp = (float2(clampedOut) + 0.5f) * k.inOverOut - 0.5f;\n"
            @"                int2 base = int2(floor(pp));\n"
            @"                half2 f = half2(pp - float2(base));\n"
            @"                int2 rel = base - srcMin;\n"
            @"                uint rx = uint(rel.x), ry = uint(rel.y);\n"
            @"                easu[i] = fsrEasuEval(f,\n"
            @"                                      tile[ry - 1u][rx],      tile[ry - 1u][rx + 1u],\n"
            @"                                      tile[ry][rx - 1u],      tile[ry][rx],\n"
            @"                                      tile[ry][rx + 1u],      tile[ry][rx + 2u],\n"
            @"                                      tile[ry + 1u][rx - 1u], tile[ry + 1u][rx],\n"
            @"                                      tile[ry + 1u][rx + 1u], tile[ry + 1u][rx + 2u],\n"
            @"                                      tile[ry + 2u][rx],      tile[ry + 2u][rx + 1u]);\n"
            @"            } else {\n"
            @"                easu[i] = fsrEasuDirect(img, outPos, k);\n"
            @"            }\n"
            @"        }\n"
            @"    }\n"
            @"    if (preload) threadgroup_barrier(mem_flags::mem_threadgroup);\n"
            @"    for (uint dy = 0u; dy < 2u; dy++) {\n"
            @"        for (uint dx = 0u; dx < 2u; dx++) {\n"
            @"            uint2 lp = lp0 + uint2(dx, dy);\n"
            @"            tile[lp.y][lp.x] = easu[dy * 2u + dx];\n"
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
            @"            half4 e = tile[lp.y][lp.x];\n"
            @"            half4 b = tile[lp.y - 1u][lp.x];\n"
            @"            half4 d = tile[lp.y][lp.x - 1u];\n"
            @"            half4 r = tile[lp.y][lp.x + 1u];\n"
            @"            half4 h = tile[lp.y + 1u][lp.x];\n"
            @"            half bL2 = b.w, dL2 = d.w, eL2 = e.w, rL2 = r.w, hL2 = h.w;\n"
            @"            half nz = 0.25h * (bL2 + dL2 + rL2 + hL2) - eL2;\n"
            @"            half rMax = max(max(max(bL2, dL2), max(rL2, hL2)), eL2);\n"
            @"            half rMin = min(min(min(bL2, dL2), min(rL2, hL2)), eL2);\n"
            @"            nz = -0.5h * saturate(abs(nz) / max(rMax - rMin, 1.0h / 256.0h)) + 1.0h;\n"
            @"            half3 rMn = min(min(b.rgb, d.rgb), min(r.rgb, h.rgb));\n"
            @"            half3 rMx = max(max(b.rgb, d.rgb), max(r.rgb, h.rgb));\n"
            @"            half3 hitMin = rMn / max(4.0h * rMx, half3(1.0h / 256.0h));\n"
            @"            half3 hitMax = (1.0h - rMx) / min(4.0h * rMn - 4.0h, half3(-1.0h / 256.0h));\n"
            @"            half3 lobeRGB = max(-hitMin, hitMax);\n"
            @"            half lobe = max(-0.1875h, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0h)) * sharp * nz;\n"
            @"            half3 outColor = saturate((lobe * (b.rgb + d.rgb + r.rgb + h.rgb) + e.rgb) / (4.0h * lobe + 1.0h));\n"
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
                    log([@"PINGUIN screen: FSR 1.0 shader could not be built; falling back to display stretch: "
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
        [self note:[NSString stringWithFormat:@"PINGUIN screen: Scale %@ from now", ScaleNames[upscaler]]];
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
    return [NSString stringWithFormat:@"PINGUIN MetalFX: %@, spatial %@, temporal %@, frame interpolation %@",
            _device.name ?: @"no Metal device", spatial ? @"yes" : @"no", temporal ? @"yes" : @"no",
            interpolation ? @"yes" : @"no"];
}

- (void)failBenchScale:(NSString *)reason {
    if (atomic_exchange(&_benchScaleFailed, true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.log) self.log([@"PINGUIN FAIL bench: " stringByAppendingString:reason]);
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

- (uint64_t)gpuFrames {
    return atomic_load(&_gpuFrames);
}

- (void)whenNextGPUFrame:(void (^)(void))done {
    if (!done) return;
    os_unfair_lock_lock(&_gpuWaitersLock);
    if (!_gpuWaiters) _gpuWaiters = [NSMutableArray array];
    [_gpuWaiters addObject:[done copy]];
    atomic_store(&_gpuWaiting, true);
    os_unfair_lock_unlock(&_gpuWaitersLock);
}

- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height {
    double entered = atomic_load_explicit(&_traceQuay, memory_order_relaxed) ? CACurrentMediaTime() : 0;
    ScreenBenchOutput mode = atomic_load(&_benchOutput);
    if (!_device || texture.device != _device || texture.width < width || texture.height < height) {
        if (mode) [self failBenchScale:@"the swapchain texture is incompatible with the direct presenter"];
        return NO;
    }
    // An sRGB swapchain's texture is shown through a UNORM view of it. Metal views across that pair without
    // MTLTextureUsagePixelFormatView, which KosmicKrisp leaves out of it to keep its lossless compression.
    if (texture.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) {
        texture = [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    }
    if (!texture || texture.pixelFormat != MTLPixelFormatBGRA8Unorm) {
        if (mode) [self failBenchScale:@"the swapchain texture is incompatible with the direct presenter"];
        return NO;
    }
    atomic_store(&_directAt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    atomic_fetch_add(&_gpuFrames, 1);
    if (atomic_load(&_gpuWaiting)) {
        os_unfair_lock_lock(&_gpuWaitersLock);
        NSArray<void (^)(void)> *waiters = _gpuWaiters;
        _gpuWaiters = nil;
        atomic_store(&_gpuWaiting, false);
        os_unfair_lock_unlock(&_gpuWaitersLock);
        for (void (^done)(void) in waiters) dispatch_async(dispatch_get_main_queue(), done);
    }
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
    if (atomic_load_explicit(&_shownArea, memory_order_relaxed)) atomic_store(&_shownArea, 0);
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
                        log(@"PINGUIN screen: MetalFX would not take the game's frames; the display stretches them");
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
        [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation's wide search %@, hold %@ from now",
                                              wide ? @"on" : @"off", hold ? @"on" : @"off"]];
}

- (BOOL)wideSearch { return atomic_load(&_wideSearch); }
- (BOOL)hold { return atomic_load(&_hold); }

- (void)useShortQueue:(BOOL)on {
    if (atomic_exchange(&_shortQueue, on) != on)
        [self note:[NSString stringWithFormat:@"PINGUIN screen: short screen queue %@ from now", on ? @"on" : @"off"]];
}

- (BOOL)generateFrames:(BOOL)generate screenRate:(NSInteger)screenRate cycle:(BOOL)cycle {
    if (generate && !_generator) {
        NSString *error = nil;
        _generator = [FrameGenerator generatorWithDevice:_device error:&error];
        if (!_generator) [self note:[@"PINGUIN screen: no frame generation: " stringByAppendingString:error ?: @"?"]];
        else if (_generator.lightFallback)
            [self note:[@"PINGUIN screen: frame generation without its lighting pass: " stringByAppendingString:_generator.lightFallback]];
        if (_generator.depthFallback)
            [self note:[@"PINGUIN screen: frame generation without the game's depth: " stringByAppendingString:_generator.depthFallback]];
        // What MetalFX offers on this device, once: whether its interpolation or temporal scaler could take over.
        static dispatch_once_t once;
        dispatch_once(&once, ^{ [self note:[self metalFXCapabilities]]; });
    }
    // The game's depth is wanted from now on while frames are made: the host makes the depth images a game creates
    // from then on copyable (TRANSFER_SRC), not before, and not while generation is off.
    pinguin_native_want_depth(generate && _generator && !_generator.depthFallback);
    _depthNoted = UINT64_MAX;  // the first frame says whether the game's depth came
    _depthOffUntil = 0;
    _depthFlatRun = 0;
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    atomic_store(&_wideSearch, [defaults boolForKey:FrameGenWideKey]);
    atomic_store(&_hold, [defaults boolForKey:FrameGenHoldKey]);
    for (int i = 0; i < GenerationOff; i++)
        for (int slot = 0; slot < 8; slot++) _worstCost[i][slot] = -1;
    atomic_store(&_dumpFloorMicro, 0);
    atomic_store(&_lastCostMicro, 0);
    // Playing, the multiplier chosen (auto starts at 2): the engine started the game at the screen's rate divided by
    // it (PINGUIN_DISPLAY_HZ). The bench makes one frame between each two, as always.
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
    // Without frame generation the game is paced to the rate shown, at once if it runs; the bench keeps its own.
    pinguin_native_set_pace(cycle ? 0 : generate && _generator ? (unsigned)atomic_load(&_gameRate) : (unsigned)shown);
    _generationReports = 0;
    for (int i = 0; i < GenerationOff; i++) atomic_store(&_dumps[i], 0);
    // The presenter thread's own counts start over on that thread, at its next game frame: a game may be running.
    atomic_store(&_presenterRestart, YES);
    atomic_store(&_presenterIdleNs, 0);
    atomic_store(&_sharedMilli, 0);
    atomic_store(&_generationCycles, cycle);
    atomic_store(&_generationMode, cycle ? 0 : (int)PinguinFrameGenerationPreset());
    atomic_store(&_generate, generate && _generator != nil);
    // A game may be running: the screen's refresh rate follows at once, as for useShownRate:.
    __weak Screen *weak = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        Screen *s = weak;
        if (s && s->_rateLink) [s askForFastRefresh];
    });
    return !generate || _generator != nil;
}

- (BOOL)generating { return atomic_load(&_generate); }

// Says when the game's depth starts coming with its frames, changes, or stops (presenter thread).
- (void)noteDepth:(id<MTLTexture>)depth flags:(unsigned)flags {
    uint64_t now = depth ? (uint64_t)depth.width | (uint64_t)depth.height << 16 | (uint64_t)depth.pixelFormat << 32 |
                               (uint64_t)(flags & 3) << 48
                         : 0;
    if (now == _depthNoted) return;
    _depthNoted = now;
    [self note:depth ? [NSString stringWithFormat:@"PINGUIN screen: frame generation with the game's depth, %lux%lu, Metal "
                                                  @"format %lu%@%@", (unsigned long)depth.width, (unsigned long)depth.height,
                                                  (unsigned long)depth.pixelFormat, flags & 1 ? @", reversed" : @"",
                                                  flags & 2 ? @", upside down" : @""]
                     : @"PINGUIN screen: frame generation without the game's depth from now (none drawn into, or a menu)"];
}
- (int)multiplier { return atomic_load(&_multiplier); }
- (int)factor { return atomic_load(&_factor); }

- (void)useMultiplier:(int)multiplier {
    if (multiplier != 0 && (multiplier < 2 || multiplier > 4)) multiplier = 2;
    atomic_store(&_multiplier, multiplier);
    if (atomic_load(&_generate) && !atomic_load(&_generationCycles)) atomic_store(&_factorWanted, multiplier);
}

- (void)useShownRate:(long)rate {
    if (rate < 24 || rate > _fastestRate) rate = _fastestRate;
    if (atomic_load(&_generate)) {
        if (!atomic_load(&_generationCycles)) atomic_store(&_screenRateWanted, rate);
        return;
    }
    // Without frame generation, the game draws at the rate shown: paced to it from its next frame, and the screen
    // refreshes at it.
    PinguinSetGameShownRate(rate);
    pinguin_native_set_pace((unsigned)rate);
    [self note:[NSString stringWithFormat:@"PINGUIN screen: %ld frames a second shown, the game paced to it", rate]];
    __weak Screen *weak = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        Screen *s = weak;
        if (s && s->_rateLink) [s askForFastRefresh];
    });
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
    pinguin_native_set_pace((unsigned)rate);
    int multiplier = atomic_load(&_multiplier);
    if (_pacedOff) {
        [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation off: the game is paced to %ld "
                                              @"frames a second, the rate shown, and none are made (x%d %@ when they "
                                              @"are on again; the screen refreshing %ld times a second); %@; heat %@",
                                              rate, factor, multiplier ? @"chosen" : @"auto",
                                              atomic_load(&_refreshRate), why, heat_name()]];
        return;
    }
    [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation x%d -> x%d (%@): the game is paced to %ld "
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
        [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation x%d (%@) from the game's first "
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
        // The multiplier chosen, not the factor now: a lower rate shown may have held it under that (x3 at 30), and a
        // higher one gives it back. Auto goes on from the factor now.
        [self changeFactor:atomic_load(&_multiplier) ?: atomic_load(&_factor)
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
            [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation x%d (auto): the game holds %.1f "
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
// start shows what playing rarely does). Encoded in a command buffer of its own after the made frame's. The game frame
// before the two (earlier, kept by presentGenerating: while dumps are on and frames are made) is saved with them as
// <...>-0-earlier.png: 0-earlier and 3-after are then a pair two game frames apart whose real frame between is
// 1-before, a truth to measure frame generation against on the PC (tools/framegen).
enum { DumpsEach = 2, DumpsPlaying = 6, WarmFrames = 30 };
static const double DumpEvery = 0.5;
- (void)dumpFrom:(FrameGenerator *)generator made:(id<MTLTexture>)made earlier:(id<MTLTexture>)earlier mode:(int)mode
          factor:(int)factor width:(unsigned)width height:(unsigned)height {
    id<MTLTexture> previous = generator.previous, latest = generator.latest;
    NSString *directory = self.dumpDirectory;
    if (!previous || !latest || !directory || mode < 0 || mode >= GenerationOff) return;
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    NSArray<id<MTLTexture>> *frames = earlier ? @[earlier, previous, made, latest] : @[previous, made, latest];
    NSArray<id<MTLBuffer>> *pixels = [self copyOut:frames width:width height:height in:buffer];
    // The made frame's totals, copied before the generator uses their buffer again.
    id<MTLBuffer> totals = [_device newBufferWithLength:FrameGenTotalsBytes options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = pixels && totals ? [buffer blitCommandEncoder] : nil;
    if (!blit) return;  // the buffer is dropped unsent
    [blit copyFromBuffer:generator.lastTotals sourceOffset:0 toBuffer:totals destinationOffset:0 size:FrameGenTotalsBytes];
    [blit endEncoding];
    NSArray<NSString *> *parts = earlier ? @[@"0-earlier", @"1-before", @"2-shown", @"3-after"]
                                         : @[@"1-before", @"2-shown", @"3-after"];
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
        [self note:[NSString stringWithFormat:@"PINGUIN screen: frame generation dump %@-%d: match %.4f, motion %.1f px "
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
// schedule moves one hold later (pinguin_native_delay_pace): the screen shows a waiting frame while the game sleeps longer,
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
        if (ask) pinguin_native_delay_pace((unsigned)lround(hold * 1e6));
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
    if (atomic_exchange(&_presenterRestart, NO)) {
        _madeSinceProbe = 0;
        _lastDumpAt = 0;
        _lastGameFrameAt = 0;
        _presenterLeftAt = 0;
    }
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    FrameGenerator *generator = _generator;
    int mode = atomic_load(&_generationMode);
    BOOL on = generator && mode != GenerationOff;
    // The game's depth only while frames are made (the guest copies it after each frame: nothing otherwise), and not
    // for a minute after it came all one value (no scene in it: an empty copy, or one cleared after the scene).
    pinguin_native_want_depth(on && !generator.depthFallback && CACurrentMediaTime() >= _depthOffUntil);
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
        // With dumps on, the frame about to leave the generator is kept for them (the game frame before the pair):
        // one copy a game frame, and nothing while frame generation is off or the dumps are.
        id<MTLTexture> leaving = generator.previous;
        _earlierKept = NO;
        if (self.dumpDirectory && leaving && leaving.width == width && leaving.height == height) {
            if (!_earlier || _earlier.width != width || _earlier.height != height) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:leaving.pixelFormat
                                                                                             width:width height:height
                                                                                         mipmapped:NO];
                d.storageMode = MTLStorageModePrivate;
                d.usage = MTLTextureUsageShaderRead;
                _earlier = [_device newTextureWithDescriptor:d];
            }
            id<MTLBlitCommandEncoder> keep = _earlier ? [copy blitCommandEncoder] : nil;
            if (keep) {
                [keep copyFromTexture:leaving toTexture:_earlier];
                [keep endEncoding];
                _earlierKept = YES;
            }
        } else if (!self.dumpDirectory) {
            _earlier = nil;
        }
        void *depthTexture = NULL;
        unsigned depthFlags = 0;
        id<MTLTexture> depth =
            pinguin_native_present_depth(&depthTexture, &depthFlags) ? (__bridge id<MTLTexture>)depthTexture : nil;
        [self noteDepth:depth flags:depthFlags];
        if ([generator copyFrame:texture width:width height:height depth:depth reversed:(depthFlags & 1) != 0
                      upsideDown:(depthFlags & 2) != 0 in:copy]) {
            latest = generator.latest;
            NSString *way = depth ? [generator takeDepthWayNote] : nil;  // which way up its depth was read, and why
            if (way) {
                [self note:way];
                _depthFlatRun = 0;  // it told something: a depth with a scene in it
            }
            if (depth && [generator takeDepthFlat]) {
                // No scene in it: the guest stops copying it and the host stops storing it, 60 s, then twice as long
                // each time it comes flat again, up to 10 minutes.
                double wait = MIN(60.0 * (double)(1 << MIN(_depthFlatRun, 4)), 600.0);
                _depthFlatRun++;
                _depthOffUntil = CACurrentMediaTime() + wait;
                pinguin_native_want_depth(0);
                [self note:[NSString stringWithFormat:@"PINGUIN screen: the game's depth came all one value, no scene in "
                                                      @"it (an empty copy, or one cleared after the scene was drawn): not "
                                                      @"asked for again for %.0f s", wait]];
            }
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
                atomic_fetch_add(&self->_litMilli, (uint64_t)(t.lit * 1e3));
                if (t.camera >= 0.5) atomic_fetch_add(&self->_cameraFrames, 1);
                atomic_fetch_add(&self->_cameraShareMilli, (uint64_t)(t.cameraShare * 1e3));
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
        [self dumpFrom:generator made:dumped earlier:_earlierKept ? _earlier : nil mode:mode factor:factor width:width
                height:height];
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
    uint64_t peak = atomic_exchange(&_peakMilli, 0), lit = atomic_exchange(&_litMilli, 0);
    uint64_t camera = atomic_exchange(&_cameraFrames, 0), cameraShare = atomic_exchange(&_cameraShareMilli, 0);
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
        @"match %.3f, %llu cuts, %llu held (wide search %@, hold %@), lighting pass on %.0f%%, camera from the game's "
        @"depth on %.0f%% (its motion on %.0f%% of the picture), largest motion %.0f px, "
        @"%.2f%% of the coarse "
        @"cells 128 px or more; GPU busy by part %.2f game, %.2f copy, %.2f made, %.2f made shown, %.2f game shown, "
        @"%.2f probe, %.2f keep ms a game frame; clock probe %.0f us fastest, %.0f us mean (check %.0f us); "
        @"shown %.1f game and %.1f made frames/s, %.1f ms after the frame before for game frames, %.1f for made ones, "
        @"longest %.0f ms, shortest %.1f, %u over 25 ms, %u not shown; game frame to screen %.1f ms; presenter %.2f ms "
        @"a game frame (GPU busy above is per game frame), %.2f ms waiting for the next (near 0: the game waits for the "
        @"screen), its frames over %.2f refreshes; multiplier x%d%@, game paced to %ld, %ld shown a second wanted, the "
        @"screen at %ld Hz",
        GenerationNames[mode], made / seconds, span[1], span[0],
        measured ? motion / 1e3 / measured : 0.0, measured ? cost / 1e6 / measured : 0.0, cuts, held,
        atomic_load(&_wideSearch) ? @"on" : @"off", atomic_load(&_hold) ? @"on" : @"off",
        measured ? lit / 10.0 / measured : 0.0, measured ? 100.0 * camera / measured : 0.0,
        measured ? cameraShare / 10.0 / measured : 0.0, peak / 1e3,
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
    // The FPS button's cap (NSUserDefaults "maxFps", which the engine passes on as PINGUIN_DISPLAY_HZ): the screen then
    // refreshes at that rate too. While a game runs, the rate it is paced for (PinguinGameShownRate, which useShownRate:
    // changes), and this runs again at each pause in its frames.
    // Generating frames, the frames a second to show (useShownRate:; the game at a fraction of that); on the bench, the
    // screen's fastest.
    NSInteger cap = self.benchFrameRate ?: PinguinGameShownRate() ?: [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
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
        // The size an upscaler enlarged the frames to, when it did (outputFor:).
        NSString *enlarged = frames && !CGSizeEqualToSize(_outputSize, _directSize) && _outputSize.width > 0
                             ? [NSString stringWithFormat:@" enlarged to %.0fx%.0f", _outputSize.width, _outputSize.height]
                             : @"";
        NSString *line = [NSString stringWithFormat:@"PINGUIN screen: refreshed %.1f times/s; heat %@%@; %.1f frames/s "
                                                    @"from the GPU at %.0fx%.0f%@, the GPU busy %.1f ms a frame (%.0f%% of "
                                                    @"the time, %.0f command buffers/s), the app's copy %.2f ms%@%@",
                                                    (_ticks - 1) / seconds, state >= 0 && state < 4 ? heat[state] : @"unknown",
                                                    info.lowPowerModeEnabled ? @", Low Power Mode on" : @"",
                                                    frames / seconds, _directSize.width, _directSize.height, enlarged,
                                                    per_frame, busy_ns / 1e7 / seconds,
                                                    buffers / seconds, frames ? copy_ns / 1e6 / (double)frames : 0.0, idle,
                                                    shown];
        _ticks = 1;
        _ticksSince = link.timestamp;
        if (self.log) self.log(line);
        // The game's GPU time by pass (GPUPasses.h), timed every other window; on the bench only when its plan asks.
        NSString *passes = GPUPassesReport(seconds, frames, (!self.benchFrameRate || self.benchPasses) && !mode);
        if (passes && self.log) self.log([@"PINGUIN screen: " stringByAppendingString:passes]);
        // Frame generation's time by stage (FrameGen.h timeStages): every other window too, so the windows between show
        // what timing them costs; on the bench as the passes.
        FrameGenerator *generator = _generator;
        if (generator) {
            NSString *stages = [generator takeStageTimes];
            if (stages && self.log) self.log([@"PINGUIN screen: " stringByAppendingString:stages]);
            generator.timeStages = atomic_load(&_generate) && (!self.benchFrameRate || self.benchPasses) && !mode &&
                                   !generator.timeStages;
        }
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

// With bgra NULL, shows the last frame again (the part shown changed while the X screen stood still).
- (BOOL)showFrame:(const uint8_t *)bgra width:(unsigned)width height:(unsigned)height {
    // While a program's frames come straight from the GPU, the X server's screen behind them is not shown.
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - atomic_load(&_directAt) < 500000000u) return NO;
    if (!_device || atomic_exchange(&_inFlight, true)) return NO;
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    if (!bgra && (!_texture || _texture.width != width || _texture.height != height)) {
        atomic_store(&_inFlight, false);
        return NO;
    }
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
    // Only the windows' box when they leave part of the screen empty: the drawable takes its size, and the layer
    // scales it to the view keeping its shape, centred (a 512x512 splash in a corner fills the height instead).
    uint64_t area = atomic_load(&_wantedArea);
    unsigned ax = (unsigned)(area >> 48), ay = (unsigned)(area >> 32 & 0xffff);
    unsigned aw = (unsigned)(area >> 16 & 0xffff), ah = (unsigned)(area & 0xffff);
    if (!area || !aw || !ah || ax + aw > width || ay + ah > height) area = 0, ax = ay = 0, aw = width, ah = height;
    if (!_texture) {
        atomic_store(&_inFlight, false);
        return NO;
    }
    // The texture is free: the previous frame's copy completed before _inFlight was cleared.
    if (bgra)
        [_texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bgra bytesPerRow:width * 4];
    if (![self drawableSizeReady:CGSizeMake(aw, ah)]) {
        // The drawables change size on the main thread: the frame is shown once they have, even if no other comes.
        atomic_store(&_inFlight, false);
        __weak Screen *weak = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            @autoreleasepool { [weak showFrame:NULL width:width height:height]; }
        });
        return NO;
    }
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable || drawable.texture.width != aw || drawable.texture.height != ah) {
        atomic_store(&_inFlight, false);
        return NO;
    }
    atomic_store(&_shownArea, area);
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    [blit copyFromTexture:_texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(ax, ay, 0)
               sourceSize:MTLSizeMake(aw, ah, 1) toTexture:drawable.texture destinationSlice:0 destinationLevel:0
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
    PinguinRFB *rfb = self.rfb;
    if (!rfb) return;
    dispatch_async(self.input, ^{ pinguin_rfb_key(rfb, keysym, 1); pinguin_rfb_key(rfb, keysym, 0); });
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
// `buttons` is RFB's mask: 1 left, 2 middle, 4 right, 8 and 16 a wheel step up and down. `edge`: a press or release
// of the left button, which the log counts.
- (void)sendPoint:(CGPoint)p buttons:(uint8_t)buttons edge:(BOOL)edge {
    PinguinRFB *rfb = self.rfb;
    CGRect area = [self shownArea];
    CGSize size = area.size, screen = self.frameSize;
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
    CGFloat x = (p.x - (self.bounds.size.width - size.width * scale) / 2) / scale;
    CGFloat y = (p.y - (self.bounds.size.height - size.height * scale) / 2) / scale;
    if (buttons && !_buttons && (x < 0 || x >= size.width || y < 0 || y >= size.height)) return;
    x += area.origin.x;
    y += area.origin.y;
    if (screen.width) size = screen;  // clamped to the whole screen
    _buttons = buttons;
    atomic_store_explicit(&gScreenTouchDown, buttons != 0, memory_order_relaxed);
    uint16_t px = (uint16_t)MIN(MAX(x, 0), size.width - 1), py = (uint16_t)MIN(MAX(y, 0), size.height - 1);
    _lastPx = px;
    _lastPy = py;
    // The first presses and releases are logged, and every failed send, to tell lost input from a stuck server.
    BOOL logThis = (edge || buttons > 1) && _logged < 24;
    if (logThis) _logged++;
    void (^log)(NSString *) = self.log;
    dispatch_async(self.input, ^{
        int r = pinguin_rfb_pointer(rfb, px, py, buttons);
        if ((logThis || r) && log) {
            NSString *line = [NSString stringWithFormat:@"PINGUIN input: pointer %u,%u buttons %u -> %d", px, py, buttons, r];
            dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
        }
    });
}
- (void)releaseTouch {
    if (!_buttons) return;
    [self forceReleaseRFBButtons];
}
- (void)forceReleaseRFBButtons {
    if (_gesture != GestureNone) _gesture = GestureDone;  // the fingers still down press nothing more
    _buttons = 0;
    atomic_store_explicit(&gScreenTouchDown, false, memory_order_relaxed);
    PinguinRFB *rfb = self.rfb;
    if (!rfb) return;
    uint16_t px = _lastPx, py = _lastPy;
    dispatch_async(self.input, ^{ pinguin_rfb_pointer(rfb, px, py, 0); });
}
- (void)clickAtX:(unsigned)x y:(unsigned)y times:(unsigned)times {
    PinguinRFB *rfb = self.rfb;
    if (!rfb) return;
    void (^log)(NSString *) = self.log;
    dispatch_async(self.input, ^{
        // There first, then pressed and released: Minecraft reads buttons once a frame. A double click's two presses
        // come 150 ms apart, with the button up for two frames between (its lists take 250 ms at most).
        pinguin_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 0);
        usleep(60000);
        int r = 0;
        for (unsigned i = 0; i < times; i++) {
            if (i) usleep(70000);
            r |= pinguin_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 1);
            usleep(i + 1 < times ? 80000 : 100000);
            r |= pinguin_rfb_pointer(rfb, (uint16_t)x, (uint16_t)y, 0);
        }
        int px = -1, py = -1;
        pinguin_native_x11_pointer_position(&px, &py);
        NSString *line = [NSString stringWithFormat:@"PINGUIN bench: clicked %u,%u%@ -> %d; the X pointer is at %d,%d",
                                                    x, y, times > 1 ? @" twice" : @"", r, px, py];
        if (log) dispatch_async(dispatch_get_main_queue(), ^{ log(line); });
    });
}
// Touch input, as a mouse: a tap clicks the left button, and a finger that moves 10 points presses it where it landed
// and drags with it. A finger held still for half a second right-clicks where it landed, with a tick, as a long press
// does on a touch screen; the finger left down then does nothing more. A second finger that lands before either makes
// the pair a right click where the first finger landed when both lift soon without moving. Once they move, the pair works a camera as in a map: the middle button is held from where they
// started and drags to their midpoint once it has moved 10 points (dragging a camera in most strategy and sandbox
// games), and the pinch turns the wheel at the same time: a step up each time they spread by pinchStep points, down
// each time they close by as much.
static const CGFloat TouchSlop = 10;
static const CFTimeInterval TouchHold = 0.5, TwoFingerTap = 0.35, PressSettle = 0.05;

static CGPoint midpoint(CGPoint a, CGPoint b) { return CGPointMake((a.x + b.x) / 2, (a.y + b.y) / 2); }
static CGFloat distance(CGPoint a, CGPoint b) { return hypot(a.x - b.x, a.y - b.y); }

// The pointer, with no button: it goes where a finger lands, before anything is pressed there.
- (void)hoverAt:(CGPoint)p {
    if (_buttons) return;
    [self sendPoint:p buttons:0 edge:NO];
    _hovered = p;
    _hoveredAt = CACurrentMediaTime();
}

// Before a press at `p`: the pointer goes there first, and the press follows 50 ms after it, in a later frame of the
// program. A game that moves its camera by the pointer's motion while a button is held took the jump from where the
// pointer last was, sent with the press, as part of the drag.
- (void)readyPressAt:(CGPoint)p {
    if (_buttons) return;  // a button is held: the pointer is where it is dragged
    if (!CGPointEqualToPoint(p, _hovered)) [self hoverAt:p];
    double wait = PressSettle - (CACurrentMediaTime() - _hoveredAt);
    if (wait > 0) {
        useconds_t us = (useconds_t)(wait * 1e6);
        dispatch_async(self.input, ^{ usleep(us); });
    }
}

// A press and release of `buttons` at `p`, with the button held 50 ms: programs that read the buttons once a frame see it.
- (void)clickButtons:(uint8_t)buttons at:(CGPoint)p {
    [self readyPressAt:p];
    [self sendPoint:p buttons:buttons edge:YES];
    uint8_t held = _buttons;
    if (held != buttons) return;  // outside the picture
    _buttons = 0;
    atomic_store_explicit(&gScreenTouchDown, false, memory_order_relaxed);
    PinguinRFB *rfb = self.rfb;
    uint16_t px = _lastPx, py = _lastPy;
    dispatch_async(self.input, ^{
        usleep(50000);
        pinguin_rfb_pointer(rfb, px, py, 0);
    });
}

// A wheel step with the buttons already held kept held, so a middle drag goes on through it.
// A wheel step comes with the middle button up: a pinch drags with it once its fingers' midpoint moves, and a game may
// take no wheel while it drags (in Hearts of Iron IV a pinch could then zoom one way only until the fingers lifted).
// The button goes down again where it was, so the drag goes on from there.
- (void)wheelStep:(uint8_t)button at:(CGPoint)p {
    uint8_t held = _buttons, dragging = held & 2;
    if (dragging) [self sendPoint:p buttons:held & ~2 edge:NO];
    uint8_t rest = _buttons;
    [self sendPoint:p buttons:rest | button edge:NO];
    if (_buttons == (rest | button)) [self sendPoint:p buttons:rest edge:NO];
    if (dragging && _buttons == rest) [self sendPoint:p buttons:rest | 2 edge:NO];
    if (!held) {
        _hovered = p;
        _hoveredAt = CACurrentMediaTime();
    }
}

- (void)pressLeftFrom:(CGPoint)start to:(CGPoint)now {
    _gesture = GestureLeft;
    [self readyPressAt:start];
    [self sendPoint:start buttons:1 edge:YES];
    if (!_buttons) {  // landed outside the picture
        _gesture = GestureDone;
        return;
    }
    if (!CGPointEqualToPoint(start, now)) [self sendPoint:now buttons:1 edge:NO];
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        if (_fingers.count >= 2) break;
        [_fingers addObject:touch];
        if (_fingers.count == 1) {
            if (_gesture != GestureNone) continue;  // a finger left down after a gesture ended
            _gesture = GesturePending;
            _gestureStart = _aim = [touch locationInView:self];
            [self hoverAt:_gestureStart];
            unsigned serial = ++_gestureSerial;
            __weak Screen *weak = self;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(TouchHold * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
                Screen *s = weak;
                if (!s || s->_gestureSerial != serial || s->_gesture != GesturePending || !s->_fingers.count) return;
                s->_gesture = GestureDone;
                [s clickButtons:4 at:s->_aim];
                UIImpactFeedbackGenerator *tick = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
                [tick impactOccurred];
            });
        } else if (_gesture == GesturePending) {
            CGPoint a = [_fingers[0] locationInView:self], b = [_fingers[1] locationInView:self];
            _gesture = GestureTwo;
            _gestureStart = midpoint(a, b);
            [self hoverAt:_gestureStart];
            _pinchLast = distance(a, b);
            _pinchUps = _pinchDowns = 0;
            _stepCount = 0;
            _pinchStart = _pinchLeast = _pinchMost = _pinchApart = _pinchLast;
            _secondAt = CACurrentMediaTime();
        }
    }
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (!_fingers.count) return;
    CGPoint first = [_fingers[0] locationInView:self];
    switch (_gesture) {
    case GesturePending:
        if (distance(first, _gestureStart) > TouchSlop) [self pressLeftFrom:_gestureStart to:first];
        break;
    case GestureLeft:
        if (_buttons) [self sendPoint:first buttons:_buttons edge:NO];
        break;
    case GestureTwo:
    case GestureCamera: {
        if (_fingers.count < 2) break;
        CGPoint second = [_fingers[1] locationInView:self], mid = midpoint(first, second);
        CGFloat apart = distance(first, second);
        _pinchApart = apart;
        _pinchLeast = MIN(_pinchLeast, apart);
        _pinchMost = MAX(_pinchMost, apart);
        CGFloat step = [self pinchStep];
        BOOL pinched = _pinchLast > 0 && fabs(apart - _pinchLast) > step;
        BOOL moved = distance(mid, _gestureStart) > TouchSlop;
        if (_gesture == GestureTwo && (pinched || moved)) _gesture = GestureCamera;
        if (_gesture != GestureCamera) break;
        if (!(_buttons & 2) && moved) {
            [self readyPressAt:_gestureStart];
            [self sendPoint:_gestureStart buttons:2 edge:YES];
        }
        if (_buttons & 2) [self sendPoint:mid buttons:_buttons edge:NO];
        if (_pinchLast > 0) {
            while (apart > _pinchLast + step) {
                _pinchUps++;
                [self queueWheel:1 at:mid];
                _pinchLast += step;
            }
            while (apart < _pinchLast - step) {
                _pinchDowns++;
                [self queueWheel:-1 at:mid];
                _pinchLast -= step;
            }
        }
        break;
    }
    default:
        break;
    }
}

- (void)endTouches:(NSSet<UITouch *> *)touches cancelled:(BOOL)cancelled {
    BOOL tracked = NO;
    CGPoint first = _fingers.count ? [_fingers[0] locationInView:self] : CGPointZero;
    for (UITouch *touch in touches) {
        if ([_fingers containsObject:touch]) tracked = YES;
    }
    // A finger that lands while the first holds the left button does not end its drag.
    if (_gesture == GestureLeft && _fingers.count && ![touches containsObject:_fingers[0]]) tracked = NO;
    if (tracked) {
        switch (_gesture) {
        case GesturePending:
            if (!cancelled) [self clickButtons:1 at:_gestureStart];
            break;
        case GestureLeft:
            if (_buttons) [self sendPoint:first buttons:0 edge:YES];
            break;
        case GestureTwo:
            if (!cancelled && CACurrentMediaTime() - _secondAt < TwoFingerTap) [self clickButtons:4 at:_aim];
            break;
        case GestureCamera:
            if (_buttons) [self sendPoint:[self panPoint] buttons:0 edge:YES];
            break;
        default:
            break;
        }
        if ((_gesture == GestureTwo || _gesture == GestureCamera) && _pinchStart > 0) {
            // What is still waiting goes on for at most WheelTail steps: a pinch's last steps, not a long run after it.
            int queued = _wheelQueue, dropped = 0;
            if (abs(_wheelQueue) > WheelTail) {
                dropped = abs(_wheelQueue) - WheelTail;
                _wheelQueue = _wheelQueue > 0 ? WheelTail : -WheelTail;
            }
            [self note:[NSString stringWithFormat:@"PINGUIN input: pinch ended (%@): %u wheel step(s) up, %u down; fingers "
                                                  @"%.0f pt apart at the start, %.0f least, %.0f most, %.0f last; %@; "
                                                  @"%d step(s) still queued, %d dropped",
                                                  cancelled ? @"cancelled" : _fingers.count > touches.count
                                                                                 ? @"one finger lifted"
                                                                                 : @"lifted",
                                                  _pinchUps, _pinchDowns, _pinchStart, _pinchLeast, _pinchMost,
                                                  _pinchApart, [self stepTiming], abs(queued), dropped]];
            _pinchStart = 0;
        }
        if (_gesture != GestureNone) _gesture = GestureDone;
    }
    for (UITouch *touch in touches) [_fingers removeObject:touch];
    if (!_fingers.count) _gesture = GestureNone;
}

// The fingers' travel for one wheel step: 3 % of the screen's short side (12 points on an iPhone), at least 10. A game
// zooms by a fixed amount for each step. Steps by a ratio of the distance (6 %) came closer together as the fingers did,
// so a pinch closing to the fingers touching sent about twice the steps of one spreading as far (Hearts of Iron IV
// zoomed out more than in); at 12 % a pinch came in a few visible jumps.
- (CGFloat)pinchStep {
    return MAX(10, MIN(self.bounds.size.width, self.bounds.size.height) * 0.03);
}

// A pinch's wheel steps go one every WheelPace, not as its fingers make them: fingers closing speed up at the end, and
// the several steps one move then made came as a burst, which many games turn into a faster zoom (zooming out started
// slow and ended in a rush, in most games). Steps either way cancel each other in the queue.
static const CFTimeInterval WheelPace = 0.030;
static const int WheelTail = 5;

- (void)queueWheel:(int)direction at:(CGPoint)p {
    if (_stepCount < sizeof(_stepTimes) / sizeof(_stepTimes[0])) _stepTimes[_stepCount++] = CACurrentMediaTime();
    _wheelQueue += direction;
    _wheelAt = p;
    if (_wheelTimer) return;
    _wheelTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(_wheelTimer, DISPATCH_TIME_NOW, (uint64_t)(WheelPace * NSEC_PER_SEC),
                              (uint64_t)(0.002 * NSEC_PER_SEC));
    __weak Screen *weak = self;
    dispatch_source_set_event_handler(_wheelTimer, ^{
        Screen *s = weak;
        if (!s) return;
        if (!s->_wheelQueue) {
            dispatch_source_cancel(s->_wheelTimer);
            s->_wheelTimer = nil;
            return;
        }
        int sign = s->_wheelQueue > 0 ? 1 : -1;
        s->_wheelQueue -= sign;
        [s wheelStep:sign > 0 ? 8 : 16 at:s->_wheelAt];
    });
    dispatch_resume(_wheelTimer);
}

// When a gesture's steps came: the most in any 100 ms, and how many a second in its first and last third.
- (NSString *)stepTiming {
    if (_stepCount < 2) return @"steps too few to time";
    unsigned most = 0;
    for (unsigned i = 0, j = 0; i < _stepCount; i++) {
        while (_stepTimes[i] - _stepTimes[j] > 0.1) j++;
        most = MAX(most, i - j + 1);
    }
    CFTimeInterval begin = _stepTimes[0], span = _stepTimes[_stepCount - 1] - begin;
    if (span <= 0) return [NSString stringWithFormat:@"%u step(s) at once", _stepCount];
    unsigned first = 0, last = 0;
    for (unsigned i = 0; i < _stepCount; i++) {
        if (_stepTimes[i] - begin < span / 3) first++;
        if (_stepTimes[i] - begin > span * 2 / 3) last++;
    }
    return [NSString stringWithFormat:@"steps over %.2f s, at most %u in 100 ms, %.0f a second in the first third, %.0f "
                                      @"in the last", span, most, first / (span / 3), last / (span / 3)];
}

// Where the middle button is let go: the two fingers' midpoint, or the last place sent when one already lifted.
- (CGPoint)panPoint {
    if (_fingers.count < 2) return [_fingers.firstObject locationInView:self];
    return midpoint([_fingers[0] locationInView:self], [_fingers[1] locationInView:self]);
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self endTouches:touches cancelled:NO]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self endTouches:touches cancelled:YES]; }
@end

static void (^follow_handler)(bool followed, int width, int height);  // pinguin_screen_set_follow_handler, main queue

// pinguin_native_set_follow_watcher's callback, on an engine thread.
static void tell_follow(int followed, unsigned width, unsigned height, void *context) {
    (void)context;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (follow_handler) follow_handler(followed != 0, (int)width, (int)height);
    });
}

void pinguin_screen_set_follow_handler(void (^handler)(bool followed, int width, int height)) {
    void (^copied)(bool, int, int) = [handler copy];
    void (^set)(void) = ^{
        follow_handler = copied;
        pinguin_native_set_follow_watcher(copied ? tell_follow : NULL, NULL);
    };
    if ([NSThread isMainThread]) set();
    else dispatch_async(dispatch_get_main_queue(), set);
}

void ScreenInstall(Screen *screen) {
    gActiveScreen = screen;
    pinguin_gamepad_set_touch_hooks(screen_is_touch_down, screen_force_release_rfb);
    __weak Screen *weak = screen;
    pinguin_gamepad_set_log(^(NSString *line) {
        void (^log)(NSString *) = weak.log;
        if (log) log(line);
    });
    pinguin_native_set_presenter(present_frame, (__bridge void *)screen);
}
