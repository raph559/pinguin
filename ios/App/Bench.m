#import "Bench.h"
#include "mdnative.h"
#include <math.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

// Match the spawn and waypoints in tools/bench-world. The player starts at the north end of the quay, facing south.
// The lookout measures a 360-degree sweep from a fixed platform. The flyover streams chunks of the built district.
typedef struct { double settle, lead, measure; } BenchTiming;
static const BenchTiming quick_run = {6, 3, 12}, long_run = {20, 5, 30}, repeated_walk = {6, 3, 20};
static const double GIVE_UP = 600;
static const double MOUSE_DEGREES = 0.15;  // sensitivity 0.5, set in prepareBench
static const int TURN_PIXELS = 2400;
static const double LOOKOUT_X = 0.5, LOOKOUT_Y = 123, LOOKOUT_Z = 80.5;
static const double FLIGHT_X = 0.5, FLIGHT_Y = 100, FLIGHT_Z = 177.5, FLIGHT_END_Z = 624;
static const double QUAY_X = 0.5, QUAY_Y = 65.0, QUAY_Z = -112.5;
enum { WAIT_MENU, CLICKING, WAIT_JOIN, PLAYING, DONE };
enum { QUAY, LOOKOUT, FLYOVER, FIRST_WALK, SECOND_WALK, WORLD_STILL_1, PARTS = WORLD_STILL_1 + 12 };
enum { NO_TELEPORT, TO_LOOKOUT, TO_FLYOVER, CHECK_FLYOVER, TO_QUAY, CHECK_QUAY, TO_WORLD_START, CHECK_STILL, CHECK_WALK };
static NSString *const part_names[PARTS] = {@"quay walk", @"lookout panorama", @"district flyover", @"quay first walk",
                                            @"quay second walk", @"world first still", @"world first walk",
                                            @"world second still", @"world second walk", @"world third still", @"world third walk",
                                            @"world fourth still", @"world fourth walk", @"world fifth still", @"world fifth walk",
                                            @"world sixth still", @"world sixth walk"};

typedef struct {
    double fps[16];
    unsigned windows, slow;
    double longest, gpu_ms, gpu_busy, present_gpu_ms;
    unsigned gpu_lines;
    double cpu, compiling, syscalls;
    unsigned cpu_lines, compile_lines, syscall_lines;
    double footprint_mib;
    unsigned footprint_samples;
    double process_cores, displayed_fps;
    BOOL measured;
} Part;

@implementation Bench {
    dispatch_queue_t _queue;
    void (^_click)(unsigned, unsigned, unsigned);
    void (^_snapshot)(NSString *);
    void (^_finish)(NSString *, BOOL);
    BOOL _serverStarted;       // Minecraft started its integrated server: a world is loading
    int _state;
    unsigned _tries;
    CFAbsoluteTime _java, _menu, _join;
    long _width, _height;      // Minecraft's window (LWJGL's "Initial mode")
    unsigned _loadSlow;        // waits over 100 ms for a frame while the world loaded
    double _loadLongest;
    int _part;                 // the part being measured, or -1
    CFAbsoluteTime _partFrom;  // when its measure started
    BenchTiming _timing;
    Part _parts[PARTS];
    NSString *_size, *_heatFirst, *_heatLast, *_vulkan;
    NSString *_expectedPresenter, *_expectedInputSize, *_expectedOutputSize, *_presentedSize;
    BOOL _expectFullDisplay;
    dispatch_source_t _turn;
    int _turnSent;
    int _teleport;
    double _flyoverDistance;
    BOOL _repeatQuay;
    NSUInteger _quayPass;
    double _firstWalkDistance;
    BOOL _repeatWorld;
    NSUInteger _worldCycles;
    uint64_t _worldFromNs;
    unsigned _worldSamples[8];
    double _legFrom[8], _legTo[8], _referenceLegEnds[8];
    double _firstEndX, _firstEndY, _firstEndZ;
}

- (instancetype)initWithClick:(void (^)(unsigned, unsigned, unsigned))click
                     snapshot:(void (^)(NSString *))snapshot
                       finish:(void (^)(NSString *, BOOL))finish {
    if ((self = [super init])) {
        _queue = dispatch_queue_create("pinguin.bench", DISPATCH_QUEUE_SERIAL);
        _click = [click copy];
        _snapshot = [snapshot copy];
        _finish = [finish copy];
        _part = -1;
        _timing = quick_run;
        __weak Bench *weak = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(GIVE_UP * NSEC_PER_SEC)), _queue, ^{
            [weak end:@"gave up after 10 minutes"];
        });
    }
    return self;
}

