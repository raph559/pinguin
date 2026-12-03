// Frames made between a game's frames, from the two frames alone (no help from the game): how each part of the
// picture moved is estimated, and the frame halfway is drawn from both, each moved half way. A game drawing at half
// the screen's rate is then shown at its full rate.
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_OPTIONS(unsigned, FrameGenStage) {
    FrameGenCoarse = 1 << 0,   // every motion up to 64 pixels each way, for 16x16 cells, at a sixteenth of the size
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
} FrameGenTotals;

// The camera's turn found between two frames (turn).
typedef struct {
    BOOL found;                // a turn was looked for (the turn on, a preset)
    BOOL valid;                // it matched well enough to be offered
    double yaw, pitch, roll;   // degrees, from the earlier frame's camera to the later one's
    double focal;              // the focal length found, in frame pixels
    double fits;               // the share of the pixels both frames see that match once turned
    double taken;              // the share of the pixels made along the turn
} FrameGenTurn;

@interface FrameGenerator : NSObject
// Compiles the generator's shaders; nil with the reason when they do not build on this device.
+ (nullable instancetype)generatorWithDevice:(id<MTLDevice>)device error:(NSString *_Nullable *_Nullable)error;
@property(nonatomic) FrameGenSetting setting;
// Forgets the frames and motion so far: the next frame starts over (a pause, a size change).
- (void)reset;
// Encodes a copy of the game's frame (its top-left width x height) and its luminance at four scales. NO when the
// textures could not be made.
- (BOOL)addFrame:(id<MTLTexture>)texture width:(unsigned)width height:(unsigned)height in:(id<MTLCommandBuffer>)buffer;
@property(nonatomic, readonly) BOOL ready;  // two frames of the same size are held
@property(nonatomic, readonly, nullable) id<MTLTexture> latest, previous, output;
// Encodes stages of the frame halfway between previous and latest into output: all of them, or each in turn in its
// own command buffer to time them one by one (in the order of FrameGenStage). Returns output.
- (nullable id<MTLTexture>)encode:(FrameGenStage)stages in:(id<MTLCommandBuffer>)buffer;
// The same for the frame at `at` of the way from previous to latest (0 to 1; 0.5 is encode:in:'s). Several frames
// between the same two: all stages for the first, then FrameGenCompose alone for each other, from the motion found
// once; output is written again each time, so the frame made before must have been used by work committed earlier.
- (nullable id<MTLTexture>)encode:(FrameGenStage)stages at:(float)at in:(id<MTLCommandBuffer>)buffer;
// The buffer the last search added its totals up in: read it with totalsIn: once that command buffer has completed
// (four searches later it is used again).
@property(nonatomic, readonly) id<MTLBuffer> lastTotals;
+ (FrameGenTotals)totalsIn:(id<MTLBuffer>)buffer;
// The camera's turn (a test, off by default): with a preset, the rotation of the camera between the two frames and its
// focal length are found by lining the frames up, then offered as one more motion to every cell and pixel; the pixels
// that take it are made along the camera's turn (the sides of a wide view move far more than the middle). Taken up
// from the next search.
@property(nonatomic) BOOL turn;
@property(nonatomic, readonly) BOOL turnAvailable;           // its shaders built
@property(nonatomic, readonly, nullable) NSString *turnError;  // why they did not
// The buffer the last search's turn was written to, like lastTotals (nil when the last search had no turn).
@property(nonatomic, readonly, nullable) id<MTLBuffer> lastTurn;
+ (FrameGenTurn)turnIn:(nullable id<MTLBuffer>)buffer;
// The last search's motion as MetalFX's temporal scaler takes it: for each pixel of dest (the frames' size, RG16Float),
// the motion select found there (half the way from previous to latest, in pixels) times scale; none on a cut. Encoded
// after an encode with FrameGenSelect. NO when its shader did not build or dest is not the frames' size.
- (BOOL)encodeMotion:(id<MTLTexture>)dest scale:(float)scale in:(id<MTLCommandBuffer>)buffer;
// A fixed chain of arithmetic on one SIMD group, whose GPU time follows the GPU's clock alone: encoded into its own
// command buffer, it shows how fast the GPU runs at that moment.
- (void)encodeProbe:(id<MTLCommandBuffer>)buffer;
// The probe's fastest time in the check, in microseconds (0 before the check).
@property(nonatomic, readonly) double checkProbeUs;
// Moves a picture by known amounts over four frames, with a still bar and cross on top, and compares the frame made
// between the last two with the true one, for each setting; a third test moves a patch of the picture over it another
// way and measures the band around the patch. Each stage is timed back to back on a warm GPU, then paced as in a game
// at 60 frames a second. *passed says whether every preset beat both repeating and blending the frames (blending around
// the patch) and kept the bar and cross still, and quality took at most budget ms back to back. Waits for the GPU.
- (NSString *)checkWithQueue:(id<MTLCommandQueue>)queue width:(unsigned)width height:(unsigned)height
                     picture:(nullable CGImageRef)picture budget:(double)budget passed:(BOOL *)passed;
@end

NS_ASSUME_NONNULL_END
