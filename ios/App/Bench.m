#import "Bench.h"
#include "mdnative.h"
#include <math.h>
#include <sys/sysctl.h>

// The world is Pinguin's own (tools/bench-world, the same on every device): creative mode, noon, clear weather, no
// daylight cycle, no mobs spawning, the player at the spawn looking north. Once the player has joined and the world
// has loaded (SETTLE seconds), the bench plays three parts, each measured on its own for MEASURE seconds after LEAD
// seconds of the same activity:
// - walk: forward, jumping (which climbs a block in the way), looking level and turning a full circle every 15 s, so
//   it walks in circles of about 10 m and sees every direction, as someone playing does;
// - panorama, for the GPU: on a glass block 40 above the ground, looking 25 degrees down and turning slowly, a full
//   circle in the part: the most terrain to draw, little new to build;
// - new land, for the CPU: flying straight at a sprint, 20 blocks a second, so the game generates the world and builds
//   its meshes all the time.
// The mouse turns 0.15 degrees a pixel at the bench's sensitivity (0.5). Keys and motion go through the X server, as
// the game controller's do.
static const double SETTLE = 20, LEAD = 5, MEASURE = 30, GIVE_UP = 600;
enum { WAIT_MENU, CLICKING, WAIT_JOIN, PLAYING, DONE };
enum { WALK, PANORAMA, NEW_LAND, PARTS };
static NSString *const part_names[PARTS] = {@"walk", @"panorama (GPU)", @"new land (CPU)"};

typedef struct {
    double fps[16];
    unsigned windows, slow;
    double longest, gpu_ms, gpu_busy;
    unsigned gpu_lines;
    double cpu, compiling, syscalls;
    unsigned cpu_lines, compile_lines, syscall_lines;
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
    Part _parts[PARTS];
    NSString *_size, *_heatFirst, *_heatLast, *_vulkan;
    dispatch_source_t _turn;   // turns the player by _turnPixels every 25 ms
    int _turnPixels;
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
        __weak Bench *weak = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(GIVE_UP * NSEC_PER_SEC)), _queue, ^{
            [weak end:@"gave up after 10 minutes"];
        });
    }
    return self;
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
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    NSArray<NSString *> *c;
    if (!_java && [line containsString:@"java-pie"] && [line containsString:@"running "]) _java = now;
    if ((c = captures(@"Initial mode: (\\d+) x (\\d+)", line))) _width = c[0].integerValue, _height = c[1].integerValue;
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
        } else if (_state == PLAYING && !p && !_parts[WALK].measured) {
            _loadSlow += (unsigned)c[2].integerValue;
            _loadLongest = MAX(_loadLongest, c[1].doubleValue);
        }
    }
    if (!p) return;
    if ((c = captures(@"screen: .*heat (\\w+).* at (\\d+x\\d+), the GPU busy ([0-9.]+) ms a frame \\((\\d+)%", line))) {
        if (!_heatFirst) _heatFirst = c[0];
        _heatLast = c[0];
        _size = c[1];
        if (into >= 5) p->gpu_ms += c[2].doubleValue, p->gpu_busy += c[3].doubleValue, p->gpu_lines++;
    }
    if (into < 10) return;
    if ((c = captures(@"busy: (\\d+) syscalls/s", line))) p->syscalls += c[0].doubleValue, p->syscall_lines++;
    if ((c = captures(@"FEX compiler, 10 s: .*, (\\d+)% of a core compiling", line)))
        p->compiling += c[0].doubleValue, p->compile_lines++;
    // The game's process is the one using the most.
    if ((c = captures(@"threads pid \\d+: (\\d+)% of a core in all", line)) && c[0].doubleValue > 50)
        p->cpu += c[0].doubleValue, p->cpu_lines++;
    NSRange per = [line rangeOfString:@"vulkan per second:"];
    if (per.location != NSNotFound && _part == WALK) _vulkan = [line substringFromIndex:per.location + per.length];
}

// ---- getting into the world ----

// Minecraft 1.7.10's menus at GUI scale 2 (the bench's options): Singleplayer, the bench world (the only one of its
// list), then Play Selected World. If the game has not started its integrated server 10 s later,
// the world is double-clicked, which starts it too (as players do). All of it is tried again once if the player has
// not joined a minute later. The frame after each step is saved (Bench-<try>-<step>.png in the app's folder), to see
// what the game showed when it does not go as planned.
- (void)clickIntoWorldIn:(double)seconds {
    if (!_width || !_height) { [self end:@"Minecraft's window size was not logged"]; return; }
    long f = 1;
    while (f < 2 && _width / (f + 1) >= 320 && _height / (f + 1) >= 240) f++;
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

static void tap(uint32_t keysym) {
    md_native_x11_key(keysym, 1);
    usleep(40000);
    md_native_x11_key(keysym, 0);
}

// A command typed in the chat ('/' opens it with the slash), then Return. Capitals and '~' are shifted keys: the X
// server sends the keysym's key, and the game reads the character from the key and the modifiers.
static void command(NSString *text) {
    tap('/');
    usleep(400000);
    for (NSUInteger i = 0; i < text.length; i++) {
        unichar c = [text characterAtIndex:i];
        BOOL shifted = c == '~' || (c >= 'A' && c <= 'Z');
        if (shifted) md_native_x11_key(0xffe1, 1);
        tap(c);
        if (shifted) md_native_x11_key(0xffe1, 0);
        usleep(15000);
    }
    tap(0xff0d);
    usleep(500000);
}

- (void)turnBy:(int)pixels {
    _turnPixels = pixels;
    if (!pixels) {
        if (_turn) dispatch_source_cancel(_turn), _turn = nil;
        return;
    }
    if (_turn) return;
    _turn = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_turn, DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC, NSEC_PER_MSEC);
    __weak Bench *weak = self;
    dispatch_source_set_event_handler(_turn, ^{
        Bench *bench = weak;
        if (bench) md_native_x11_motion(bench->_turnPixels, 0);
    });
    dispatch_resume(_turn);
}