- (void)setProfile:(NSString *)profile {
    _profile = [profile copy];
    NSArray *options = [profile componentsSeparatedByString:@"+"];
    _repeatQuay = [options containsObject:@"repeat-quay"];
    _repeatWorld = [options containsObject:@"repeat-world"];
    _worldCycles = [options containsObject:@"cache-endurance"] ? 6 : 2;
    _timing = _repeatQuay ? repeated_walk : [options containsObject:@"long"] ? long_run : quick_run;
}

- (void)expectPresenter:(NSString *)presenter sourceSize:(CGSize)sourceSize targetSize:(CGSize)targetSize
            fullDisplay:(BOOL)full {
    _expectedPresenter = [presenter copy];
    _expectedInputSize = [NSString stringWithFormat:@"%.0fx%.0f", sourceSize.width, sourceSize.height];
    _expectedOutputSize = [NSString stringWithFormat:@"%.0fx%.0f", targetSize.width, targetSize.height];
    _expectFullDisplay = full;
}

// The captures of pattern in line, or nil. On the bench's queue only.
static NSArray<NSString *> *captures(NSString *pattern, NSString *line) {
    static NSMutableDictionary<NSString *, NSRegularExpression *> *compiled;
    if (!compiled) compiled = [NSMutableDictionary dictionary];
    NSRegularExpression *re = compiled[pattern];
    if (!re) compiled[pattern] = re = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:nil];
    NSTextCheckingResult *m = [re firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
    if (!m) return nil;
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (NSUInteger i = 1; i < m.numberOfRanges; i++)
        [out addObject:[m rangeAtIndex:i].location == NSNotFound ? @"" : [line substringWithRange:[m rangeAtIndex:i]]];
    return out;
}

- (void)saw:(NSString *)line {
    dispatch_async(_queue, ^{ [self handle:line]; });
}

- (void)abandon:(NSString *)why {
    dispatch_async(_queue, ^{ [self end:why]; });
}

// ---- what the session says ----

- (void)handle:(NSString *)line {
    if (_state == DONE) return;
    if ([line containsString:@"FAIL bench:"]) { [self end:line]; return; }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    NSArray<NSString *> *c;
    if (_repeatWorld && _part >= WORLD_STILL_1 && [line containsString:@"world-pose "]) {
        [self sampleWorldPose:line];
        return;
    }
    if (!_java && [line containsString:@"java-pie"] && [line containsString:@"running "]) _java = now;
    if ((c = captures(@"Initial mode: (\\d+) x (\\d+)", line))) {
        _width = c[0].integerValue;
        _height = c[1].integerValue;
        NSString *size = [c componentsJoinedByString:@"x"];
        if (_expectedPresenter && ![size isEqualToString:_expectedInputSize]) {
            [self end:[NSString stringWithFormat:@"Minecraft opened %@, expected %@", size, _expectedInputSize]];
            return;
        }
    }
    if (_state == WAIT_MENU && [line containsString:@"textures/items-atlas"]) {
        _menu = now;
        _state = CLICKING;
        [self clickIntoWorldIn:6];
    }
    if ([line containsString:@"Starting integrated minecraft server"]) _serverStarted = YES;
    if (_state < PLAYING && [line containsString:@"joined the game"]) {
        _join = now;
        _state = PLAYING;
        [self play];
    }
    // A 5 s line counts for a part once 5 s of its measure are past, a 10 s line once 10 s are: each then covers only
    // that part.
    double into = _part >= 0 ? now - _partFrom : -1;
    Part *p = _part >= 0 ? &_parts[_part] : NULL;
    if ((c = captures(@"vulkan: presented \\d+ frames, ([0-9.]+) per second, .*longest wait (\\d+) ms, (\\d+) over 100", line))) {
        if (p && into >= 5) {
            if (p->windows < 16) p->fps[p->windows++] = c[0].doubleValue;
            p->slow += (unsigned)c[2].integerValue;
            p->longest = MAX(p->longest, c[1].doubleValue);
        } else if (_state == PLAYING && !p && !_parts[_repeatWorld ? WORLD_STILL_1 : _repeatQuay ? FIRST_WALK : QUAY].measured) {
            _loadSlow += (unsigned)c[2].integerValue;
            _loadLongest = MAX(_loadLongest, c[1].doubleValue);
        }
    }
    if (_teleport && (c = captures(@"\\[CHAT\\] Teleported .+ to ([-+0-9.Ee]+),\\s*([-+0-9.Ee]+),\\s*([-+0-9.Ee]+)\\s*$", line))) {
        [self arrivedAtX:c[0].doubleValue y:c[1].doubleValue z:c[2].doubleValue];
    }
    if (!p) return;
    if ((c = captures(@"screen: .*heat (\\w+).* at (\\d+x\\d+), the GPU busy ([0-9.]+) ms a frame \\((\\d+)%", line))) {
        if (!_heatFirst) _heatFirst = c[0];
        _heatLast = c[0];
        _size = c[1];
        if (into >= 5) {
            if (_expectedPresenter) {
                NSArray<NSString *> *present = captures(@"the app's copy ([0-9.]+) ms.*; bench output (\\d+x\\d+) by "
                                                       @"(\\w+), (\\d+)/(\\d+) frames", line);
                if (![c[1] isEqualToString:_expectedInputSize] || ![present[1] isEqualToString:_expectedOutputSize] ||
                    ![present[2] isEqualToString:_expectedPresenter] || !present[3].integerValue ||
                    present[3].integerValue != present[4].integerValue) {
                    [self end:[NSString stringWithFormat:@"could not verify %@ to %@ by %@ during %@ (%@)",
                               _expectedInputSize, _expectedOutputSize, _expectedPresenter, part_names[_part], line]];
                    return;
                }
                if (_expectFullDisplay) {
                    NSArray<NSString *> *view = captures(@"; view (\\d+x\\d+) pixels, full display (yes|no)\\b", line);
                    if (![view[0] isEqualToString:_expectedOutputSize] || ![view[1] isEqualToString:@"yes"]) {
                        [self end:[NSString stringWithFormat:@"could not verify full display %@ during %@ (%@)",
                                   _expectedOutputSize, part_names[_part], line]];
                        return;
                    }
                }
                _presentedSize = present[1];
                p->present_gpu_ms += present[0].doubleValue;
            }
            p->gpu_ms += c[2].doubleValue;
            p->gpu_busy += c[3].doubleValue;
            p->gpu_lines++;
        }
    }
    if (into < 10) return;
    if ((c = captures(@"busy: (\\d+) syscalls/s", line))) p->syscalls += c[0].doubleValue, p->syscall_lines++;
    if ((c = captures(@"footprint (\\d+) MB", line))) p->footprint_mib += c[0].doubleValue, p->footprint_samples++;
    if ((c = captures(@"FEX compiler, 10 s: .*, (\\d+)% of a core compiling", line)))
        p->compiling += c[0].doubleValue, p->compile_lines++;
    // The game's process is the one using the most.
    if ((c = captures(@"threads pid \\d+: (\\d+)% of a core in all", line)) && c[0].doubleValue > 50)
        p->cpu += c[0].doubleValue, p->cpu_lines++;
    NSRange per = [line rangeOfString:@"vulkan per second:"];
    if (per.location != NSNotFound && _part == QUAY) _vulkan = [line substringFromIndex:per.location + per.length];
}

