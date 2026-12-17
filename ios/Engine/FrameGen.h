// Frames made between a game's frames, from the two frames alone (no help from the game): how each part of the
// picture moved is estimated, and the frame halfway is drawn from both, each moved half way. A game drawing at half
// the screen's rate is then shown at its full rate.
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_OPTIONS(unsigned, FrameGenStage) {
    FrameGenCoarse = 1 << 0,   // every motion up to 64 pixels each way, for 16x16 cells, at a sixteenth of the size
                               // (and with wide, up to 128 for 32x32 cells at a thirty-second first)
    FrameGenFine = 1 << 1,     // cells at an eighth then a quarter of the size, from the coarser answer
    FrameGenRefine = 1 << 2,   // the quarter size's cells at half the size, to a fraction of a pixel (not in 199)
    FrameGenSelect = 1 << 3,   // for each 2x2 pixels, the cells' motion blended, the best nearby one at edges, or none
    FrameGenCompose = 1 << 4,  // the frame halfway
    FrameGenAll = 31,
};

// The presets (quality, balanced, performance) and two earlier settings kept to compare with. The presets find motion
// to a fraction of a pixel, and keep pixels still only where they have not changed.
typedef NS_ENUM(unsigned, FrameGenSetting) {
    FrameGenSettingQuality = 0,      // motion for each 8x8 pixels; a motion that would wipe out detail both frames show
                                     // pays for it, and a bad match in select is checked against no motion and cells
                                     // further out (build 203's sharp setting)
    FrameGenSetting199 = 1,          // build 199's: motion in 4 pixel steps, each pixel kept still when that matches better
    FrameGenSetting201 = 2,          // build 201's sharp setting: quality's, without those two checks
    FrameGenSettingBalanced = 3,     // motion for each 16x16 pixels below the eighth size, with quality's select check
                                     // but not its detail rule (build 205; in 204 it had both, and cost nearly as
                                     // much as quality: the larger cells make only refine cheaper)
    FrameGenSettingPerformance = 4,  // balanced's cells, without either check
};

typedef struct {
    double cost;    // how badly the two frames matched along the motion found: mean luma difference, 0 to 1
    double motion;  // mean distance moved between the two frames, in pixels
    BOOL cut;       // they did not match anywhere (a menu, a new scene): the in-between frame is the later one
    BOOL held;      // with hold, not a cut but matched too poorly: the in-between frame is the later one too
    double far;     // the share of the coarse cells that moved 128 pixels or more each way between the two frames
                    // (where build 219's search stopped)
    double peak;    // the largest motion found, in pixels
    double lit;     // how much the lighting pass applied (0 to 1): the light changed between the two frames
    double camera;  // with the game's depth: how sure the camera's motion fitted from it is (0 to 1; used from 0.5)
    double cameraShare;  // and the share of the picture that took it
} FrameGenTotals;

// The size of the buffer the totals are added up in (lastTotals).
enum { FrameGenTotalsBytes = 48 };

@interface FrameGenerator : NSObject
// Compiles the generator's shaders; nil with the reason when they do not build on this device.
+ (nullable instancetype)generatorWithDevice:(id<MTLDevice>)device error:(NSString *_Nullable *_Nullable)error;
@property(nonatomic) FrameGenSetting setting;
// The wide search (YES by default, build 220): motion up to 128 pixels each way at a thirty-second of the size, so a
// fast turn of a game at 30 frames a second is still followed. Takes effect at the next frame made.
@property(nonatomic) BOOL wide;
// Hold (YES by default, build 220): a frame whose mean match is worse than the search manages when it follows the
// motion is the later game frame, as a cut is: a short stop instead of a scrambled picture.
@property(nonatomic) BOOL hold;
// Why the lighting pass is off on this device (its shaders did not build; frame generation works as before it), nil
// when it is on. The pass takes lighting out of what the search compares, so a surface a flickering light (a torch,
// an explosion) makes brighter or darker between the two frames still matches itself.
@property(nonatomic, readonly, nullable) NSString *lightFallback;
// Why depth is not used on this device (its shaders did not build), nil when it can be: frames copied with their depth
// (copyFrame:...depth:) then guide which frame shows what, where one thing hides another.
@property(nonatomic, readonly, nullable) NSString *depthFallback;
// What the votes on which way up the game's depth goes have decided since last asked, as a line for the log (the
// presenter thread, after copyFrame); nil when nothing new.
- (nullable NSString *)takeDepthWayNote;
// Whether the votes since last asked found the game's depth all one value: no scene in it (an empty copy, or one
// cleared after the scene was drawn). It is left out of the frames made; the screen stops asking for it a while.
- (BOOL)takeDepthFlat;
// Forgets the frames and motion so far: the next frame starts over (a pause, a size change).
- (void)reset;
// Encodes a copy of the game's frame (its top-left width x height) and its luminance at four scales. NO when the
// textures could not be made.
- (BOOL)addFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer;
// Encodes only the blit copy of the game's frame; feature pyramids are built lazily at the start of encode:at:in:
// so a caller waiting for the guest texture copy does not stall on compute dispatches.
- (BOOL)copyFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer;
// The same with the frame's depth buffer (a depth texture as the game drew it, covering the frame at any size; reversed: 1
// near, 0 far; upsideDown: its first row is the frame's last), nil when there is none. Where both frames of a pair came
// with their depth, the camera's motion is fitted from it, and what stands still takes that motion where it matches as
// well as the one found.
- (BOOL)copyFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height
            depth:(nullable id<MTLTexture>)depth reversed:(BOOL)reversed upsideDown:(BOOL)upsideDown
               in:(id<MTLCommandBuffer>)buffer;
