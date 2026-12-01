// Pinguin's iOS test shell: runs the engine's self-test and its X11 sessions (Mines, GL gears) and shows the
// X server's screen through its RFB socket.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
// MetalFX brings in <simd/math.h>, whose type-generic `log(x)` macro would take the screen's `log` blocks' calls.
#undef log
#import <QuartzCore/QuartzCore.h>
#import "Bench.h"
#import "PinguinEngine.h"
#include "mdnative.h"
#include "RFB.h"
#include <stdatomic.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdio.h>
#include <unistd.h>

// The X server's screen, drawn with Metal. A frame is copied into one texture, the GPU copies that into the layer's
// drawable, and iOS shows it: at most one frame is in flight, and frames that arrive meanwhile are dropped, so
// nothing queues in the app or in the system's render server whatever the X server's rate (the previous UIImage per
// frame piled up at 1280x800 until backboardd aborted). Touches become pointer events, typed text key events. The
// screen comes without the pointer, which a layer above it draws where the X server says it is, in its shape (a
// controller moving it in menus must be seen); a program that hides it hides it here too.
@interface Screen : UIView <UIKeyInput>
@property(nonatomic) MDRFB *rfb;
@property(nonatomic, strong) dispatch_queue_t input;
@property(nonatomic, copy) void (^log)(NSString *line);
@property(atomic) CGSize frameSize;  // the X screen's size in pixels, (0, 0) before the first frame
// Called on the RFB thread for each frame; returns NO when the frame was dropped.
- (BOOL)showFrame:(const uint8_t *)bgra width:(unsigned)width height:(unsigned)height;
- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height;
- (void)clear;
// Left clicks at (x, y) of the X screen, as the bench's (Bench.h): one, or two quickly for a double click.
- (void)clickAtX:(unsigned)x y:(unsigned)y times:(unsigned)times;
// The next frame straight from the GPU is saved as a PNG file at path (the bench's look at the menus).
- (void)snapshotTo:(NSString *)path;
// MetalFX (0) or the display's own stretching (1) for frames rendered smaller than the view, from the next frame.
- (void)useUpscaler:(int)upscaler;
// The bench's frames: shown when the display can take one at once, else dropped, so a program draws as fast as it can
// whatever the screen's refresh rate (60 Hz on an iPad, 120 on an iPhone 16 Pro), and devices compare.
- (void)showUnpaced:(BOOL)unpaced;
@end

// md_native_set_presenter's callback: guest Vulkan frames for the screen.
static int present_frame(void *texture, unsigned width, unsigned height, void *context) {
    @autoreleasepool {
        return [(__bridge Screen *)context presentTexture:(__bridge id<MTLTexture>)texture width:width height:height];
    }
}

// The GPU's real time on everything the app commits, MoltenVK's work for guest Vulkan included: every command buffer
// of the device's class gets a completion handler reading GPUStartTime and GPUEndTime (time_gpu replaces commit).
// Buffers that overlap on the GPU count once: busy is the union of their spans, in completion order.
static os_unfair_lock gpu_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t gpu_busy_ns, gpu_buffers;
static CFTimeInterval gpu_last_end;
static void (*original_commit)(id, SEL);

static void timed_commit(id buffer, SEL selector) {
    [(id<MTLCommandBuffer>)buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        CFTimeInterval start = done.GPUStartTime, end = done.GPUEndTime;
        if (start <= 0 || end <= start) return;
        os_unfair_lock_lock(&gpu_lock);
        if (start < gpu_last_end) start = gpu_last_end;
        if (end > start) gpu_busy_ns += (uint64_t)((end - start) * 1e9);
        if (end > gpu_last_end) gpu_last_end = end;
        gpu_buffers++;
        os_unfair_lock_unlock(&gpu_lock);
    }];
    original_commit(buffer, selector);
}