// ---- getting into the world ----

// The menu uses the guest window's dimensions and Minecraft's GUI scale. Captures use the final drawable, which
// can be larger. A double click retries world selection if Play Selected World hasn't started the server.
- (void)clickIntoWorldIn:(double)seconds {
    if (!_width || !_height) { [self end:@"Minecraft's window size was not logged"]; return; }
    long f = 1, scale = _repeatWorld ? _personalGuiScale : 2;
    while ((!scale || f < scale) && _width / (f + 1) >= 320 && _height / (f + 1) >= 240) f++;
    long sw = (long)ceil((double)_width / f), sh = (long)ceil((double)_height / f);
    unsigned single_x = (unsigned)(sw / 2 * f), single_y = (unsigned)((sh / 4 + 58) * f);
    // The world list runs from 32 to 64 above the bottom, 36 a world; a list shorter than that is centred (GuiSlot
    // scrolls it by half the room left, rounded towards 0). The world's middle is 4 + 18 into it.
    long room = 36 - (sh - 64 - 32 - 4), scroll = room < 0 ? room / 2 : 0;
    unsigned world_x = (unsigned)(sw / 2 * f), world_y = (unsigned)((32 + 4 + 18 - scroll) * f);
    unsigned play_x = (unsigned)((sw / 2 - 79) * f), play_y = (unsigned)((sh - 42) * f);
    unsigned n = ++_tries;
    void (^click)(unsigned, unsigned, unsigned) = _click;
    void (^snapshot)(NSString *) = _snapshot;
    void (^snap)(NSString *) = ^(NSString *step) { snapshot([NSString stringWithFormat:@"%u-%@", n, step]); };
    [self after:seconds do:^{
        snap(@"1-menu");
        click(single_x, single_y, 1);
    }];
    [self after:seconds + 2.5 do:^{ snap(@"2-after-singleplayer"); }];
    [self after:seconds + 3 do:^{ click(world_x, world_y, 1); }];
    [self after:seconds + 4 do:^{ snap(@"3-after-world"); }];
    [self after:seconds + 4.5 do:^{ click(play_x, play_y, 1); }];
    [self after:seconds + 6.5 do:^{ snap(@"4-after-play"); }];
    __weak Bench *weak = self;
    [self after:seconds + 14.5 do:^{
        Bench *bench = weak;
        if (!bench || bench->_serverStarted) return;
        click(world_x, world_y, 2);
        [bench after:2.5 do:^{ snap(@"5-after-double-click"); }];
    }];
    [self after:seconds + 60 do:^{
        Bench *bench = weak;
        if (!bench || bench->_state >= PLAYING) return;
        if (bench->_tries < 2) [bench clickIntoWorldIn:0];
        else [bench end:bench->_serverStarted ? @"the world started but the player never joined it"
                                              : @"the clicks did not start the world (see Bench-*.png)"];
    }];
}