@property(nonatomic, readonly) BOOL ready;  // two frames of the same size are held
@property(nonatomic, readonly, nullable) id<MTLTexture> latest, previous, output;
// Encodes stages of the frame halfway between previous and latest into output: all of them, or each in turn in its
// own command buffer to time them one by one (in the order of FrameGenStage). Returns output.
- (nullable id<MTLTexture>)encode:(FrameGenStage)stages in:(id<MTLCommandBuffer>)buffer;
// The same for the frame at `at` of the way from previous to latest (0 to 1; 0.5 is encode:in:'s). Several frames
// between the same two: all stages for the first, then FrameGenCompose alone for each other, from the motion found
// once; output is written again each time, so the frame made before must have been used by work committed earlier.
- (nullable id<MTLTexture>)encode:(FrameGenStage)stages at:(float)at in:(id<MTLCommandBuffer>)buffer;
// Times each stage on the GPU (NO by default): copy (with the depth's), features, lighting pass, coarse, fine, refine,
// camera, choose, still and compose, each in its own compute pass with a timestamp at its start and end (Apple GPUs'
// stage boundaries) instead of one pass for all. From the next frame copied or made; any thread.
@property(nonatomic) BOOL timeStages;
// The stages' GPU times since the last call, as a line for the log: ms a pair searched (compose: every frame made from
// the pair), or why they cannot be timed; nil when nothing was timed. The thread that sets timeStages.
- (nullable NSString *)takeStageTimes;
// The buffer the last search added its totals up in: read it with totalsIn: once that command buffer has completed
// (four searches later it is used again).
@property(nonatomic, readonly) id<MTLBuffer> lastTotals;
+ (FrameGenTotals)totalsIn:(id<MTLBuffer>)buffer;
// A fixed chain of arithmetic on one SIMD group, whose GPU time follows the GPU's clock alone: encoded into its own
// command buffer, it shows how fast the GPU runs at that moment.
- (void)encodeProbe:(id<MTLCommandBuffer>)buffer;
// The probe's fastest time in the check, in microseconds (0 before the check).
@property(nonatomic, readonly) double checkProbeUs;
// Moves a picture by known amounts over four frames, with a still bar and cross on top, and compares the frame made
// between the last two with the true one, for each setting; a third test moves a patch of the picture over it another
// way and measures the band around the patch; the last two move the picture 200 pixels, past build 219's reach, without
// the wide search (reported only) and with it. Each stage is timed back to back on a warm GPU, then paced as in a game
// at 60 frames a second (the first two tests). *passed says whether every preset beat both repeating and blending the
// frames (blending around the patch) and kept the bar and cross still, and quality took at most budget ms back to back.
// Waits for the GPU.
- (NSString *)checkWithQueue:(id<MTLCommandQueue>)queue width:(unsigned)width height:(unsigned)height
                     picture:(nullable CGImageRef)picture budget:(double)budget passed:(BOOL *)passed;
@end

NS_ASSUME_NONNULL_END