static void time_gpu(id<MTLCommandQueue> queue) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Method commit = class_getInstanceMethod(object_getClass([queue commandBuffer]), @selector(commit));
        if (commit) original_commit = (void (*)(id, SEL))method_setImplementation(commit, (IMP)timed_commit);
    });
}

// The GPU's busy time and command buffers since the last call.
static void gpu_take(uint64_t *busy_ns, uint64_t *buffers) {
    os_unfair_lock_lock(&gpu_lock);
    *busy_ns = gpu_busy_ns;
    *buffers = gpu_buffers;
    gpu_busy_ns = gpu_buffers = 0;
    os_unfair_lock_unlock(&gpu_lock);
}

@implementation Screen {
    uint8_t _buttons;
    unsigned _logged;
    id<MTLDevice> _device;
    id<MTLCommandQueue> _commands;
    id<MTLTexture> _texture;
    atomic_bool _inFlight;
    _Atomic uint64_t _directAt;  // when the last frame straight from the GPU came (presentTexture), in uptime ns
    CGSize _directSize;
    NSInteger _fastestRate;    // the screen's highest refresh rate
    _Atomic long _frameRate;   // the rate frames are shown at: the fastest, or the FPS button's cap
    CADisplayLink *_rateLink;  // asks iOS for it while frames come from the GPU (askForFastRefresh)
    atomic_bool _rateWanted;
    unsigned _ticks;           // the link's calls since _ticksSince (its timestamps): how often the screen refreshed
    CFTimeInterval _ticksSince;
    _Atomic uint64_t _directFrames, _copyNs;  // frames shown straight from the GPU, and the GPU's time copying them
    _Atomic uint64_t _scaledFrames;           // of those, enlarged by MetalFX
    _Atomic uint64_t _viewPixels;             // the view's size in pixels, width << 32 | height (layoutSubviews)
    _Atomic int _upscaler;                    // 0 MetalFX, 1 the display's own stretching (the Scale button)
    atomic_bool _unpaced;                     // showUnpaced:
    _Atomic int _waiting;                     // frames handed to the display and not yet on screen (when unpaced)
    _Atomic uint64_t _dropped;                // frames not shown, unpaced, because the display had one waiting
    CGSize _outputSize;                       // the drawables' size: the frame's, or the view's with MetalFX
    id _scaler;                               // id<MTLFXSpatialScaler> for _scalerIn to _scalerOut
    CGSize _scalerIn, _scalerOut;
    os_unfair_lock _snapshotLock;
    NSString *_snapshotPath;  // where the next direct frame goes as a PNG file (snapshotTo:)
    CALayer *_pointer;
    dispatch_source_t _pointerTimer;
    uint32_t _pointerSerial;
    BOOL _pointerShown;
}