// ---- playing ----

- (void)after:(double)seconds do:(dispatch_block_t)block {
    __weak Bench *weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), _queue, ^{
        Bench *bench = weak;
        if (bench && bench->_state != DONE) block();
    });
}

static BOOL tap(uint32_t keysym) {
    BOOL pressed = md_native_x11_key(keysym, 1) == 0;
    usleep(70000);
    return md_native_x11_key(keysym, 0) == 0 && pressed;
}

// Minecraft opens the chat with the slash already typed. The relative coordinates in the last query need Shift.
static BOOL command(NSString *text) {
    if (!tap('/')) return NO;
    usleep(400000);
    for (NSUInteger i = 0; i < text.length; i++) {
        unichar c = [text characterAtIndex:i];
        if (c == '~' && md_native_x11_key(0xffe1, 1) != 0) return NO;
        BOOL typed = tap(c);
        if (c == '~') typed = md_native_x11_key(0xffe1, 0) == 0 && typed;
        if (!typed) return NO;
        usleep(15000);
    }
    return tap(0xff0d);
}

- (void)stopSweep {
    if (_turn) {
        dispatch_source_cancel(_turn);
        _turn = nil;
    }
}

- (void)startSweep {
    _turnSent = 0;
    _turn = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_turn, DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC, NSEC_PER_MSEC);
    __weak Bench *weak = self;
    dispatch_source_set_event_handler(_turn, ^{
        Bench *bench = weak;
        if (!bench || !bench->_turn) return;
        double progress = MIN(1, (CFAbsoluteTimeGetCurrent() - bench->_partFrom) / bench->_timing.measure);
        int target = (int)lround(TURN_PIXELS * progress);
        int pixels = target - bench->_turnSent;
        if (pixels <= 0) return;
        if (md_native_x11_motion(pixels, 0) == 0) bench->_turnSent = target;
        else [bench end:@"the lookout camera stopped responding"];
    });
    dispatch_resume(_turn);
}

static void release_all(void) {
    md_native_x11_key('w', 0);
    md_native_x11_key(' ', 0);
}

- (void)movePitch:(double)degrees {
    if (md_native_x11_motion(0, (int)lround(degrees / MOUSE_DEGREES)) != 0)
        [self end:@"could not move the camera"];
}

static double process_cpu_seconds(void) {
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage)) return NAN;
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1e-6;
}

- (void)measure:(int)part then:(dispatch_block_t)next {
    _part = part;
    _partFrom = CFAbsoluteTimeGetCurrent();
    _parts[part].measured = YES;
    double started = NSProcessInfo.processInfo.systemUptime, cpu = process_cpu_seconds();
    if (_takeDisplayedFrames) _takeDisplayedFrames();
    if (_repeatWorld) {
        _worldFromNs = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        memset(_worldSamples, 0, sizeof(_worldSamples));
    }
    if ((_repeatQuay || _repeatWorld) && _quayBoundary) _quayBoundary(_quayPass, YES);
    BOOL walking = (_quayPass % 2) == 0;
    double duration = _repeatWorld ? (walking ? 40 : 20) : _timing.measure;
    [self after:duration do:^{
        double seconds = NSProcessInfo.processInfo.systemUptime - started;
        self->_parts[part].process_cores = (process_cpu_seconds() - cpu) / seconds;
        if (self->_takeDisplayedFrames) self->_parts[part].displayed_fps = self->_takeDisplayedFrames() / seconds;
        if ((self->_repeatQuay || self->_repeatWorld) && self->_quayBoundary) self->_quayBoundary(self->_quayPass, NO);
        self->_part = -1;
        next();
    }];
}

