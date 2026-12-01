#import "Bench.h"
#include "mdnative.h"
#include <math.h>

enum { WAIT_MENU, CLICKING, WAIT_JOIN, SETTLING, MEASURING, DONE };
// After the player joins, the world finishes loading for SETTLE seconds, then MEASURE seconds are measured while the
// player moves: forward, jumping (which climbs a block in the way), looking level and turning all the time (a turn
// every 15 s at the bench's mouse sensitivity, 0.15 degrees a pixel), so it walks in circles of about 10 m and sees
// every direction, as someone playing does.
static const double SETTLE = 20, MEASURE = 60, GIVE_UP = 480;
static const int TURN_PIXELS = 4, TURN_EVERY_MS = 25;

@implementation Bench {
    dispatch_queue_t _queue;
    void (^_click)(unsigned, unsigned);
    void (^_finish)(NSString *, BOOL);
    int _state;
    unsigned _tries;
    CFAbsoluteTime _began, _java, _menu, _join;
    long _width, _height;  // Minecraft's window (LWJGL's "Initial mode")
    NSMutableArray<NSNumber *> *_fps;   // frames a second in each 5 s window measured
    unsigned _slow, _loadSlow;          // waits over 100 ms for a frame, measuring and while the world loaded
    double _longest, _loadLongest;      // the longest of those waits, ms
    double _gpuMs, _gpuBusy;            // sums over the screen lines measured
    unsigned _gpuLines;
    NSString *_size, *_heatFirst, *_heatLast;
    double _syscalls, _compiling;
    unsigned _syscallLines, _compileLines;
    NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *_cpu;  // % of a core, by guest pid
    NSString *_vulkan;                  // the last "vulkan per second" line measured
    dispatch_source_t _walk;            // turns the player while it measures
}

// The player walks forward, jumping, looks level (down as far as it goes, then 90 degrees up) and keeps turning.
- (void)startWalking {
    md_native_x11_motion(0, 1000);
    md_native_x11_motion(0, -600);
    md_native_x11_key('w', 1);
    md_native_x11_key(' ', 1);
    _walk = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_walk, DISPATCH_TIME_NOW, TURN_EVERY_MS * NSEC_PER_MSEC, NSEC_PER_MSEC);
    dispatch_source_set_event_handler(_walk, ^{ md_native_x11_motion(TURN_PIXELS, 0); });
    dispatch_resume(_walk);
}

- (void)stopWalking {
    if (!_walk) return;
    dispatch_source_cancel(_walk);
    _walk = nil;
    md_native_x11_key('w', 0);
    md_native_x11_key(' ', 0);
}

- (instancetype)initWithClick:(void (^)(unsigned, unsigned))click finish:(void (^)(NSString *, BOOL))finish {
    if ((self = [super init])) {
        _queue = dispatch_queue_create("pinguin.bench", DISPATCH_QUEUE_SERIAL);
        _click = [click copy];
        _finish = [finish copy];
        _began = CFAbsoluteTimeGetCurrent();
        _fps = [NSMutableArray array];
        _cpu = [NSMutableDictionary dictionary];
        __weak Bench *weak = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(GIVE_UP * NSEC_PER_SEC)), _queue, ^{
            [weak end:@"gave up after 8 minutes"];
        });
    }
    return self;
}

// The captures of pattern in line, or nil.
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

- (void)handle:(NSString *)line {
    if (_state == DONE) return;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    NSArray<NSString *> *c;
    if (!_java && [line containsString:@"java-pie"] && [line containsString:@"running "]) _java = now;
    if ((c = captures(@"Initial mode: (\\d+) x (\\d+)", line))) _width = c[0].integerValue, _height = c[1].integerValue;
    if (_state == WAIT_MENU && [line containsString:@"textures/items-atlas"]) {
        _menu = now;
        _state = CLICKING;
        [self clickIntoWorldIn:6];
    }
    if (_state < SETTLING && [line containsString:@"joined the game"]) {
        _join = now;
        _state = SETTLING;
        __weak Bench *weak = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(SETTLE * NSEC_PER_SEC)), _queue, ^{
            Bench *bench = weak;
            if (!bench || bench->_state != SETTLING) return;
            bench->_state = MEASURING;
            [bench startWalking];
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((SETTLE + MEASURE) * NSEC_PER_SEC)), _queue, ^{
            [weak end:nil];
        });
    }
    if ((c = captures(@"vulkan: presented \\d+ frames, ([0-9.]+) per second, .*longest wait (\\d+) ms, (\\d+) over 100", line))) {
        if (_state == MEASURING) {
            [_fps addObject:@(c[0].doubleValue)];
            _slow += (unsigned)c[2].integerValue;
            _longest = MAX(_longest, c[1].doubleValue);
        } else if (_state == SETTLING) {
            _loadSlow += (unsigned)c[2].integerValue;
            _loadLongest = MAX(_loadLongest, c[1].doubleValue);
        }
    }
    if (_state != MEASURING) return;
    if ((c = captures(@"screen: .*heat (\\w+).* at (\\d+x\\d+), the GPU busy ([0-9.]+) ms a frame \\((\\d+)%", line))) {
        if (!_heatFirst) _heatFirst = c[0];
        _heatLast = c[0];
        _size = c[1];
        _gpuMs += c[2].doubleValue;
        _gpuBusy += c[3].doubleValue;
        _gpuLines++;
    }
    if ((c = captures(@"busy: (\\d+) syscalls/s", line))) _syscalls += c[0].doubleValue, _syscallLines++;
    if ((c = captures(@"FEX compiler, 10 s: .*, (\\d+)% of a core compiling", line))) _compiling += c[0].doubleValue, _compileLines++;
    if ((c = captures(@"threads pid (\\d+): (\\d+)% of a core in all", line))) {
        NSMutableArray<NSNumber *> *values = _cpu[c[0]] ?: (_cpu[c[0]] = [NSMutableArray array]);
        [values addObject:@(c[1].doubleValue)];
    }
    NSRange per = [line rangeOfString:@"vulkan per second:"];
    if (per.location != NSNotFound) _vulkan = [line substringFromIndex:per.location + per.length];
}