+ (Class)layerClass { return CAMetalLayer.class; }

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _device = MTLCreateSystemDefaultDevice();
        _commands = [_device newCommandQueue];
        if (_commands) time_gpu(_commands);
        _fastestRate = UIScreen.mainScreen.maximumFramesPerSecond ?: 60;
        atomic_store(&_frameRate, (long)_fastestRate);
        atomic_store(&_upscaler, [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"] == 1 ? 1 : 0);
        _snapshotLock = OS_UNFAIR_LOCK_INIT;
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
// scaler, which sharpens edges, unless the Scale button says linear (NSUserDefaults "upscaler" 1): the frame is then
// copied as it is and the display stretches it. MetalFX needs iOS 16 and a frame the GPU can read in a shader.
- (CGSize)outputFor:(unsigned)width height:(unsigned)height texture:(id<MTLTexture>)texture {
    CGSize same = CGSizeMake(width, height);
    // Not for the bench, whose frames compare from one device to another.
    if (atomic_load(&_upscaler) != 0 || atomic_load(&_unpaced) || !(texture.usage & MTLTextureUsageShaderRead)) return same;
    uint64_t view = atomic_load(&_viewPixels);
    double k = MIN((double)(view >> 32) / width, (double)(view & 0xffffffffu) / height);
    if (k < 1.05) return same;
    if (@available(iOS 16.0, *)) {
        if (![MTLFXSpatialScalerDescriptor supportsDevice:_device]) return same;
    } else {
        return same;
    }
    return CGSizeMake((double)(((unsigned)lround(width * k)) & ~1u), (double)(((unsigned)lround(height * k)) & ~1u));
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
        _scalerIn = CGSizeMake(width, height);
        _scalerOut = CGSizeMake(output.width, output.height);
        if (!_scaler) return NO;
    }
    id<MTLFXSpatialScaler> scaler = _scaler;
    if ((texture.usage & scaler.colorTextureUsage) != scaler.colorTextureUsage ||
        (output.usage & scaler.outputTextureUsage) != scaler.outputTextureUsage)
        return NO;
    scaler.colorTexture = texture;
    scaler.outputTexture = output;
    scaler.inputContentWidth = width;
    scaler.inputContentHeight = height;
    [scaler encodeToCommandBuffer:buffer];
    return YES;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat scale = self.window.screen.nativeScale ?: UIScreen.mainScreen.nativeScale;
    uint64_t width = (uint64_t)lround(self.bounds.size.width * scale), height = (uint64_t)lround(self.bounds.size.height * scale);
    atomic_store(&_viewPixels, width << 32 | height);
}

- (void)useUpscaler:(int)upscaler { atomic_store(&_upscaler, upscaler); }

- (void)showUnpaced:(BOOL)unpaced {
    atomic_store(&_unpaced, unpaced);
    atomic_store(&_dropped, 0);
}

- (void)snapshotTo:(NSString *)path {
    os_unfair_lock_lock(&_snapshotLock);
    _snapshotPath = [path copy];
    os_unfair_lock_unlock(&_snapshotLock);
}

static void write_png(id<MTLBuffer> pixels, unsigned width, unsigned height, NSString *path) {
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(pixels.contents, width, height, 8, width * 4, rgb,
                                                 kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef image = context ? CGBitmapContextCreateImage(context) : NULL;
    if (image) [UIImagePNGRepresentation([UIImage imageWithCGImage:image]) writeToFile:path atomically:YES];
    if (image) CGImageRelease(image);
    if (context) CGContextRelease(context);
    CGColorSpaceRelease(rgb);
}

- (BOOL)presentTexture:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height {
    if (!_device || texture.device != _device || texture.pixelFormat != MTLPixelFormatBGRA8Unorm ||
        texture.width < width || texture.height < height)
        return NO;
    atomic_store(&_directAt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    if (!atomic_exchange(&_rateWanted, true)) dispatch_async(dispatch_get_main_queue(), ^{ [self askForFastRefresh]; });
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    CGSize size = CGSizeMake(width, height), output = [self outputFor:width height:height texture:texture];
    if (!CGSizeEqualToSize(_directSize, size) || !CGSizeEqualToSize(_outputSize, output)) {
        _directSize = size;
        _outputSize = output;
        self.frameSize = size;  // the X screen's: touches map to it
        dispatch_async(dispatch_get_main_queue(), ^{ layer.drawableSize = output; });
        return YES;  // dropped: the drawables get the new size first
    }
    // Unpaced (the bench), a frame the display cannot take at once is dropped rather than waited for: one handed over
    // and not yet on screen is the most, so a drawable is always free.
    BOOL unpaced = atomic_load(&_unpaced);
    if (unpaced && atomic_load(&_waiting) > 0) {
        atomic_fetch_add(&_dropped, 1);
        atomic_fetch_add(&_directFrames, 1);
        return YES;
    }
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable || drawable.texture.width != output.width || drawable.texture.height != output.height) return YES;
    id<MTLCommandBuffer> buffer = [_commands commandBuffer];
    BOOL scaled = NO;
    if (output.width != width) {
        if (@available(iOS 16.0, *)) scaled = [self upscale:texture width:width height:height to:drawable.texture in:buffer];
        if (!scaled) {
            // MetalFX would not take these textures: the frame is copied as it is from the next one on.
            atomic_store(&_upscaler, 1);
            void (^log)(NSString *) = self.log;
            if (log)
                dispatch_async(dispatch_get_main_queue(), ^{
                    log(@"MD NATIVE screen: MetalFX would not take the game's frames; the display stretches them");
                });
            return YES;
        }
        atomic_fetch_add(&_scaledFrames, 1);
    } else {
        id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toTexture:drawable.texture destinationSlice:0
             destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    }
    os_unfair_lock_lock(&_snapshotLock);
    NSString *snapshot = _snapshotPath;
    _snapshotPath = nil;
    os_unfair_lock_unlock(&_snapshotLock);
    id<MTLBuffer> pixels = snapshot ? [_device newBufferWithLength:(NSUInteger)width * height * 4
                                                           options:MTLResourceStorageModeShared] : nil;
    if (pixels) {
        id<MTLBlitCommandEncoder> copy = [buffer blitCommandEncoder];
        [copy copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toBuffer:pixels destinationOffset:0
       destinationBytesPerRow:width * 4 destinationBytesPerImage:(NSUInteger)width * height * 4];
        [copy endEncoding];
    }
    if (unpaced) {
        _Atomic int *waiting = &_waiting;
        atomic_fetch_add(waiting, 1);
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) { atomic_fetch_sub(waiting, 1); }];
        [buffer presentDrawable:drawable];
    } else {
        // At the screen's fastest rate: without saying so, iOS kept the display at 60 Hz for these frames.
        [buffer presentDrawable:drawable afterMinimumDuration:1.0 / (double)atomic_load(&_frameRate)];
    }
    [buffer commit];
    [buffer waitUntilCompleted];  // the guest may draw into its image again once this returns
    if (buffer.GPUEndTime > buffer.GPUStartTime)
        atomic_fetch_add(&_copyNs, (uint64_t)((buffer.GPUEndTime - buffer.GPUStartTime) * 1e9));
    atomic_fetch_add(&_directFrames, 1);
    if (pixels)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ write_png(pixels, width, height, snapshot); });
    return YES;
}