- (void)teleport:(int)stage command:(NSString *)text {
    _teleport = stage;
    if (!command(text)) {
        [self end:@"could not send a waypoint command"];
        return;
    }
    [self after:15 do:^{
        if (self->_teleport == stage)
            [self end:[NSString stringWithFormat:@"waypoint command was not confirmed: /%@", text]];
    }];
}

- (void)flyFromLookout {
    [self stopSweep];
    // Close the sweep before flying south. The final timer event may fall on the end of the measurement.
    if (md_native_x11_motion(TURN_PIXELS - _turnSent, 0) != 0) {
        [self end:@"could not finish the lookout sweep"];
        return;
    }
    if (!tap(' ')) {
        [self end:@"could not start creative flight"];
        return;
    }
    usleep(120000);
    if (!tap(' ')) {
        [self end:@"could not start creative flight"];
        return;
    }
    // A coordinate teleport in 1.7.10 preserves the current yaw and pitch. Use decimals to avoid block centering.
    [self teleport:TO_FLYOVER command:[NSString stringWithFormat:@"tp %.1f %.1f %.1f", FLIGHT_X, FLIGHT_Y, FLIGHT_Z]];
}

- (void)returnToQuayStart {
    // Both walks use the same coordinate teleport. It preserves the authored south-facing yaw and level pitch.
    [self teleport:TO_QUAY command:[NSString stringWithFormat:@"tp %.1f %.1f %.1f", QUAY_X, QUAY_Y, QUAY_Z]];
}

- (void)walkQuay {
    if (md_native_x11_key('w', 1) != 0) {
        [self end:@"could not start the quay walk"];
        return;
    }
    [self after:_timing.lead - 2 do:^{ self->_snapshot([NSString stringWithFormat:@"quay-%lu", (unsigned long)self->_quayPass]); }];
    [self after:_timing.lead do:^{
        [self measure:self->_quayPass == 1 ? FIRST_WALK : SECOND_WALK then:^{
            if (md_native_x11_key('w', 0) != 0) {
                [self end:@"could not release forward after the quay walk"];
                return;
            }
            [self teleport:CHECK_QUAY command:@"tp ~ ~ ~"];
        }];
    }];
}

- (void)returnToWorldStart {
    [self teleport:TO_WORLD_START command:[NSString stringWithFormat:@"tp %.3f %.3f %.3f",
        _personalStart[0].doubleValue, _personalStart[1].doubleValue, _personalStart[2].doubleValue]];
}

- (void)sampleWorldPose:(NSString *)line {
    NSRange marker = [line rangeOfString:@"world-pose "];
    unsigned long long mono;
    double x, y, z, yaw, pitch;
    if (sscanf([line substringFromIndex:NSMaxRange(marker)].UTF8String,
               "mono_ns=%llu x=%lf y=%lf z=%lf yaw=%lf pitch=%lf", &mono, &x, &y, &z, &yaw, &pitch) != 6 ||
        mono < _worldFromNs) return;
    BOOL walking = (_quayPass % 2) == 0;
    double elapsed = (mono - _worldFromNs) * 1e-9;
    if (elapsed >= (walking ? 40 : 20)) return;
    double dx = x - _personalStart[0].doubleValue, dz = z - _personalStart[2].doubleValue;
    double targetYaw = _personalStart[3].doubleValue, angle = targetYaw * M_PI / 180;
    if (fabs(remainder(yaw - targetYaw, 360)) > 1 || fabs(pitch) > 1) {
        [self end:[NSString stringWithFormat:@"camera changed during %@ (yaw %.2f pitch %.2f)", part_names[_part], yaw, pitch]];
        return;
    }
    if ((!walking && hypot(dx, dz) > 0.25) || fabs(y - _personalStart[1].doubleValue) > 0.5 ||
        fabs(dx * cos(angle) + dz * sin(angle)) > 0.7) {
        [self end:[NSString stringWithFormat:@"player left the route during %@ (%.2f %.2f %.2f)", part_names[_part], x,y,z]];
        return;
    }
    NSUInteger leg = walking ? (NSUInteger)(elapsed / _personalLegSeconds) : 0;
    double forward = -dx * sin(angle) + dz * cos(angle);
    if (!_worldSamples[leg]++) _legFrom[leg] = forward;
    _legTo[leg] = forward;
}

- (void)setWorldLeg:(NSUInteger)leg {
    BOOL forward = (leg % 2) == 0;
    if (md_native_x11_key(forward ? 's' : 'w', 0) || md_native_x11_key(forward ? 'w' : 's', 1)) {
        [self end:@"could not send the walk direction"];
        return;
    }
    if (_record) _record([NSString stringWithFormat:@"world-leg window=%lu leg=%lu key=%c monotonic_s=%.6f",
        (unsigned long)_quayPass, (unsigned long)leg + 1, forward ? 'w' : 's', clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e9]);
}