// Minecraft 1.7.10's menus at GUI scale 2 (the bench's options): Singleplayer, the first world of the list, then Play
// Selected World. Clicked again once if the player has not joined a minute later.
- (void)clickIntoWorldIn:(double)seconds {
    if (!_width || !_height) { [self end:@"Minecraft's window size was not logged"]; return; }
    long f = 1;
    while (f < 2 && _width / (f + 1) >= 320 && _height / (f + 1) >= 240) f++;
    long sw = (long)ceil((double)_width / f), sh = (long)ceil((double)_height / f);
    unsigned clicks[3][2] = {{(unsigned)(sw / 2 * f), (unsigned)((sh / 4 + 58) * f)},
                             {(unsigned)(sw / 2 * f), (unsigned)(52 * f)},
                             {(unsigned)((sw / 2 - 79) * f), (unsigned)((sh - 42) * f)}};
    double at[3] = {seconds, seconds + 3, seconds + 4.5};
    _tries++;
    for (int i = 0; i < 3; i++) {
        unsigned x = clicks[i][0], y = clicks[i][1];
        void (^click)(unsigned, unsigned) = _click;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at[i] * NSEC_PER_SEC)), _queue, ^{ click(x, y); });
    }
    __weak Bench *weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((seconds + 60) * NSEC_PER_SEC)), _queue, ^{
        Bench *bench = weak;
        if (!bench || bench->_state >= SETTLING) return;
        if (bench->_tries < 2) [bench clickIntoWorldIn:0];
        else [bench end:@"the player never joined the world"];
    });
}

- (void)end:(NSString *)failure {
    if (_state == DONE) return;
    BOOL measured = _state == MEASURING && !failure;
    _state = DONE;
    [self stopWalking];
    NSBundle *app = NSBundle.mainBundle;
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    long percent = [defaults integerForKey:@"renderScale"] ?: 100, cap = [defaults integerForKey:@"maxFps"];
    NSMutableString *s = [NSMutableString stringWithFormat:@"%@ (%@), render %ld%%, FPS max %@: ",
                                                          [app objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                                          [app objectForInfoDictionaryKey:@"CFBundleVersion"], percent,
                                                          cap ? @(cap).stringValue : @"none"];
    if (_java && _menu) [s appendFormat:@"menu %.1f s after Java started", _menu - _java];
    if (_menu && _join) [s appendFormat:@", world joined %.1f s after the menu", _join - _menu];
    if (_join) [s appendFormat:@" (%u waits over 100 ms while it loaded, longest %.0f ms)", _loadSlow, _loadLongest];
    if (!measured) {
        [s appendFormat:@"; NOT MEASURED: %@", failure ?: @"ended early"];
    } else {
        NSArray<NSNumber *> *sorted = [_fps sortedArrayUsingSelector:@selector(compare:)];
        double median = sorted.count ? sorted[sorted.count / 2].doubleValue : 0;
        [s appendFormat:@"; %.0f s walking and turning at %@: %.1f fps (median of 5 s, %.1f to %.1f), %u waits over 100 ms "
                        @"(longest %.0f ms)", MEASURE, _size ?: @"?", median, sorted.firstObject.doubleValue,
                        sorted.lastObject.doubleValue, _slow, _longest];
        if (_gpuLines)
            [s appendFormat:@"; GPU %.1f ms a frame, busy %.0f%%", _gpuMs / _gpuLines, _gpuBusy / _gpuLines];
        if (_heatFirst) [s appendFormat:@"; heat %@ -> %@", _heatFirst, _heatLast];
        double cpu = 0;
        for (NSArray<NSNumber *> *values in _cpu.allValues) {
            double sum = 0;
            for (NSNumber *v in values) sum += v.doubleValue;
            cpu = MAX(cpu, sum / values.count);
        }
        if (cpu) [s appendFormat:@"; CPU %.2f cores (the game's process)", cpu / 100];
        if (_compileLines) [s appendFormat:@", FEX compiling %.0f%% of a core", _compiling / _compileLines];
        if (_syscallLines) [s appendFormat:@", %.0f syscalls/s", _syscalls / _syscallLines];
        if (_vulkan) [s appendFormat:@"; Vulkan a second:%@", _vulkan];
    }
    void (^finish)(NSString *, BOOL) = _finish;
    NSString *summary = [s copy];
    dispatch_async(dispatch_get_main_queue(), ^{ finish(summary, measured); });
}
@end