// A display link asking for the screen's fastest refresh (ProMotion's 120 Hz) while frames come from the GPU: iOS
// otherwise keeps an app's display at 60 Hz. It goes once they stop for a second, to spare the battery.
- (void)askForFastRefresh {
    if (_rateLink) return;
    // The FPS button's cap (NSUserDefaults "maxFps", which the engine passes on as MD_DISPLAY_HZ): the screen then
    // refreshes at that rate too.
    NSInteger cap = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    atomic_store(&_frameRate, cap >= 24 && cap < _fastestRate ? cap : _fastestRate);
    _rateLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(refreshTick:)];
    float fastest = (float)atomic_load(&_frameRate);
    _rateLink.preferredFrameRateRange = CAFrameRateRangeMake(fastest > 80 ? 80 : fastest, fastest, fastest);
    [_rateLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)refreshTick:(CADisplayLink *)link {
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
        NSString *shown = scaled ? [NSString stringWithFormat:@", shown at %.0fx%.0f by MetalFX", _outputSize.width,
                                                              _outputSize.height]
                                 : @"";
        if (atomic_load(&_unpaced))
            shown = [shown stringByAppendingFormat:@", unpaced: %.1f/s not shown", dropped / seconds];
        NSString *line = [NSString stringWithFormat:@"MD NATIVE screen: refreshed %.1f times/s; heat %@%@; %.1f frames/s "
                                                    @"from the GPU at %.0fx%.0f, the GPU busy %.1f ms a frame (%.0f%% of "
                                                    @"the time, %.0f command buffers/s), the app's copy %.2f ms%@",
                                                    (_ticks - 1) / seconds, state >= 0 && state < 4 ? heat[state] : @"unknown",
                                                    info.lowPowerModeEnabled ? @", Low Power Mode on" : @"",
                                                    frames / seconds, _directSize.width, _directSize.height,
                                                    per_frame, busy_ns / 1e7 / seconds,
                                                    buffers / seconds, frames ? copy_ns / 1e6 / (double)frames : 0.0, shown];
        _ticks = 1;
        _ticksSince = link.timestamp;
        if (self.log) self.log(line);
    }
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - atomic_load(&_directAt) < 1000000000u) return;
    [_rateLink invalidate];
    _rateLink = nil;
    _ticks = 0;
    _ticksSince = 0;
    atomic_store(&_directFrames, 0);
    atomic_store(&_copyNs, 0);
    atomic_store(&_scaledFrames, 0);
    uint64_t busy_ns, buffers;
    gpu_take(&busy_ns, &buffers);  // the next measure starts with the next direct frames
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
        CGSize size = CGSizeMake(width, height);
        self.frameSize = size;
        dispatch_async(dispatch_get_main_queue(), ^{ layer.drawableSize = size; });
        atomic_store(&_inFlight, false);
        return NO;  // the drawables get the new size first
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
    if (!size.width || !rfb) return;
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
    NSArray<NSLayoutConstraint *> *_normalLayout, *_fullLayout;
    UIButton *_keyboardButton;
    BOOL _fullScreen;
    Bench *_bench;  // the bench running, which sees every line of the session
}