- (void)walkWorld {
    _quayPass++;
    [self setWorldLeg:0];
    if (_state == DONE) return;
    NSUInteger count = 40 / _personalLegSeconds;
    [self measure:WORLD_STILL_1 + (int)_quayPass - 1 then:^{
        if (md_native_x11_key('w', 0) || md_native_x11_key('s', 0)) { [self end:@"could not stop walking"]; return; }
        for (NSUInteger leg = 0; leg < count; leg++) {
            double progress = (leg % 2 ? -1 : 1) * (self->_legTo[leg] - self->_legFrom[leg]);
            if (self->_worldSamples[leg] < self->_personalLegSeconds ||
                progress < 4.317 * self->_personalLegSeconds * 0.70) {
                [self end:[NSString stringWithFormat:@"walk leg %lu covered %.1f blocks in %lu position samples",
                    (unsigned long)leg + 1, progress, (unsigned long)self->_worldSamples[leg]]]; return;
            }
            if (self->_quayPass == 2) self->_referenceLegEnds[leg] = self->_legTo[leg];
            else if (fabs(self->_referenceLegEnds[leg] - self->_legTo[leg]) > 2.5) {
                [self end:[NSString stringWithFormat:@"walks diverged at leg %lu", (unsigned long)leg + 1]]; return;
            }
        }
        [self teleport:CHECK_WALK command:@"tp ~ ~ ~"];
    }];
    for (NSUInteger leg = 1; leg < count; leg++)
        [self after:leg * _personalLegSeconds do:^{ [self setWorldLeg:leg]; }];
}

- (void)worldPosition:(int)stage x:(double)x y:(double)y z:(double)z {
    double distance = hypot(x - _personalStart[0].doubleValue, z - _personalStart[2].doubleValue);
    NSString *point = stage == TO_WORLD_START ? @"start" : stage == CHECK_STILL ? @"still-end" : @"end";
    if (_record) _record([NSString stringWithFormat:@"world-position pass=%lu point=%@ x=%.3f y=%.3f z=%.3f distance=%.3f",
        (unsigned long)((_quayPass + 1) / 2), point, x, y, z, distance]);
    if (stage != CHECK_WALK && (distance > 0.05 || fabs(y - _personalStart[1].doubleValue) > 0.1)) {
        [self end:@"incorrect stationary position in the cloned world"]; return;
    }
    if (stage == TO_WORLD_START) {
        _snapshot([NSString stringWithFormat:@"world-%lu", (unsigned long)((_quayPass + 1) / 2)]);
        [self after:3 do:^{
            [self measure:WORLD_STILL_1 + (int)self->_quayPass - 1 then:^{
                if (self->_worldSamples[0] < 20) { [self end:@"stationary player poses missing"]; return; }
                [self teleport:CHECK_STILL command:@"tp ~ ~ ~"];
            }];
        }];
    } else if (stage == CHECK_STILL) {
        [self walkWorld];
    } else {
        if (_quayPass == 2) {
            _firstEndX = x; _firstEndY = y; _firstEndZ = z;
        } else {
            double delta = hypot(hypot(_firstEndX - x, _firstEndZ - z), _firstEndY - y);
            if (delta > 2.5) {
                [self end:[NSString stringWithFormat:@"walk %lu ended %.2f blocks from the first endpoint",
                           (unsigned long)(_quayPass / 2), delta]];
                return;
            }
        }
        if (_quayPass == 2 * _worldCycles) [self end:nil];
        else {
            _quayPass++;
            [self returnToWorldStart];
        }
    }
}

