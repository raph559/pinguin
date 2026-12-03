#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>

// Minecraft played by itself, for numbers that compare from one build or setting to the next: once Minecraft's menu is
// up, it clicks Singleplayer, the bench world and Play; once the world has loaded it plays three parts (walking, a
// panorama for the GPU, flying over new land for the CPU) and measures each from the session's log lines, then hands
// back a summary. The engine starts Minecraft on a fresh copy of the bench world, commands allowed, with fixed options
// (PinguinEngine benchMinecraft). Lines go to -saw: from any thread.
@interface Bench : NSObject
// Include "long" in the profile to measure each scene for 30 seconds. The default is 12 seconds.
@property(nonatomic, copy) NSString *profile;
@property(nonatomic) NSInteger frameRate;
// Configure before the session starts. Each measured scene must use this presenter, guest size and drawable size.
- (void)expectPresenter:(NSString *)presenter sourceSize:(CGSize)sourceSize targetSize:(CGSize)targetSize
            fullDisplay:(BOOL)full;
// Returns the number of drawables actually shown since the last call during a capped run.
@property(nonatomic, copy) uint64_t (^takeDisplayedFrames)(void);
// repeat-quay walks the same stretch twice in one loaded world. Boundaries run on the bench queue.
@property(nonatomic, copy) void (^quayBoundary)(NSUInteger pass, BOOL begin);
@property(nonatomic, copy) void (^record)(NSString *line);
// repeat-world reads the starting X, feet Y, Z and yaw from its cloned save's route.
@property(nonatomic, copy) NSArray<NSNumber *> *personalStart;
@property(nonatomic) NSUInteger personalLegSeconds;
@property(nonatomic) NSInteger personalGuiScale;
// click(x, y, times) presses and releases at that place of the X screen, once or twice quickly (a double click);
// snapshot(name) saves the next frame shown as Bench-name.png; finish(summary, ok) is called once, on the main queue.
- (instancetype)initWithClick:(void (^)(unsigned x, unsigned y, unsigned times))click
                     snapshot:(void (^)(NSString *name))snapshot
                       finish:(void (^)(NSString *summary, BOOL ok))finish;
- (void)saw:(NSString *)line;
// Stops it early (the session ended): finish gets what there is.
- (void)abandon:(NSString *)why;
@end