static _Atomic unsigned frames_received;

static void receive_frame(void *context, unsigned width, unsigned height, const uint8_t *bgra) {
    Screen *screen = (__bridge Screen *)context;
    static unsigned frames, shown, reported_frames, reported_shown;
    static double last;
    frames++;
    atomic_fetch_add(&frames_received, 1);
    if ([screen showFrame:bgra width:width height:height]) shown++;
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
                                   [self button:@"Desktop" action:@selector(desktop)],
                                   [self button:@"Cube" action:@selector(cube)],
                                   [self button:@"Godot game" action:@selector(godot)],
                                   [self button:@"Java" action:@selector(java)],
                                   [self button:@"Minecraft" action:@selector(minecraft)]];
    NSArray<UIButton *> *steam = @[[self button:@"Install Steam" action:@selector(installSteam)],
                                   [self button:@"Steam" action:@selector(steam)],
                                   [self button:@"FEX test" action:@selector(fexTest)],
                                   [self button:@"Vulkan" action:@selector(vulkanTest)],
                                   [self button:@"x86 cube" action:@selector(x86Cube)],
                                   [self button:@"OpenGL" action:@selector(openGL)]];
    NSArray<UIButton *> *settings = @[[self button:[self renderTitle] action:@selector(renderScale:)],
                                      [self button:[self scaleTitle] action:@selector(upscaler:)],
                                      [self button:[self fpsTitle] action:@selector(frameCap:)],
                                      [self button:@"Bench" action:@selector(bench)]];
    _buttons = [[tests arrayByAddingObjectsFromArray:steam] arrayByAddingObjectsFromArray:settings];
    UIStackView *actions = [[UIStackView alloc] init];
    actions.axis = UILayoutConstraintAxisVertical;
    actions.spacing = 8;
    for (NSArray<UIButton *> *row in @[tests, steam, settings]) {
        UIStackView *line = [[UIStackView alloc] initWithArrangedSubviews:row];
        line.axis = UILayoutConstraintAxisHorizontal;
        line.distribution = UIStackViewDistributionFillEqually;
        line.spacing = 8;
        [actions addArrangedSubview:line];
    }

    _screen = [Screen new];
    md_native_set_presenter(present_frame, (__bridge void *)_screen);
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
    _actions = actions;
    // In landscape with a session running, the Linux screen takes the whole display; this button shows the keyboard.
    UIButtonConfiguration *keys = [UIButtonConfiguration grayButtonConfiguration];
    keys.image = [UIImage systemImageNamed:@"keyboard"];
    _keyboardButton = [UIButton buttonWithConfiguration:keys primaryAction:nil];
    [_keyboardButton addTarget:self action:@selector(toggleKeyboard) forControlEvents:UIControlEventTouchUpInside];
    _keyboardButton.alpha = 0.6;
    _keyboardButton.hidden = YES;
    _keyboardButton.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_keyboardButton];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    // The whole display, past the safe area: the X screen has the display's shape and size (2622x1206 on an iPhone
    // 16 Pro), and inside the safe area it was shown 2250 wide, smaller than it was drawn.
    UIView *all = self.view;
    _fullLayout = @[
        [_screen.topAnchor constraintEqualToAnchor:all.topAnchor],
        [_screen.leadingAnchor constraintEqualToAnchor:all.leadingAnchor],
        [_screen.trailingAnchor constraintEqualToAnchor:all.trailingAnchor],
        [_screen.bottomAnchor constraintEqualToAnchor:all.bottomAnchor],
    ];
    [NSLayoutConstraint activateConstraints:@[
        [_keyboardButton.topAnchor constraintEqualToAnchor:g.topAnchor constant:4],
        [_keyboardButton.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-4],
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
}

- (void)viewWillLayoutSubviews {
    [super viewWillLayoutSubviews];
    BOOL full = _sessionStarted && _screen.rfb && self.view.bounds.size.width > self.view.bounds.size.height;
    if (full == _fullScreen) return;
    _fullScreen = full;
    [NSLayoutConstraint deactivateConstraints:full ? _normalLayout : _fullLayout];
    [NSLayoutConstraint activateConstraints:full ? _fullLayout : _normalLayout];
    _actions.hidden = _log.hidden = full;
    _keyboardButton.hidden = !full;
    self.view.backgroundColor = full ? UIColor.blackColor : UIColor.systemBackgroundColor;
    [self.navigationController setNavigationBarHidden:full animated:NO];
    [self setNeedsStatusBarAppearanceUpdate];
    [self setNeedsUpdateOfHomeIndicatorAutoHidden];
}

- (BOOL)prefersStatusBarHidden { return _fullScreen; }
- (BOOL)prefersHomeIndicatorAutoHidden { return _fullScreen; }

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
    [_bench abandon:@"the session was stopped"];
    _bench = nil;
    [_screen showUnpaced:NO];
    [_stall invalidate];
    self.navigationItem.leftBarButtonItems = nil;
    self.navigationItem.rightBarButtonItem = nil;
    [_screen resignFirstResponder];
    [self append:@"Stopping the session..."];
    __weak Home *weak = self;
    [_engine stopWithDone:^{
        Home *view = weak;
        if (!view) return;
        view->_sessionStarted = NO;
        [view.view setNeedsLayout];
        [view->_screen clear];
        [view enableButtons];
    }];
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
    void (^attach)(int) = ^(int fd) { [weak attachScreen:fd]; };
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

// Minecraft played by itself on the bench world (Bench.h), the same on every device: Pinguin's own world, 1280x720,
// frames as fast as the device draws them, whatever the Render, Scale and FPS settings. The summary goes to the log and
// to Bench.log, under the earlier ones, so builds and devices compare.
- (void)bench {
    if (_sessionStarted) { [self append:@"A session is already running: tap Stop first."]; return; }
    __weak Home *weak = self;
    __block Bench *bench = nil;
    // The frames the bench saves while it gets into the world (Bench-*.png): the last run's only.
    NSURL *support = _engine.supportDirectory;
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
        Home *view = weak;
        if (!view) return;
        [view benchEnded:summary];
        if (view->_bench == bench) {
            view->_bench = nil;
            [view stop];
        }
        bench = nil;
    }];
    _bench = bench;
    [self append:@"Bench: Minecraft starts on Pinguin's bench world at 1280x720, goes into it by itself, and plays "
                 @"three parts measured 30 s each. Leave the device alone until it stops."];
    [_screen showUnpaced:YES];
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