- (void)arrivedAtX:(double)x y:(double)y z:(double)z {
    if (_repeatWorld) {
        int stage = _teleport;
        _teleport = NO_TELEPORT;
        [self worldPosition:stage x:x y:y z:z];
        return;
    }
    if (_teleport == TO_QUAY || _teleport == CHECK_QUAY) {
        BOOL starting = _teleport == TO_QUAY;
        _teleport = NO_TELEPORT;
        double distance = z - QUAY_Z;
        if (_record) _record([NSString stringWithFormat:@"quay-position pass=%lu point=%@ x=%.3f y=%.3f z=%.3f distance=%.3f",
                              (unsigned long)_quayPass, starting ? @"start" : @"end", x, y, z, distance]);
        if (fabs(x - QUAY_X) > 0.5 || fabs(y - QUAY_Y) > 0.1) {
            [self end:@"the player left the centre of the quay"];
            return;
        }
        if (starting) {
            if (fabs(x - QUAY_X) > 0.01 || fabs(distance) > 0.01) { [self end:@"incorrect quay starting position"]; return; }
            [self walkQuay];
            return;
        }
        double expected = 4.317 * (_timing.lead + _timing.measure);  // normal walking speed in blocks per second
        if (fabs(distance - expected) > expected * 0.15) { [self end:@"quay walk ended outside the expected route"]; return; }
        if (_quayPass == 1) {
            _firstWalkDistance = distance;
            _quayPass = 2;
            [self returnToQuayStart];
        } else {
            [self end:fabs(distance - _firstWalkDistance) <= 5 ? nil : @"the two quay walks ended more than five blocks apart"];
        }
        return;
    }
    if (_teleport == CHECK_FLYOVER) {
        _teleport = NO_TELEPORT;
        // The 35 s reference flight covers 381–382 blocks. Allow for acceleration and delayed simulation ticks.
        double distance = z - FLIGHT_Z, expected = (381.0 / 35.0) * (_timing.lead + _timing.measure);
        BOOL followedRoute = fabs(x - FLIGHT_X) < 6 && fabs(y - FLIGHT_Y) < 1 && z <= FLIGHT_END_Z &&
                             fabs(distance - expected) <= expected * 0.15;
        if (followedRoute) _flyoverDistance = distance;
        [self end:followedRoute ? nil : [NSString stringWithFormat:@"flyover ended off route at %.1f %.1f %.1f", x, y, z]];
        return;
    }
    BOOL lookout = _teleport == TO_LOOKOUT;
    double expectedX = lookout ? LOOKOUT_X : FLIGHT_X;
    double expectedY = lookout ? LOOKOUT_Y : FLIGHT_Y;
    double expectedZ = lookout ? LOOKOUT_Z : FLIGHT_Z;
    if (fabs(x - expectedX) > 0.01 || fabs(y - expectedY) > 0.01 || fabs(z - expectedZ) > 0.01) return;
    _teleport = NO_TELEPORT;
    [self movePitch:lookout ? 31 : -13];
    if (_state == DONE) return;
    if (lookout) {
        [self after:_timing.lead - 2 do:^{ self->_snapshot(@"lookout"); }];
        [self after:_timing.lead do:^{
            [self measure:LOOKOUT then:^{ [self flyFromLookout]; }];
            [self startSweep];
        }];
        return;
    }
    if (md_native_x11_key('w', 1) != 0) {
        [self end:@"could not start moving during the flyover"];
        return;
    }
    [self after:_timing.lead - 2 do:^{ self->_snapshot(@"flyover"); }];
    [self after:_timing.lead do:^{
        [self measure:FLYOVER then:^{
            release_all();
            // Ask the game to report the final position, outside the measurement.
            [self teleport:CHECK_FLYOVER command:@"tp ~ ~ ~"];
        }];
    }];
}

- (void)play {
    [self after:_timing.settle do:^{
        if (self->_repeatWorld) {
            if (self->_personalStart.count != 4 ||
                (self->_personalLegSeconds != 5 && self->_personalLegSeconds != 10 && self->_personalLegSeconds != 40)) {
                [self end:@"missing starting position or leg duration for the cloned world"]; return;
            }
            release_all();
            md_native_x11_key('s', 0);
            self->_quayPass = 1;
            [self returnToWorldStart];
            return;
        }
        if (self->_repeatQuay) {
            release_all();
            self->_quayPass = 1;
            [self returnToQuayStart];
            return;
        }
        if (md_native_x11_key('w', 1) != 0) {
            [self end:@"could not start walking along the quay"];
            return;
        }
        [self after:self->_timing.lead - 2 do:^{ self->_snapshot(@"quay"); }];
        [self after:self->_timing.lead do:^{
            [self measure:QUAY then:^{
                release_all();
                [self teleport:TO_LOOKOUT command:[NSString stringWithFormat:@"tp %.1f %.1f %.1f", LOOKOUT_X, LOOKOUT_Y, LOOKOUT_Z]];
            }];
        }];
    }];
}

// ---- the summary ----