static void release_all(void) {
    md_native_x11_key('w', 0);
    md_native_x11_key(' ', 0);
    md_native_x11_key(0xffe3, 0);  // left control: sprint
}

// Looks down as far as it goes, then up by `up` degrees.
static void look(double up) {
    md_native_x11_motion(0, 1000);
    md_native_x11_motion(0, -(int)lround(up / 0.15));
}

- (void)measure:(int)part {
    _part = part;
    _partFrom = CFAbsoluteTimeGetCurrent();
    _parts[part].measured = YES;
}

- (void)play {
    // The world comes in creative mode at noon, with no daylight cycle, clear weather and no mobs spawning
    // (tools/bench-world): nothing to set up in the chat.
    double t = SETTLE;
    // walk
    [self after:t do:^{
        look(90);
        md_native_x11_key('w', 1);
        md_native_x11_key(' ', 1);
        [self turnBy:4];
    }];
    [self after:t + LEAD do:^{ [self measure:WALK]; }];
    t += LEAD + MEASURE;
    // panorama
    [self after:t do:^{
        self->_part = -1;
        [self turnBy:0];
        release_all();
        usleep(300000);
        command(@"setblock ~ ~40 ~ glass");
        command(@"tp ~ ~41 ~");
        look(65);
        [self turnBy:2];  // 2400 pixels, a full circle, in 30 s
    }];
    [self after:t + 4 + LEAD do:^{ [self measure:PANORAMA]; }];
    t += 4 + LEAD + MEASURE;
    // new land: double space starts flying, then forward at a sprint
    [self after:t do:^{
        self->_part = -1;
        [self turnBy:0];
        look(80);
        tap(' ');
        usleep(120000);
        tap(' ');
        usleep(300000);
        md_native_x11_key(0xffe3, 1);
        md_native_x11_key('w', 1);
    }];
    [self after:t + LEAD do:^{ [self measure:NEW_LAND]; }];
    t += LEAD + MEASURE;
    [self after:t do:^{ [self end:nil]; }];
}

// ---- the summary ----

static NSString *describe(const Part *p) {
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
    if (p->cpu_lines) [s appendFormat:@", CPU %.2f cores", p->cpu / p->cpu_lines / 100];
    if (p->compile_lines) [s appendFormat:@", FEX compiling %.0f%%", p->compiling / p->compile_lines];
    if (p->syscall_lines) [s appendFormat:@", %.0f syscalls/s", p->syscalls / p->syscall_lines];
    return s;
}

- (void)end:(NSString *)failure {
    if (_state == DONE) return;
    BOOL all = !failure && _parts[NEW_LAND].measured;
    _state = DONE;
    [self turnBy:0];
    release_all();
    NSBundle *app = NSBundle.mainBundle;
    // The device (hw.machine: iPhone17,1 for an iPhone 16 Pro, iPad15,7 for an iPad with the A16), the build and the
    // frame size; the frames are not paced to the screen, so the screen's refresh rate does not matter.
    char machine[64] = "?";
    size_t length = sizeof(machine);
    sysctlbyname("hw.machine", machine, &length, NULL, 0);
    NSMutableString *s = [NSMutableString stringWithFormat:@"%s, %@ (%@), Pinguin Bench at %@ unpaced: ", machine,
                                                          [app objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                                          [app objectForInfoDictionaryKey:@"CFBundleVersion"],
                                                          _size ?: @"?"];
    if (_java && _menu) [s appendFormat:@"menu %.1f s after Java started", _menu - _java];
    if (_menu && _join) [s appendFormat:@", world %.1f s after the menu", _join - _menu];
    if (_join) [s appendFormat:@" (%u waits over 100 ms while it loaded, longest %.0f ms)", _loadSlow, _loadLongest];
    for (int i = 0; i < PARTS; i++)
        if (_parts[i].measured) [s appendFormat:@"; %@: %@", part_names[i], describe(&_parts[i])];
    if (_heatFirst) [s appendFormat:@"; heat %@ -> %@", _heatFirst, _heatLast];
    if (_vulkan) [s appendFormat:@"; Vulkan a second while walking:%@", _vulkan];
    if (!all) [s appendFormat:@"; NOT FINISHED: %@", failure ?: @"ended early"];
    void (^finish)(NSString *, BOOL) = _finish;
    NSString *summary = [s copy];
    dispatch_async(dispatch_get_main_queue(), ^{ finish(summary, all); });
}
@end