// The render scale of the next session's X screen (PinguinEngine's screen_geometry): 100, 75 and 50% in turn. Fewer
// pixels tell whether a game waits on them (fill rate) or on its draw calls.
- (NSString *)renderTitle {
    NSInteger percent = [NSUserDefaults.standardUserDefaults integerForKey:@"renderScale"] ?: 100;
    return [NSString stringWithFormat:@"Render %ld%%", (long)percent];
}

- (void)renderScale:(UIButton *)sender {
    NSInteger percent = [NSUserDefaults.standardUserDefaults integerForKey:@"renderScale"] ?: 100;
    percent = percent > 75 ? 75 : percent > 50 ? 50 : 100;
    [NSUserDefaults.standardUserDefaults setInteger:percent forKey:@"renderScale"];
    UIButtonConfiguration *config = sender.configuration;
    config.title = [self renderTitle];
    sender.configuration = config;
    [self append:[NSString stringWithFormat:@"Render scale %ld%%: the next session renders that share of the screen's "
                                            @"width and height, scaled up to fill it.", (long)percent]];
}

// How a frame rendered smaller than the screen (Render under 100%) is enlarged: MetalFX's spatial scaler, which
// sharpens edges, or the display's own smooth stretching. Takes effect at once.
- (NSString *)scaleTitle {
    return [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"] == 1 ? @"Scale: linear" : @"Scale: MetalFX";
}

- (void)upscaler:(UIButton *)sender {
    NSInteger upscaler = [NSUserDefaults.standardUserDefaults integerForKey:@"upscaler"] == 1 ? 0 : 1;
    [NSUserDefaults.standardUserDefaults setInteger:upscaler forKey:@"upscaler"];
    [_screen useUpscaler:(int)upscaler];
    UIButtonConfiguration *config = sender.configuration;
    config.title = [self scaleTitle];
    sender.configuration = config;
    [self append:upscaler ? @"Frames rendered smaller than the screen are stretched by the display."
                          : @"Frames rendered smaller than the screen are enlarged by MetalFX."];
}

// The most frames a second the next session shows (PinguinEngine's frame_rate): the screen's highest, 60 or 30 in
// turn. A game that could draw more waits, and the GPU does less work and heats less.
- (NSString *)fpsTitle {
    NSInteger cap = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    return cap ? [NSString stringWithFormat:@"FPS max %ld", (long)cap] : @"FPS max";
}

- (void)frameCap:(UIButton *)sender {
    NSInteger cap = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    cap = !cap ? 60 : cap > 30 ? 30 : 0;
    [NSUserDefaults.standardUserDefaults setInteger:cap forKey:@"maxFps"];
    UIButtonConfiguration *config = sender.configuration;
    config.title = [self fpsTitle];
    sender.configuration = config;
    [self append:cap ? [NSString stringWithFormat:@"At most %ld frames a second from the next session.", (long)cap]
                     : @"Frames as fast as the screen refreshes from the next session."];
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

- (void)attachScreen:(int)fd {
    MDRFB *rfb = md_rfb_new(fd);
    if (!rfb) { close(fd); [self append:@"MD NATIVE FAIL display: out of memory"]; return; }
    _screen.rfb = rfb;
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
// iOS refuses graphics work from an app that is not in front, and a game whose Vulkan device is lost that way does not
// come back: its work waits instead, from the moment something covers Pinguin until it is in front again.
- (void)sceneWillResignActive:(UIScene *)scene {
    fprintf(stderr, "Pinguin: not in front, graphics work waits\n");
    md_native_set_gpu_paused(1);
}
- (void)sceneDidBecomeActive:(UIScene *)scene {
    fprintf(stderr, "Pinguin: in front, graphics work goes on\n");
    md_native_set_gpu_paused(0);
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

// What the app itself and the libraries in it (MoltenVK says why it refused something) write to standard error, kept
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