static NSString *describe(const Part *p, BOOL measuredPresentation) {
    if (!p->windows) return @"no frames measured";
    double sorted[16];
    memcpy(sorted, p->fps, sizeof(double) * p->windows);
    for (unsigned i = 1; i < p->windows; i++)
        for (unsigned j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) {
            double v = sorted[j];
            sorted[j] = sorted[j - 1];
            sorted[j - 1] = v;
        }
    NSMutableString *s = [NSMutableString stringWithFormat:@"%.1f fps (%.1f to %.1f), %u waits over 100 ms (longest "
                                                           @"%.0f ms)", sorted[p->windows / 2], sorted[0],
                                                           sorted[p->windows - 1], p->slow, p->longest];
    if (p->gpu_lines) [s appendFormat:@", GPU %.1f ms a frame (busy %.0f%%)", p->gpu_ms / p->gpu_lines, p->gpu_busy / p->gpu_lines];
    if (measuredPresentation && p->gpu_lines) [s appendFormat:@", presentation GPU %.2f ms", p->present_gpu_ms / p->gpu_lines];
    if (p->cpu_lines) [s appendFormat:@", CPU %.2f cores", p->cpu / p->cpu_lines / 100];
    if (p->process_cores > 0) [s appendFormat:@", process CPU %.3f cores", p->process_cores];
    if (p->footprint_samples) [s appendFormat:@", process RAM %.0f MiB", p->footprint_mib / p->footprint_samples];
    if (p->displayed_fps > 0) [s appendFormat:@", displayed %.2f fps", p->displayed_fps];
    if (p->compile_lines) [s appendFormat:@", FEX compiling %.0f%%", p->compiling / p->compile_lines];
    if (p->syscall_lines) [s appendFormat:@", %.0f syscalls/s", p->syscalls / p->syscall_lines];
    return s;
}

- (void)end:(NSString *)failure {
    if (_state == DONE) return;
    if (!failure) {
        int first = _repeatWorld ? WORLD_STILL_1 : _repeatQuay ? FIRST_WALK : QUAY;
        int limit = _repeatWorld ? WORLD_STILL_1 + 2 * (int)_worldCycles : _repeatQuay ? WORLD_STILL_1 : FIRST_WALK;
        for (int i = first; i < limit; i++) {
            if (_expectedPresenter && !_parts[i].gpu_lines) {
                failure = [NSString stringWithFormat:@"no verified %@ presentation during %@", _expectedPresenter, part_names[i]];
                break;
            }
            if (_parts[i].windows) continue;
            failure = [NSString stringWithFormat:@"no frame sample for %@", part_names[i]];
            break;
        }
    }
    _state = DONE;
    if ((_repeatQuay || _repeatWorld) && _part >= FIRST_WALK && _quayBoundary) _quayBoundary(_quayPass, NO);
    [self stopSweep];
    release_all();
    if (_repeatWorld) md_native_x11_key('s', 0);
    NSBundle *app = NSBundle.mainBundle;
    // Include the device, build, observed guest size and requested frame cap with every result.
    char machine[64] = "?";
    size_t length = sizeof(machine);
    sysctlbyname("hw.machine", machine, &length, NULL, 0);
    NSMutableString *s = [NSMutableString stringWithFormat:@"%s, %@ (%@), %@ at %@ %@ [%@]: ", machine,
                                                          [app objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                                          [app objectForInfoDictionaryKey:@"CFBundleVersion"],
                                                          _repeatWorld ? @"cloned player world" : @"Pinguin Port v1",
                                                          _size ?: @"?", _frameRate ? [NSString stringWithFormat:@"%ld Hz", (long)_frameRate] : @"unpaced",
                                                          _profile ?: @"default"];
    if (_java && _menu) [s appendFormat:@"menu %.1f s after Java started", _menu - _java];
    if (_menu && _join) [s appendFormat:@", world %.1f s after the menu", _join - _menu];
    if (_join) [s appendFormat:@" (%u waits over 100 ms while it loaded, longest %.0f ms)", _loadSlow, _loadLongest];
    for (int i = 0; i < PARTS; i++)
        if (_parts[i].measured) [s appendFormat:@"; %@: %@", part_names[i], describe(&_parts[i], _expectedPresenter != nil)];
    if (_expectedPresenter && !failure)
        [s appendFormat:@"; %@ rendered, %@ presented by %@%@", _size, _presentedSize, _expectedPresenter,
                        _expectFullDisplay ? @" (full display)" : @""];
    if (_flyoverDistance) [s appendFormat:@"; flew %.0f blocks along the district", _flyoverDistance];
    if (_repeatWorld) [s appendFormat:@"; %@ passes of 20 s still and 40 s walking", _worldCycles == 6 ? @"six" : @"two"];
    else [s appendFormat:@"; %.0f s per scene", _timing.measure];
    if (_heatFirst) [s appendFormat:@"; heat %@ -> %@", _heatFirst, _heatLast];
    if (_vulkan) [s appendFormat:@"; Vulkan a second on the quay:%@", _vulkan];
    if (failure) [s appendFormat:@"; NOT FINISHED: %@", failure];
    void (^finish)(NSString *, BOOL) = _finish;
    NSString *summary = [s copy];
    dispatch_async(dispatch_get_main_queue(), ^{ finish(summary, !failure); });
}
@end
