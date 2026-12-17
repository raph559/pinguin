#import "PinguinEngine.h"
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import "AudioOut.h"
#import "Gamepad.h"
#include "Probe.h"
#include "RuntimeRoot.h"
#include "host_gl.h"
#include "host_vk.h"
#include "pinguin.h"
#include "dispatch.h"
#include "host.h"
#include "translate.h"
#include "jitpool.h"
#include "profile.h"
#import "SteamInstaller.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <resolv.h>
#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <zlib.h>
#include <limits.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

static NSString *const NativeRootStamp = @"NativeRoot.version";
// The file steam/taskset looks for to leave out Steam's web helper, at its path in the guest and in the root.
static NSString *const NoWebHelperFlag = @"/tmp/pinguin-no-webhelper";
// The folder Pinguin runs FEX from, which holds the app's own build of FEX and FEXServer (Steam's version, with the
// fixes on the pinguin branch of github.com/raph559/FEX) and links to its thunks, all from /opt/pinguin/fex; the PC
// (x86-64) root Steam's games run with, made from Steam's Linux runtime; and Pinguin's own, Debian's libraries for the
// x86 programs that are not Steam's, such as Java, with the programs the x86 tests run before Steam's runtime is
// installed in a folder of their own (tools/x86root) (guest paths).
static NSString *const FEXDirectory = @"/home/deck/.pinguin-fex";
static NSString *const BundledFEXDirectory = @"/opt/pinguin/fex";
static NSString *const FEXRootPath = @"/home/deck/.fexroot";
static NSString *const X86RootPath = @"/opt/pinguin/x86root";
static NSString *const X86ToolsPath = @"/opt/pinguin/x86root/opt/tests";
static NSString *const SteamRuntimePath = @"/home/deck/.local/share/Steam/steamapps/common/SteamLinuxRuntime_4";
// Steam's record of that runtime's install (app 4183110), with its state.
static NSString *const SteamRuntimeManifest = @"/home/deck/.local/share/Steam/steamapps/appmanifest_4183110.acf";
// Steam Linux Runtime 1.0 (scout, app 1070560): legacy i386/x86_64 fallback layer behind runtime 4.
static NSString *const SteamScoutPath = @"/home/deck/.local/share/Steam/steamapps/common/SteamLinuxRuntime";
static NSString *const SteamScoutManifest = @"/home/deck/.local/share/Steam/steamapps/appmanifest_1070560.acf";
// The crash reporter preloaded into x86 programs (selftest/x86crash.c).
static NSString *const X86CrashPreload = @"FEX_ENV=LD_PRELOAD=/opt/pinguin/x86/crash.so";
static NSString *const SteamPath = @"/home/deck/.local/share/Steam";

// What every X11 program of a session gets: sound through ALSA to the app (asound.conf), and the virtual controller
// where SDL looks without udev.
static NSArray<NSString *> *x11_client_environment(void) {
    return @[@"DISPLAY=:0", @"ALSA_CONFIG_PATH=/opt/pinguin/x86/asound.conf", @"SDL_AUDIODRIVER=alsa",
             @"SDL_JOYSTICK_DEVICE=/dev/input/event0", @"SDL_JOYSTICK_DISABLE_UDEV=1"];
}

// env with Pinguin's own x86 root in place of the one made from Steam's runtime.
static NSArray<NSString *> *with_x86_root(NSArray<NSString *> *env) {
    NSMutableArray<NSString *> *out = [env mutableCopy];
    NSUInteger at = [out indexOfObject:[@"FEX_ROOTFS=" stringByAppendingString:FEXRootPath]];
    if (at != NSNotFound) out[at] = [@"FEX_ROOTFS=" stringByAppendingString:X86RootPath];
    return out;
}

// with_x86_root, and the libraries only the x86 tests' programs use on the loader's search path.
static NSArray<NSString *> *with_x86_tools(NSArray<NSString *> *env) {
    NSMutableArray<NSString *> *out = [with_x86_root(env) mutableCopy];
    for (NSUInteger i = 0; i < out.count; i++)
        if ([out[i] hasPrefix:@"LD_LIBRARY_PATH="]) out[i] = [out[i] stringByAppendingFormat:@":%@/lib", X86ToolsPath];
    return out;
}

// The app's name, for messages that tell the player what to do.
static NSString *app_name(void) {
    NSBundle *bundle = NSBundle.mainBundle;
    return [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: [bundle objectForInfoDictionaryKey:@"CFBundleName"]
        ?: @"the app";
}

// Set once guest code has run: the JIT region is authorized for the rest of the launch, though the debugger that
// authorized it has detached (StikDebug's script answers one brk #0x69).
static BOOL engine_started;
// The code memory reserved as the app opens (PinguinEngine init), while the debugger is attached, and whether it was
// authorised then. Until StikDebug has answered, it runs a core flat out: 98% for 48 s in build 213, until iOS killed
// it for that, and the first Play then ended the app on a brk #0x69 nothing answered.
static dispatch_group_t code_memory;
static _Atomic BOOL code_memory_authorised;
static BOOL code_memory_later;  // +setPreparesCodeMemoryLater: the app calls prepareCodeMemory itself

static BOOL process_traced(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info = {0};
    size_t size = sizeof(info);
    return !sysctl(mib, 4, &info, &size, NULL, 0) && (info.kp_proc.p_flag & P_TRACED);
}

// 384 MiB authorised in all on smaller devices, or 560 MiB (288 MiB translator + 272 MiB FEX pool) on >= 6 GiB devices:
// Steam + Chromium (libcef.so) + V8 need ~220-250 MiB of translated ARM64 code, so 112 MiB thrashed ~1.6 full cache
// flushes/s. core/translate.c still caps jit_bytes + pool at available/8 if headroom is tighter.
static size_t jit_bytes(void) {
    const char *fexJit = getenv("PINGUIN_NATIVE_FEX_JIT");
    if (!fexJit || strcmp(fexJit, "native")) return 384u << 20;
    return NSProcessInfo.processInfo.physicalMemory >= (6ull << 30) ? (288u << 20) : (112u << 20);
}
// The screen's highest refresh rate (120 with ProMotion): guest Vulkan presentation paces itself to it (PINGUIN_DISPLAY_HZ).
static NSInteger display_hz = 60;
// The X screen's size when a session does not choose one: the phone's screen in landscape, all its pixels (2622x1206 on
// an iPhone 16 Pro), times the render scale (the app's Render setting: NSUserDefaults "renderScale", in percent). A
// Vulkan program's window that fills it goes to the display straight from the GPU (pinguin_native_set_presenter), with no
// copy through the CPU, and the display scales it to the screen. Fewer pixels tell whether a game waits on them or on
// its draw calls.
static long native_width = 854, native_height = 480;
static double render_percent(void) {
    double percent = [NSUserDefaults.standardUserDefaults doubleForKey:@"renderScale"];
    return percent >= 25 && percent <= 100 ? percent : 100;
}
CGSize PinguinRenderSizeAt(CGSize target, double percent) {
    double share = percent / 100;
    return CGSizeMake((long)((long)target.width * share) & ~1L, (long)((long)target.height * share) & ~1L);
}
CGSize PinguinRenderSize(CGSize target, NSInteger percent) {
    return PinguinRenderSizeAt(target, percent ? (double)percent : render_percent());
}
static long screen_width(void) { return (long)PinguinRenderSize(CGSizeMake(native_width, native_height), 0).width; }
static long screen_height(void) { return (long)PinguinRenderSize(CGSizeMake(native_width, native_height), 0).height; }
static NSString *screen_geometry(void) { return [NSString stringWithFormat:@"%ldx%ld", screen_width(), screen_height()]; }

// zink's render pass tracking, which Mesa turns on for tiled GPUs (Qualcomm, ARM, Imagination, and Apple's own GPU with
// its Mesa driver, Honeykrisp) but not for MoltenVK, though Apple's GPUs are tiled too: from what the application did
// (clears, invalidations) it chooses each attachment's load and store, so a pass does not read the image and depth
// buffer into the tiles, or write them back, for nothing, and fewer passes are split.
static NSString *const ZinkTilerTracking = @"ZINK_DEBUG=rp";

// Zink's debug flags: tiler tracking, and with low input lag its flush and present on the game's own thread.
static NSString *zink_debug(BOOL lowInputLag) {
    return lowInputLag ? [ZinkTilerTracking stringByAppendingString:@",flushsync"] : ZinkTilerTracking;
}

// Mesa's option (driconf, read from the environment) that has every shader start as if it said "#extension all : warn":
// the GLSL of programs written against NVIDIA's and AMD's drivers, which do not ask for the extensions whose functions
// they call, compiles here too. Mesa otherwise refuses it, for example texture2DLod in a GLSL 1.20 fragment shader
// without ARB_shader_texture_lod (OptiFine's shader packs, 2026-12-03).
static NSString *const GLSLExtensionsByDefault = @"force_glsl_extensions_warn=true";

// Build 251's Zink eager flush (tools/mesa/patches/0010, PINGUIN_ZINK_EAGER_FLUSH) stays off: it left the GPU's gap of about
// 4 ms a game frame where it was (CHANGELOG, build 251).

NSString *const PinguinLowInputLagKey = @"lowInputLag";

BOOL PinguinLowInputLag(void) {
    NSNumber *on = [NSUserDefaults.standardUserDefaults objectForKey:PinguinLowInputLagKey];
    return [on isKindOfClass:NSNumber.class] ? on.boolValue : YES;
}

NSString *const PinguinShortScreenQueueKey = @"shortScreenQueue";

BOOL PinguinShortScreenQueue(void) {
    NSNumber *on = [NSUserDefaults.standardUserDefaults objectForKey:PinguinShortScreenQueueKey];
    return [on isKindOfClass:NSNumber.class] ? on.boolValue : YES;
}

NSString *const PinguinMinecraftMemoryMBKey = @"minecraftMemoryMB";

NSInteger PinguinMinecraftDefaultMemoryMB(void) {
    unsigned long long mem = NSProcessInfo.processInfo.physicalMemory;
    if (mem >= (7ull << 30)) return 2048;
    if (mem >= (5ull << 30)) return 1536;
    return 768;
}

NSInteger PinguinMinecraftMaxMemoryMB(void) {
    uint64_t budget = (uint64_t)os_proc_available_memory();
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        budget += info.phys_footprint;
    if (!budget) budget = NSProcessInfo.processInfo.physicalMemory;
    NSInteger cap = (NSInteger)(((budget + (128ull << 20)) >> 20) & ~255ll);
    return MIN(MAX(cap, 1024), 8192);
}

NSInteger PinguinMinecraftMemoryMB(void) {
    NSInteger chosen = [NSUserDefaults.standardUserDefaults integerForKey:PinguinMinecraftMemoryMBKey];
    if (chosen > 0) return MIN(MAX(chosen, 512), PinguinMinecraftMaxMemoryMB());
    return PinguinMinecraftDefaultMemoryMB();
}

static NSArray<NSString *> *glx_environment(NSString *libraries, PinguinBenchSettings settings) {
    // Low input lag (build 255): zink then flushes and presents on the game's own thread. Its swap returns once the
    // guest's pacing wait is over (guest_wsi.c pace), and the game reads input for its next frame after the wait. On
    // zink's flush thread the wait held back the next frame's submission instead: that frame was drawn already, from
    // input read before the wait.
    NSString *zink = zink_debug(PinguinLowInputLag());
    NSMutableArray<NSString *> *env = [NSMutableArray arrayWithArray:@[
        @"MESA_LOADER_DRIVER_OVERRIDE=zink", @"GALLIUM_DRIVER=zink",
        @"LIBGL_KOPPER_DRI2=1",  // Xtigervnc has no DRI3.
        zink, GLSLExtensionsByDefault]];
    if (settings & PinguinBenchMesa) {
        libraries = [@"/opt/pinguin/mesa/lib:" stringByAppendingString:libraries];
        [env addObject:@"LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri"];
        if (settings & PinguinBenchAsyncPresent) [env addObject:@"ZINK_PINGUIN_ASYNC_PRESENT=1"];
    }
    [env addObject:[@"LD_LIBRARY_PATH=" stringByAppendingString:libraries]];
    return env;
}

// On every screen since build 219: a 60 Hz one (the iPad's) shows 60 with the game at 30 for x2. The multipliers are
// limited by PinguinFactor alone, which keeps the game at 10 frames a second or more.
BOOL PinguinFrameGeneration(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:@"frameGeneration"];
}

NSString *const PinguinFrameGenerationPresetKey = @"frameGenerationPreset";

NSInteger PinguinFrameGenerationPreset(void) {
    NSInteger preset = [NSUserDefaults.standardUserDefaults integerForKey:PinguinFrameGenerationPresetKey];
    return preset >= 0 && preset <= 2 ? preset : 0;
}

NSString *const PinguinFrameGenerationMultiplierKey = @"frameGenerationMultiplier";

NSInteger PinguinFrameGenerationMultiplier(void) {
    NSNumber *multiplier = [NSUserDefaults.standardUserDefaults objectForKey:PinguinFrameGenerationMultiplierKey];
    if (![multiplier isKindOfClass:NSNumber.class]) return 2;
    NSInteger n = multiplier.integerValue;
    return n == 0 || (n >= 2 && n <= 4) ? n : 2;
}

NSInteger PinguinShownRate(void) {
    NSInteger cap = [NSUserDefaults.standardUserDefaults integerForKey:@"maxFps"];
    return cap >= 24 && cap < display_hz ? cap : display_hz;
}

NSInteger PinguinFactor(NSInteger shown, NSInteger multiplier) {
    return MIN(multiplier ?: 2, MAX(2, MIN(4, shown / 10)));
}

NSInteger PinguinGameRate(NSInteger shown, NSInteger factor) {
    return factor > 1 ? (shown + factor - 1) / factor : shown;
}

// The frames a second guest Vulkan presentation paces itself to (PINGUIN_DISPLAY_HZ): the screen's highest refresh rate, or
// less when the app's FPS button caps it (NSUserDefaults "maxFps"). A game that could draw more draws no more, so the GPU
// does that much less work and the phone heats less. With frame generation, that rate divided by the multiplier (auto
// starts at 2; the app changes the rate as it goes, pinguin_native_set_pace): 27 with x3 for 80 shown.
static long frame_rate_for(NSInteger shown) {
    if (PinguinFrameGeneration()) return (long)PinguinGameRate(shown, PinguinFactor(shown, PinguinFrameGenerationMultiplier()));
    return (long)shown;
}

static long frame_rate(void) { return frame_rate_for(PinguinShownRate()); }

// The rate shown (PinguinShownRate) each running game launchSteamGame started was paced for, the latest last, each in
// a box of its own (an NSInteger) so a game's exit removes its own.
static NSMutableArray<NSMutableData *> *game_shown_rates(void) {
    static NSMutableArray<NSMutableData *> *rates;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ rates = [NSMutableArray array]; });
    return rates;
}

NSInteger PinguinGameShownRate(void) {
    NSMutableArray<NSMutableData *> *rates = game_shown_rates();
    @synchronized (rates) { return rates.count ? *(const NSInteger *)rates.lastObject.bytes : 0; }
}

void PinguinSetGameShownRate(NSInteger rate) {
    NSMutableArray<NSMutableData *> *rates = game_shown_rates();
    @synchronized (rates) {
        for (NSMutableData *box in rates) *(NSInteger *)box.mutableBytes = rate;
    }
}

// env with low input lag as it is set now: a session's environment is kept from when the session started.
static NSArray<NSString *> *with_input_lag_now(NSArray<NSString *> *env) {
    BOOL low = PinguinLowInputLag();
    NSMutableArray<NSString *> *out = [NSMutableArray arrayWithCapacity:env.count];
    for (NSString *item in env) {
        if ([item hasPrefix:@"PINGUIN_LOW_INPUT_LAG="])
            [out addObject:low ? @"PINGUIN_LOW_INPUT_LAG=1" : @"PINGUIN_LOW_INPUT_LAG=0"];
        else if ([item isEqualToString:zink_debug(YES)] || [item isEqualToString:zink_debug(NO)])
            [out addObject:zink_debug(low)];
        else
            [out addObject:item];
    }
    return out;
}

@interface PinguinGameLoad ()
@property(nonatomic) NSTimeInterval seconds;
@property(nonatomic, copy) NSString *window;
@property(nonatomic) double megabytesRead, megabytesPerSecond, blocksPerSecond, cores, busiestCores;
@property(nonatomic, copy) NSString *busiestThread;
@end

@implementation PinguinGameLoad
- (NSString *)summary {
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    if (!self.window) [parts addObject:@"no window yet"];
    if (self.megabytesPerSecond >= 1)
        [parts addObject:[NSString stringWithFormat:@"reading files at %.0f MB/s (%.0f MB so far)", self.megabytesPerSecond,
                                                    self.megabytesRead]];
    if (self.blocksPerSecond >= 50)
        [parts addObject:[NSString stringWithFormat:@"translating x86 code run for the first time (%.0f blocks/s)",
                                                    self.blocksPerSecond]];
    if (self.busiestCores >= 0.3)
        [parts addObject:[NSString stringWithFormat:@"%@ at %.0f%% of a core", self.busiestThread ?: @"a thread",
                                                    self.busiestCores * 100]];
    if (!parts.count) [parts addObject:self.cores >= 0.1 ? @"working" : @"waiting"];
    return [NSString stringWithFormat:@"%.0f s: %@", self.seconds, [parts componentsJoinedByString:@"; "]];
}
@end

// The 10 s report's progress, for report_watchdog: when the last one began and ended, and the step it is in.
static _Atomic uint64_t report_began_ns, report_ended_ns;
static const char *_Atomic report_step;
static __weak PinguinEngine *report_engine;

@implementation PinguinEngine {
    NSString *_geometry;
    _Atomic int _running;          // pinguin_native_run calls in progress
    _Atomic unsigned _generation;  // bumped by stop: clients of an older session do not start
    dispatch_source_t _stats;
    dispatch_queue_t _queue;
    NSFileHandle *_logFile;
    NSTimeInterval _began;         // when the session or test being logged started
    void (^_line)(NSString *);
    NSArray<NSString *> *_steamEnv;  // the Steam client's environment, for the games launchSteamGame starts
    unsigned _steamSession;          // the session (_generation) the Steam client runs in
    BOOL _steamClientless;           // that session runs games without the client (startSteamGameSession)
    NSMutableArray<NSMutableData *> *_steamGames;  // each running game's first guest pid, which names its session
    NSMutableData *_lastGame;        // the one launchSteamGame started last, for steamGameLoad
    NSDate *_lastGameLaunched;
    NSString *_lastGameWindow;       // the first window that appeared after it started
    pinguin_session_activity _activity;  // steamGameLoad's previous look, at _activityAt, of session _activitySid
    NSDate *_activityAt;
    int _activitySid;
    dispatch_source_t _steamWatch;   // follows the client's sign-in in its logs
    NSMutableDictionary<NSString *, void (^)(int)> *_guestUnixServers;  // listenGuestUnixPath's accept blocks
}

// The engine's own messages from the host side (host_vk.c's GPU features, host_darwin.c's code memory,
// pinguin_log(NULL, ...), Mesa's and KosmicKrisp's warnings) are written to the app's stderr, which no log reads on
// iOS. stderr goes through a pipe once a process: every line still reaches the original stderr (Xcode's console), and
// those that start with "PINGUIN ", "vulkan:" or "MESA" also reach the session log, 50 a second at most. Others,
// NSLog's included, are not forwarded: a line the app's log handler printed again could otherwise come back forever.
static void forward_host_stderr(PinguinEngine *engine) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        int fds[2];
        if (pipe(fds)) return;
        int original = dup(STDERR_FILENO);
        if (original < 0 || dup2(fds[1], STDERR_FILENO) < 0) {
            close(fds[0]);
            close(fds[1]);
            if (original >= 0) close(original);
            return;
        }
        close(fds[1]);
        int reading = fds[0];  // a block cannot capture the array
        setvbuf(stderr, NULL, _IOLBF, 0);
        __weak PinguinEngine *weak = engine;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            FILE *in = fdopen(reading, "r");
            char buffer[2048];
            uint64_t second = 0, sent = 0, dropped = 0;
            while (in && fgets(buffer, sizeof(buffer), in)) {
                size_t n = strlen(buffer);
                ssize_t ignored = write(original, buffer, n);
                (void)ignored;
                bool ours = !strncmp(buffer, "PINGUIN ", 8) || !strncmp(buffer, "vulkan:", 7) || !strncmp(buffer, "MESA", 4) ||
                            !strncmp(buffer, "kosmickrisp:", 12);
                if (!ours) continue;
                uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000u;
                if (now != second) {
                    PinguinEngine *e = dropped ? weak : nil;
                    if (e) [e emit:[NSString stringWithFormat:@"host messages: %llu more not logged in a second",
                                                              (unsigned long long)dropped]];
                    second = now;
                    sent = dropped = 0;
                }
                if (++sent > 50) { dropped++; continue; }
                while (n && (buffer[n - 1] == '\n' || buffer[n - 1] == '\r')) buffer[--n] = 0;
                NSString *line = [[NSString alloc] initWithUTF8String:buffer[0] == 'P' ? buffer + 8 : buffer];
                PinguinEngine *e = weak;
                if (e && line) [e emit:line];
            }
            if (in) fclose(in);
        });
    });
}

- (instancetype)init {
    if ((self = [super init])) _queue = dispatch_queue_create("pinguin.engine", DISPATCH_QUEUE_SERIAL);
    forward_host_stderr(self);
    // FEX's code runs as it is instead of translated (core/jitpool.c): its code memory is the end of the region the
    // debugger authorises at start.
    setenv("PINGUIN_NATIVE_FEX_JIT", "native", 0);
    // Returns predicted again from 206 (core/translate.c emit_call; off from 167 to 205 after a hang on 166). The
    // translated code was found to do the same thing with or without; if a thread spins in FEX's code again, the
    // profile logs the x86 code it spins on ("spins with x86 rip").
    void (^readHz)(void) = ^{
        display_hz = UIScreen.mainScreen.maximumFramesPerSecond ?: 60;
        CGSize pixels = UIScreen.mainScreen.nativeBounds.size;
        long wide = (long)MAX(pixels.width, pixels.height) & ~1L;
        long narrow = (long)MIN(pixels.width, pixels.height) & ~1L;
        if (wide >= 640 && narrow >= 360) native_width = wide, native_height = narrow;
    };
    if (NSThread.isMainThread) readHz();
    else dispatch_sync(dispatch_get_main_queue(), readHz);
    // Two of FEX's largest code buffers (128 MiB) at once: the new one and the old one its idle threads still hold.
    setenv("PINGUIN_NATIVE_FEX_JIT_MB", "272", 0);
    // 90 shown a second (build 213) is 80 now: iOS gave 80 for it.
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if ([defaults integerForKey:@"maxFps"] == 90) [defaults setInteger:80 forKey:@"maxFps"];
    if (!code_memory_later) [self prepareCodeMemory];
    return self;
}

+ (void)setPreparesCodeMemoryLater:(BOOL)later {
    code_memory_later = later;
}

// The code memory now, while the debugger is attached, so StikDebug answers within seconds of the app opening and
// leaves, rather than at the first Play (pinguin_native_run waits for this if a game starts first). Not without a
// debugger: the first run reports that as before. While StikDebug answers, the whole process is stopped.
- (void)prepareCodeMemory {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!process_traced()) return;
        code_memory = dispatch_group_create();
        dispatch_group_async(code_memory, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            int status = pinguin_native_prepare(jit_bytes());
            if (!status) code_memory_authorised = YES;
            fprintf(stderr, "Pinguin: code memory reserved and authorised %s, in %.0f ms%s\n",
                    code_memory_later ? "when the app asked" : "as the app opened",
                    (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6, status ? " (it failed)" : "");
        });
    });
}

- (NSURL *)supportDirectory {
    NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                          inDomains:NSUserDomainMask].firstObject;
    NSURL *dir = [support URLByAppendingPathComponent:@"Pinguin" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    return dir;
}

- (NSString *)takeAutorun {
    NSURL *url = [[self supportDirectory] URLByAppendingPathComponent:@"autorun"];
    NSString *name = [NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:NULL];
    [NSFileManager.defaultManager removeItemAtURL:url error:NULL];
    return [name stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

// Every line says how long after the session's start it was written.
- (NSString *)stamped:(NSString *)text {
    return [NSString stringWithFormat:@"PINGUIN [%.1f] %@", _began ? NSDate.date.timeIntervalSince1970 - _began : 0.0,
                                      text];
}

- (void)emit:(NSString *)text {
    NSString *line = [self stamped:text];
    @synchronized(self) { [_logFile writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]]; }
    void (^sink)(NSString *) = _line;
    dispatch_async(dispatch_get_main_queue(), ^{ if (sink) sink(line); });
}

// The app's name and version, then the Pinguin commit it was built with (Pinguin.version, from ios/tools/package.py).
- (void)emitBuild {
    NSBundle *bundle = NSBundle.mainBundle;
    NSURL *version = [bundle URLForResource:@"Pinguin" withExtension:@"version"];
    NSString *commit = version ? [NSString stringWithContentsOfURL:version encoding:NSUTF8StringEncoding error:NULL] : nil;
    commit = [commit stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    [self emit:[NSString stringWithFormat:@"%@ %@ (%@), Pinguin %@", app_name(),
                                          [bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                          [bundle objectForInfoDictionaryKey:@"CFBundleVersion"],
                                          commit.length ? commit : @"(commit unknown)"]];
}

- (NSString *)dumpNextFrame {
    NSDateFormatter *format = [NSDateFormatter new];
    format.dateFormat = @"yyyyMMdd-HHmmss";
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    NSURL *dir = [[[self supportDirectory] URLByAppendingPathComponent:@"FrameDumps" isDirectory:YES]
        URLByAppendingPathComponent:[format stringFromDate:NSDate.date] isDirectory:YES];
    if (![NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:NULL])
        return nil;
    if (pinguin_native_dump_frame(dir.fileSystemRepresentation)) return nil;
    [self emit:[@"frame dump asked for, into " stringByAppendingString:dir.path]];
    return dir.path;
}

- (void)dumpState {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ pinguin_native_memory_report(); pinguin_native_dump(); });
}

- (void)record:(NSString *)line {
    NSString *text = [self stamped:[line hasPrefix:@"PINGUIN "] ? [line substringFromIndex:8] : line];
    @synchronized(self) { [_logFile writeData:[[text stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]]; }
}

- (BOOL)unpack:(NSURL *)archiveURL into:(NSURL *)root {
    return [self unpack:archiveURL into:root paths:nil];
}

// The paths an archive holds, as written in it; nil if it cannot be read.
- (NSSet<NSString *> *)archivePaths:(NSURL *)archiveURL {
    struct archive *in = archive_read_new();
    archive_read_support_format_tar(in);
    NSMutableSet<NSString *> *paths = [NSMutableSet set];
    BOOL ok = archive_read_open_filename(in, archiveURL.fileSystemRepresentation, 1 << 20) == ARCHIVE_OK;
    struct archive_entry *entry;
    int status = ARCHIVE_OK;
    while (ok && (status = archive_read_next_header(in, &entry)) == ARCHIVE_OK) {
        [paths addObject:@(archive_entry_pathname(entry))];
        archive_read_data_skip(in);
    }
    archive_read_free(in);
    return ok && status == ARCHIVE_EOF ? paths : nil;
}

// `paths`, if given, gets each path as written in the archive.
- (BOOL)unpack:(NSURL *)archiveURL into:(NSURL *)root paths:(NSMutableArray<NSString *> *)paths {
    struct archive *in = archive_read_new();
    archive_read_support_format_tar(in);
    struct archive *out = archive_write_disk_new();
    archive_write_disk_set_options(out, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_SECURE_NODOTDOT);
    BOOL ok = archive_read_open_filename(in, archiveURL.fileSystemRepresentation, 1 << 20) == ARCHIVE_OK;
    struct archive_entry *entry;
    while (ok && archive_read_next_header(in, &entry) == ARCHIVE_OK) {
        [paths addObject:@(archive_entry_pathname(entry))];
        NSString *path = [root.path stringByAppendingPathComponent:@(archive_entry_pathname(entry))];
        archive_entry_set_pathname(entry, path.fileSystemRepresentation);
        const char *hardlink = archive_entry_hardlink(entry);
        if (hardlink) {
            NSString *target = [root.path stringByAppendingPathComponent:@(hardlink)];
            archive_entry_set_hardlink(entry, target.fileSystemRepresentation);
        }
        if (archive_write_header(out, entry) != ARCHIVE_OK) {
            [self emit:[NSString stringWithFormat:@"unpack warning: %s", archive_error_string(out)]];
            continue;
        }
        const void *buffer;
        size_t size;
        la_int64_t offset;
        while (archive_read_data_block(in, &buffer, &size, &offset) == ARCHIVE_OK)
            archive_write_data_block(out, buffer, size, offset);
        archive_write_finish_entry(out);
    }
    archive_read_free(in);
    archive_write_free(out);
    return ok;
}

// Unpacks NativeRoot.tar and NativeExtras.tar from the bundle when they differ from what was unpacked last. The
// packager's NativeRoot.digest ("root SHA256" and "extras SHA256" lines, from guest_root()) says what they are; an app
// without it unpacks once per CFBundleVersion. When only NativeExtras.tar changed, and it still has every path the
// previous one had, it is unpacked over the root as it is.
- (NSURL *)preparedRoot {
    NSBundle *bundle = NSBundle.mainBundle;
    NSURL *archiveURL = [bundle URLForResource:@"NativeRoot" withExtension:@"tar"];
    if (!archiveURL) { [self emit:@"FAIL root: NativeRoot.tar is missing from the app"]; return nil; }
    NSURL *root = [[self supportDirectory] URLByAppendingPathComponent:@"NativeRoot" isDirectory:YES];
    NSURL *stamp = [[self supportDirectory] URLByAppendingPathComponent:NativeRootStamp];
    NSURL *extrasList = [[self supportDirectory] URLByAppendingPathComponent:@"NativeExtras.files"];
    NSURL *digestURL = [bundle URLForResource:@"NativeRoot" withExtension:@"digest"];
    NSString *digest = digestURL ? [NSString stringWithContentsOfURL:digestURL encoding:NSUTF8StringEncoding error:NULL]
                                 : nil;
    NSString *build = digest ?: [bundle objectForInfoDictionaryKey:@"CFBundleVersion"] ?: @"";
    NSString *done = [NSString stringWithContentsOfURL:stamp encoding:NSUTF8StringEncoding error:NULL];
    BOOL exists = [NSFileManager.defaultManager fileExistsAtPath:root.path];
    if ([done isEqualToString:build] && exists) return root;
    NSURL *extras = [bundle URLForResource:@"NativeExtras" withExtension:@"tar"];
    NSString *(^rootLine)(NSString *) = ^NSString *(NSString *text) {
        for (NSString *line in [text componentsSeparatedByString:@"\n"])
            if ([line hasPrefix:@"root "]) return line;
        return nil;
    };
    NSString *wantedRoot = rootLine(digest), *previous = [NSString stringWithContentsOfURL:extrasList
                                                                                  encoding:NSUTF8StringEncoding
                                                                                     error:NULL];
    if (exists && extras && wantedRoot && [wantedRoot isEqualToString:rootLine(done)] && previous) {
        NSSet<NSString *> *now = [self archivePaths:extras];
        NSMutableSet<NSString *> *before = [NSMutableSet setWithArray:[previous componentsSeparatedByString:@"\n"]];
        [before removeObject:@""];
        if (now && [before isSubsetOfSet:now]) {
            [self emit:@"unpacking the new NativeExtras.tar over the Linux root"];
            NSMutableArray<NSString *> *paths = [NSMutableArray array];
            if ([self unpack:extras into:root paths:paths]) {
                [[paths componentsJoinedByString:@"\n"] writeToURL:extrasList atomically:YES
                                                          encoding:NSUTF8StringEncoding error:NULL];
                [build writeToURL:stamp atomically:YES encoding:NSUTF8StringEncoding error:NULL];
                return root;
            }
        }
    }
    [self emit:@"unpacking the Linux root"];
    [NSFileManager.defaultManager removeItemAtURL:stamp error:NULL];
    // /home/deck survives a new build's unpack: it holds Steam's install, downloaded on the device.
    NSURL *home = [root URLByAppendingPathComponent:@"home/deck" isDirectory:YES];
    NSURL *kept = [[self supportDirectory] URLByAppendingPathComponent:@"home-deck.kept" isDirectory:YES];
    if ([NSFileManager.defaultManager fileExistsAtPath:home.path] && ![NSFileManager.defaultManager fileExistsAtPath:kept.path])
        [NSFileManager.defaultManager moveItemAtURL:home toURL:kept error:NULL];
    [NSFileManager.defaultManager removeItemAtURL:root error:NULL];
    [NSFileManager.defaultManager createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:NULL];
    // The guest root, then what Pinguin builds (NativeExtras.tar), which changes with most builds.
    BOOL ok = [self unpack:archiveURL into:root];
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    ok = ok && extras && [self unpack:extras into:root paths:paths];
    if (ok) [[paths componentsJoinedByString:@"\n"] writeToURL:extrasList atomically:YES encoding:NSUTF8StringEncoding
                                                          error:NULL];
    if ([NSFileManager.defaultManager fileExistsAtPath:kept.path]) {
        [NSFileManager.defaultManager removeItemAtURL:home error:NULL];
        [NSFileManager.defaultManager createDirectoryAtURL:home.URLByDeletingLastPathComponent withIntermediateDirectories:YES
                                                attributes:nil error:NULL];
        [NSFileManager.defaultManager moveItemAtURL:kept toURL:home error:NULL];
    }
    for (NSString *dir in @[@"tmp", @"home/deck", @"proc", @"dev/shm"])
        [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:dir]
                                withIntermediateDirectories:YES attributes:nil error:NULL];
    if (ok) [build writeToURL:stamp atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    return ok ? root : nil;
}

- (BOOL)jitAvailable {
    return engine_started || code_memory_authorised || process_traced();
}

- (void)checkJIT:(void (^)(BOOL available))done {
    [self prepareCodeMemory];
    void (^answer)(BOOL) = [done copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (code_memory) dispatch_group_wait(code_memory, DISPATCH_TIME_FOREVER);
        BOOL available = self.jitAvailable;
        dispatch_async(dispatch_get_main_queue(), ^{ answer(available); });
    });
}

- (BOOL)jitAttached {
    if (engine_started) return YES;
    [self prepareCodeMemory];
    // The debugger leaves once it has authorised the code memory reserved as the app opened: wait for that.
    if (code_memory) dispatch_group_wait(code_memory, DISPATCH_TIME_FOREVER);
    if (code_memory_authorised || process_traced()) return YES;
    [self emit:[NSString stringWithFormat:@"FAIL jit: reopen %@ with Launch with JIT in LiveContainer", app_name()]];
    return NO;
}

// Runs argv in the root with stdout/stderr forwarded line by line; returns the wait status.
- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw {
    return [self run:argv root:root x18Raw:raw extraEnv:@[]];
}

- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw extraEnv:(NSArray<NSString *> *)extra {
    return [self run:argv root:root x18Raw:raw extraEnv:extra directory:@"/home/deck" pid:NULL];
}

- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw extraEnv:(NSArray<NSString *> *)extra
    directory:(NSString *)directory pid:(int *)pid {
    return [self run:argv root:root x18Raw:raw extraEnv:extra directory:directory pid:pid sink:nil];
}

// With a sink, the program's lines go to it instead of the log.
- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw extraEnv:(NSArray<NSString *> *)extra
    directory:(NSString *)directory pid:(int *)pid sink:(void (^)(NSString *line))sink {
    int out[2];
    if (pipe(out)) return -1;
    dispatch_semaphore_t drained = dispatch_semaphore_create(0);
    int readFd = out[0];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        FILE *stream = fdopen(readFd, "r");
        char buffer[4096];
        // Into the log (or sink): FEX's debug level ("D Thunks: Adding guest trampoline", hundreds at each start)
        // stays out, and a line among the last four is counted instead of repeated: a program retrying in a loop
        // (ALSA's "underrun occurred" with our card's answer, a hundred times a second) says it once, then how often.
        NSMutableArray<NSString *> *recent = [NSMutableArray array];
        NSUInteger held = 0;
        NSString *heldLine = nil;
        void (^say)(NSString *) = ^(NSString *line) {
            if (sink) sink(line);
            else [self emit:line];
        };
        while (stream && fgets(buffer, sizeof(buffer), stream)) {
            NSString *text = [[NSString alloc] initWithUTF8String:buffer] ?: @"(binary output)";
            NSString *trimmed = [text stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet];
            if ([trimmed hasPrefix:@"PINGUIN "]) trimmed = [trimmed substringFromIndex:8];
            if ([trimmed hasPrefix:@"D "]) continue;
            if (trimmed.length && [recent containsObject:trimmed]) {
                if (!held++) heldLine = trimmed;
                continue;
            }
            if (held) say([NSString stringWithFormat:@"(%lu more of the lines just before, such as \"%@\")",
                                                     (unsigned long)held, heldLine]);
            held = 0;
            [recent addObject:trimmed];
            if (recent.count > 4) [recent removeObjectAtIndex:0];
            say(trimmed);
        }
        if (held) say([NSString stringWithFormat:@"(%lu more of the lines just before, such as \"%@\")",
                                                 (unsigned long)held, heldLine]);
        if (stream) fclose(stream);
        dispatch_semaphore_signal(drained);
    });
    const char **args = calloc(argv.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < argv.count; i++) args[i] = argv[i].UTF8String;
    NSArray<NSString *> *base = @[@"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                                  @"HOME=/home/deck", @"USER=deck", @"LANG=C.UTF-8", @"TERM=dumb",
                                  // Without TZ, glibc checks /etc/localtime on every localtime() call: Unity made
                                  // 2,400 lookups a second. With it, glibc reads the file once.
                                  @"TZ=:/etc/localtime",
                                  // A desktop session's runtime directory and session bus, at a socket nothing serves:
                                  // a program finds no bus instead of launching one. libdbus's autolaunch forks a
                                  // babysitter that never execs and polls for good, and a fork child that never execs
                                  // keeps its parent frozen here (Garry's Mod hung in its fork). SDL warns without the
                                  // directory.
                                  @"XDG_RUNTIME_DIR=/run/user/1000",
                                  @"DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus",
                                  [NSString stringWithFormat:@"PINGUIN_DISPLAY_HZ=%ld", frame_rate()],
                                  @"PINGUIN_VK_DRIVER=kosmickrisp"];
    // An override replaces the base entry with the same name: glibc's getenv returns the first match.
    NSMutableArray<NSString *> *all = [NSMutableArray array];
    for (NSString *entry in base) {
        NSString *key = [[entry componentsSeparatedByString:@"="].firstObject stringByAppendingString:@"="];
        BOOL replaced = NO;
        for (NSString *override in extra) replaced |= [override hasPrefix:key];
        if (!replaced) [all addObject:entry];
    }
    [all addObjectsFromArray:extra];
    const char **env = calloc(all.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < all.count; i++) env[i] = all[i].UTF8String;
    int devnull = open("/dev/null", O_RDONLY);
    pinguin_native_config cfg = {
        .root = root.fileSystemRepresentation, .argv = args, .envp = env, .cwd = directory.fileSystemRepresentation,
        .stdio = {devnull, out[1], out[1]}, .log_fd = out[1], .jit_bytes = jit_bytes(), .x18_raw = raw,
        .pid = pid,
    };
    engine_started = YES;
    _running++;
    int status = pinguin_native_run(&cfg);
    _running--;
    close(out[1]);
    close(devnull);
    dispatch_semaphore_wait(drained, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    free(args);
    free(env);
    return status;
}

- (void)runSelfTestWithLine:(void (^)(NSString *))line done:(void (^)(void))done {
    _line = [line copy];
    void (^finished)(void) = [done copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeSelfTest.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        self->_began = NSDate.date.timeIntervalSince1970;
        [self emitBuild];
        [self emit:@"self-test started"];
        if (![self jitAttached]) {
            [self emit:@"self-test finished"];
            [self->_logFile closeFile];
            self->_logFile = nil;
            dispatch_async(dispatch_get_main_queue(), finished);
            return;
        }
        NSURL *root = [self preparedRoot];
        if (root) {
            NSDate *start = NSDate.date;
            int status = [self run:@[@"/usr/bin/bash", @"/opt/pinguin/m1-selftest.sh"] root:root x18Raw:NO];
            [self emit:[NSString stringWithFormat:@"self-test script exited with status %d after %.1f s", status,
                                                  -start.timeIntervalSinceNow]];
            status = [self run:@[@"/opt/pinguin/x18probe"] root:root x18Raw:YES];
            [self emit:[NSString stringWithFormat:@"x18 probe exited with status %d", status]];
            [self checkFaultSignals:root];
        }
        // Last, so a misbehaving register write cannot take the results above with it.
        char probe[256];
        pinguin_probe_tpidr(probe, sizeof(probe));
        [self emit:@(probe)];
        [self emit:@"self-test finished"];
        [self->_logFile closeFile];
        self->_logFile = nil;
        dispatch_async(dispatch_get_main_queue(), finished);
    });
}

// Faults must reach programs as Linux reports them, at the faulting instruction: FEX repairs its own from them.
- (void)checkFaultSignals:(NSURL *)root {
    int status = [self run:@[@"/opt/pinguin/alignfault"] root:root x18Raw:NO];
    [self emit:[NSString stringWithFormat:@"%@ fault signals: status %d", status ? @"FAIL" : @"PASS", status]];
    // FEX's code run as it is: calls in and out, faults, signals, rewritten code (tests/guest/nativejit.c).
    status = [self run:@[@"/opt/pinguin/nativejit"] root:root x18Raw:NO];
    [self emit:[NSString stringWithFormat:@"%@ FEX code run as it is: status %d", status ? @"FAIL" : @"PASS", status]];
    char jit[400];
    pinguin_jit_report(jit, sizeof(jit));
    if (jit[0]) [self emit:@(jit)];
}

// The StateFlags of a Steam app in its app manifest, or -1 without one.
static long steam_app_state(NSURL *root, NSString *manifest) {
    NSString *acf = [NSString stringWithContentsOfFile:[root.path stringByAppendingString:manifest]
                                              encoding:NSUTF8StringEncoding error:NULL];
    if (!acf) return -1;
    NSRegularExpression *flags = [NSRegularExpression regularExpressionWithPattern:@"\"StateFlags\"\\s+\"([0-9]+)\""
                                                                           options:0 error:NULL];
    NSTextCheckingResult *match = [flags firstMatchInString:acf options:0 range:NSMakeRange(0, acf.length)];
    return match ? [acf substringWithRange:[match rangeAtIndex:1]].integerValue : -1;
}

static long steam_runtime_state(NSURL *root) { return steam_app_state(root, SteamRuntimeManifest); }

static uint64_t fnv1a_file(NSString *path) {
    NSData *data = [NSData dataWithContentsOfFile:path];
    uint64_t hash = 0xcbf29ce484222325ull;
    for (NSUInteger i = 0; i < data.length; i++) hash = (hash ^ ((const uint8_t *)data.bytes)[i]) * 0x100000001b3ull;
    return hash;
}

// Whether every file of the runtime is in place: fully installed (4), with nothing being written, checked or found
// missing. An update Steam has not started yet (2) leaves the files as they were. A download written in place and
// interrupted leaves 1026 (started, required), and its files part old, part new.
static BOOL steam_runtime_complete(long flags) {
    return flags >= 0 && (flags & 4) && !(flags & ~(2L | 4 | 8 | 16 | 64));
}

// The newest platform of Steam's Linux runtime 4 on the device, or nil while it is not completely installed.
- (NSString *)steamRuntimePlatform:(NSURL *)root {
    if (!steam_runtime_complete(steam_runtime_state(root))) return nil;
    NSString *platform = nil;
    for (NSString *name in [NSFileManager.defaultManager
             contentsOfDirectoryAtPath:[root.path stringByAppendingString:SteamRuntimePath] error:nil])
        if ([name hasPrefix:@"steamrt4_platform_"] &&
            (!platform || [name compare:platform options:NSNumericSearch] == NSOrderedDescending))
            platform = name;
    return platform;
}

// The PC (x86-64) root FEX looks libraries up in: Steam's Linux runtime, assembled from its manifest with cloned
// files, which take no space (RuntimeRoot.c), and kept until Steam installs another version.
- (BOOL)prepareFEXRoot:(NSURL *)root path:(NSString *)rootfs {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *platform = [self steamRuntimePlatform:root];
    if (!platform) {
        [self emit:[NSString stringWithFormat:@"FAIL x86 root: Steam's Linux runtime is not completely installed "
                                              @"(StateFlags %ld)", steam_runtime_state(root)]];
        return NO;
    }
    [self emit:[NSString stringWithFormat:@"x86 libraries from %@", platform]];
    NSString *dir = [root.path stringByAppendingString:rootfs];
    NSString *stamp = [dir stringByAppendingPathComponent:@".assembled"];
    // What it was made from: the platform, Pinguin's x86 root, and Steam Linux Runtime 1.0 (scout, 1070560) if ready.
    NSString *extra = [root.path stringByAppendingString:X86RootPath];
    uint64_t hash = fnv1a_file([extra stringByAppendingString:@"/etc/ld.so.cache"]);
    NSString *scoutDir = [root.path stringByAppendingString:SteamScoutPath];
    NSString *scoutMtree = [scoutDir stringByAppendingPathComponent:@"mtree.txt.gz"];
    BOOL hasScout = steam_runtime_complete(steam_app_state(root, SteamScoutManifest)) &&
                    [files fileExistsAtPath:scoutMtree];
    // Rebuild roots assembled before the Scout fallback included NSS modules, even with unchanged manifests.
    NSString *made = hasScout
        ? [NSString stringWithFormat:@"%@ x86root %016llx scout-v2 %016llx", platform, (unsigned long long)hash,
                                     (unsigned long long)fnv1a_file(scoutMtree)]
        : [NSString stringWithFormat:@"%@ x86root %016llx", platform, (unsigned long long)hash];
    if ([[NSString stringWithContentsOfFile:stamp encoding:NSUTF8StringEncoding error:NULL] isEqualToString:made]) {
        [self emit:@"x86 root: already assembled"];
        return YES;
    }
    NSString *source = [root.path stringByAppendingFormat:@"%@/%@", SteamRuntimePath, platform];
    // Built beside and renamed, so an interrupted run leaves no half root. Removing a link leaves its target.
    NSString *fresh = [dir stringByAppendingString:@".new"];
    [files removeItemAtPath:fresh error:nil];
    [files removeItemAtPath:dir error:nil];
    runtime_counts counts;
    char error[2048];
    NSDate *start = NSDate.date;
    if (runtime_root_assemble(source.fileSystemRepresentation, fresh.fileSystemRepresentation, &counts, error,
                              sizeof(error))) {
        [self emit:[NSString stringWithFormat:@"FAIL x86 root: %s", error]];
        return NO;
    }
    // Games made for Steam's older runtime link libraries runtime 4 left out: first Pinguin's x86 root (Debian trixie),
    // then Steam Linux Runtime 1.0 (scout, app 1070560) in both x86_64 and i386 when installed.
    char added[2048];
    int count = runtime_root_add_missing(extra.fileSystemRepresentation, fresh.fileSystemRepresentation, added,
                                         sizeof(added), error, sizeof(error));
    if (count < 0) {
        [self emit:[NSString stringWithFormat:@"FAIL x86 root: %s", error]];
        return NO;
    }
    if (count) [self emit:[NSString stringWithFormat:@"x86 root: %d libraries from Pinguin's x86 root: %s", count, added]];
    if (hasScout) {
        int scoutCount = runtime_root_add_scout_missing(scoutDir.fileSystemRepresentation,
                                                        fresh.fileSystemRepresentation, added, sizeof(added), error,
                                                        sizeof(error));
        if (scoutCount < 0) {
            [self emit:[NSString stringWithFormat:@"WARN x86 root: scout fallback skipped (%s)", error]];
            made = [NSString stringWithFormat:@"%@ x86root %016llx", platform, (unsigned long long)hash];
        } else if (scoutCount) {
            [self emit:[NSString stringWithFormat:@"x86 root: %d legacy libraries from SteamLinuxRuntime (scout): %s",
                                                  scoutCount, added]];
        }
    }
    NSError *problem = nil;
    if (![made writeToFile:[fresh stringByAppendingPathComponent:@".assembled"] atomically:NO
                      encoding:NSUTF8StringEncoding error:&problem] ||
        ![files moveItemAtPath:fresh toPath:dir error:&problem]) {
        [self emit:[NSString stringWithFormat:@"FAIL x86 root: %@", problem.localizedDescription]];
        return NO;
    }
    [self emit:[NSString stringWithFormat:@"x86 root: assembled %u files (%u copied, the rest cloned), %u links, "
                                          @"%u directories in %.1f s", counts.files, counts.copied, counts.links,
                                          counts.directories, -start.timeIntervalSinceNow]];
    return YES;
}

// Finds an installed Steam Unity game and returns its unmodified stock .x86_64 binary guest path, or nil if none.
- (NSString *)prepareUnityGame:(NSURL *)root {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *common = @"/home/deck/.local/share/Steam/steamapps/common";
    for (NSString *folder in [files contentsOfDirectoryAtPath:[root.path stringByAppendingString:common] error:nil]) {
        NSString *game = [root.path stringByAppendingFormat:@"%@/%@", common, folder];
        NSArray<NSString *> *entries = [files contentsOfDirectoryAtPath:game error:nil];
        if (![entries containsObject:@"UnityPlayer.so"]) continue;
        for (NSString *entry in entries)
            if ([entry hasSuffix:@".x86_64"] &&
                [entries containsObject:[entry.stringByDeletingPathExtension stringByAppendingString:@"_Data"]]) {
                [self emit:[NSString stringWithFormat:@"Unity game found (stock binary, no shims): %@/%@", folder, entry]];
                return [NSString stringWithFormat:@"%@/%@/%@", common, folder, entry];
            }
    }
    return nil;
}

// Runs one program under FEX and reports PASS when it ends with the expected wait status within `limit` seconds. Returns
// NO when it had to be killed: that kills FEXServer too, so it has to be started again.
- (BOOL)runFEX:(NSString *)name argv:(NSArray<NSString *> *)argv status:(int)expected root:(NSURL *)root
           env:(NSArray<NSString *> *)env limit:(int)limit {
    [self emit:[NSString stringWithFormat:@"FEX test %@ started", name]];
    __block BOOL killed = NO;
    dispatch_block_t watchdog = dispatch_block_create(0, ^{
        killed = YES;
        [self emit:[NSString stringWithFormat:@"FAIL FEX test: still running after %d s, killing it", limit]];
        pinguin_native_kill_all();
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, limit * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), watchdog);
    NSDate *start = NSDate.date;
    int status = [self run:argv root:root x18Raw:NO extraEnv:env];
    dispatch_block_cancel(watchdog);
    [self emit:[NSString stringWithFormat:@"%@ FEX test %@: status %d (expected %d) after %.1f s",
                                          status == expected ? @"PASS" : @"FAIL", name, status, expected,
                                          -start.timeIntervalSinceNow]];
    return !killed;
}

// Lists the GPUs the guest's Vulkan offers and has the first one fill a buffer (selftest/vkprobe.c).
- (void)runVulkanTestWithLine:(void (^)(NSString *))line done:(void (^)(void))done {
    _line = [line copy];
    void (^finished)(void) = [done copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeVulkanTest.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        self->_began = NSDate.date.timeIntervalSince1970;
        [self emitBuild];
        [self emit:@"Vulkan test started"];
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (root && [self registerHostGraphics]) {
            // The engine reads these from the app's own environment, once per launch.
            setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
            setenv("PINGUIN_NATIVE_TRACE_ERRORS", "1", 1);
            dispatch_block_t watchdog = dispatch_block_create(0, ^{
                [self emit:@"FAIL Vulkan: still running after 45 s, killing it"];
                [self dumpState];
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
                               dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ pinguin_native_kill_all(); });
            });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_SEC),
                           dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), watchdog);
            int status = [self run:@[@"/opt/pinguin/vk/vkprobe"] root:root x18Raw:NO
                          extraEnv:@[@"LD_LIBRARY_PATH=/opt/pinguin/vk"]];
            dispatch_block_cancel(watchdog);
            [self emit:[NSString stringWithFormat:@"%@ Vulkan: status %d", status ? @"FAIL" : @"PASS", status]];
            [self checkX86Vulkan:root];
        }
        [self emit:@"Vulkan test finished"];
        [self->_logFile closeFile];
        self->_logFile = nil;
        dispatch_async(dispatch_get_main_queue(), finished);
    });
}

- (NSArray<NSString *> *)fexEnvironment {
    return @[@"FEX_PORTABLE=1", @"FEX_SILENTLOG=0", @"FEX_OUTPUTLOG=stderr",
             [@"FEX_ROOTFS=" stringByAppendingString:FEXRootPath],
             // x86 keeps every store and load in order, and programs with threads rely on it. By default FEX keeps
             // that order for plain moves only; these extend it to vector moves and to rep movs/stos, which programs'
             // copies and other threads' reads rely on as well (Java's memory got corrupted at random without them).
             // Correct before fast, for every program. (LD_LIBRARY_PATH stays last for fexGraphicsEnvironment.)
             @"FEX_VECTORTSOENABLED=1", @"FEX_MEMCPYSETTSOENABLED=1",
             // Blocks of at most 100 x86 instructions instead of 5000 (whole functions). A program that writes next
             // to its own code (Java's compilers) makes FEX compile again what the write's page held: Minecraft made it
             // write 3 MiB of new code a second, filling its code memory in 40 s and freezing the game while compiling.
             // On the PC's Java test: 10x less code compiled again, 14% less throughput.
             @"FEX_MAXINST=100", @"FEX_DISABLEL2CACHE=1",
             [NSString stringWithFormat:@"LD_LIBRARY_PATH=%@/usr/lib", FEXDirectory]];
}

// FEX's host thunks use the ARM64 libraries. The x86 loader skips ARM64 files on its search path.
- (NSArray<NSString *> *)fexGraphicsEnvironment:(BOOL)glx settings:(PinguinBenchSettings)settings {
    NSMutableArray<NSString *> *env = [[self fexEnvironment] mutableCopy];
    [env removeLastObject];
    NSString *libraries = [NSString stringWithFormat:@"%@/usr/lib:/opt/pinguin/vk", FEXDirectory];
    if (glx) [env addObjectsFromArray:glx_environment(libraries, settings)];
    else [env addObject:[@"LD_LIBRARY_PATH=" stringByAppendingString:libraries]];
    [env addObjectsFromArray:@[
        // An x86 program that dies says where. FEX sets it for the x86 programs only (its Env option): ARM64
        // programs in the session, FEX among them, would each say they cannot preload it.
        X86CrashPreload,
        glx ? @"FEX_THUNKCONFIG=/opt/pinguin/x86/thunks-gl.json" : @"FEX_THUNKCONFIG=/opt/pinguin/x86/thunks.json",
        [NSString stringWithFormat:@"FEX_THUNKHOSTLIBS=%@/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks", FEXDirectory],
        [NSString stringWithFormat:@"FEX_THUNKGUESTLIBS=%@/usr/share/fex-emu/GuestThunks", FEXDirectory]]];
    return env;
}

- (NSArray<NSString *> *)fexVulkanEnvironment {
    return [self fexGraphicsEnvironment:NO settings:0];
}

// Sets up the folder Pinguin runs FEX from: the app's own FEX, FEXServer and thunk libraries (tools/fex/build-fex.sh),
// so no x86 program needs Steam's FEX-Emu. Steam's FEX-2607 compiles an x86 jump to itself (`jmp $`, which Java writes
// for a moment while it patches compiled code) into a host loop that never sees the rewrite, so Java threads hung at
// random; the app's build exits through its lookup there, and fixes two smaller races. Its thunks are built from the
// same source as Steam's (FEX-2607-76-g37265b1: the fork changed nothing in them).
- (BOOL)fexInstalled:(NSURL *)root {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *ours = [root.path stringByAppendingString:FEXDirectory];
    NSString *bin = [ours stringByAppendingString:@"/usr/bin"];
    if (![files createDirectoryAtPath:bin withIntermediateDirectories:YES attributes:nil error:nil]) {
        [self emit:@"FAIL FEX: could not create its folder"];
        return NO;
    }
    for (NSString *program in @[@"FEX", @"FEXServer"]) {
        NSString *from = [root.path stringByAppendingFormat:@"%@/%@", BundledFEXDirectory, program];
        NSString *to = [bin stringByAppendingPathComponent:program];
        [files removeItemAtPath:to error:nil];
        NSError *error = nil;
        if (![files copyItemAtPath:from toPath:to error:&error]) {
            [self emit:[NSString stringWithFormat:@"FAIL FEX: could not place %@: %@", program, error.localizedDescription]];
            return NO;
        }
    }
    // Relative, so they resolve the same inside the root and out of it: from FEXDirectory's usr up to the root.
    for (NSString *part in @[@"lib", @"share"]) {
        NSString *link = [ours stringByAppendingFormat:@"/usr/%@", part];
        NSString *target = [NSString stringWithFormat:@"../../../..%@/usr/%@", BundledFEXDirectory, part];
        if ([[files destinationOfSymbolicLinkAtPath:link error:nil] isEqualToString:target]) continue;
        [files removeItemAtPath:link error:nil];
        if (![files createSymbolicLinkAtPath:link withDestinationPath:target error:nil]) {
            [self emit:[NSString stringWithFormat:@"FAIL FEX: could not link %@", part]];
            return NO;
        }
    }
    return YES;
}

// Pinguin's own x86 root comes with the app (NativeExtras.tar): no download, nothing from Steam.
- (BOOL)x86RootPresent:(NSURL *)root {
    NSString *loader = [root.path stringByAppendingFormat:@"%@/lib64/ld-linux-x86-64.so.2", X86RootPath];
    if ([NSFileManager.defaultManager fileExistsAtPath:loader]) return YES;
    [self emit:@"FAIL x86 root: the app's x86 libraries are missing (tools/x86root/build-x86root.sh)"];
    return NO;
}

// The x86 root the x86 tests run with: Steam's runtime once Steam has installed it (prepareFEXRoot), and until then
// Pinguin's own, which holds the programs the tests run (X86ToolsPath), so they work as soon as the app is installed.
// nil when neither can be used, after saying why.
- (NSString *)testX86Root:(NSURL *)root {
    if ([self steamRuntimePlatform:root]) return [self prepareFEXRoot:root path:FEXRootPath] ? FEXRootPath : nil;
    if (![self x86RootPresent:root]) return nil;
    NSString *cube = [root.path stringByAppendingFormat:@"%@/bin/vkcube", X86ToolsPath];
    if (![NSFileManager.defaultManager fileExistsAtPath:cube]) {
        [self emit:@"FAIL x86 root: the app's x86 root has no test programs (tools/x86root/build-x86root.sh)"];
        return nil;
    }
    [self emit:@"x86 root: Steam's Linux runtime is not installed, using the app's own"];
    return X86RootPath;
}

// Where FEX's helper puts its socket; a stale one from an earlier run would be mistaken for a running helper.
- (NSString *)clearFEXServer:(NSURL *)root {
    NSString *server = [root.path stringByAppendingFormat:@"%@/usr/bin/fex-emu/Server", FEXDirectory];
    [NSFileManager.defaultManager removeItemAtPath:server error:nil];
    return [server stringByAppendingPathComponent:@"1000.FEXServer.Socket"];
}

// Starts the helper and waits for its socket.
- (void)startFEXServer:(NSURL *)root env:(NSArray<NSString *> *)env group:(dispatch_group_t)group {
    NSString *socket = [self clearFEXServer:root];
    NSString *server = [FEXDirectory stringByAppendingString:@"/usr/bin/FEXServer"];
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self run:@[server, @"-f", @"-p", @"86400"] root:root x18Raw:NO extraEnv:env];
    });
    NSDate *began = NSDate.date;
    while (![NSFileManager.defaultManager fileExistsAtPath:socket] && -began.timeIntervalSinceNow < 60)
        usleep(100 * 1000);
    [self emit:[NSString stringWithFormat:@"FEXServer ready after %.1f s", -began.timeIntervalSinceNow]];
}

// The PC's own vulkaninfo, through FEX's Vulkan thunk: it must see the GPU, without a window.
- (void)checkX86Vulkan:(NSURL *)root {
    if (![self fexInstalled:root]) {
        [self emit:@"x86 Vulkan not checked: FEX could not be set up"];
        return;
    }
    NSString *rootfs = [self testX86Root:root];
    if (!rootfs) return;
    BOOL own = [rootfs isEqualToString:X86RootPath];
    NSArray<NSString *> *env = own ? with_x86_tools([self fexVulkanEnvironment]) : [self fexVulkanEnvironment];
    NSString *vulkaninfo = own ? [X86ToolsPath stringByAppendingString:@"/bin/vulkaninfo"]
                               : [FEXRootPath stringByAppendingString:@"/usr/bin/vulkaninfo"];
    dispatch_group_t helper = dispatch_group_create();
    [self startFEXServer:root env:env group:helper];
    // Our own check first: it says how far it gets, which vulkaninfo, crashing, does not.
    if (![self runFEX:@"x86 vkprobe"
                 argv:@[[FEXDirectory stringByAppendingString:@"/usr/bin/FEX"], @"/opt/pinguin/x86vkprobe"]
               status:0 root:root env:env limit:45])
        [self startFEXServer:root env:env group:helper];
    [self runFEX:@"x86 vulkaninfo"
            argv:@[[FEXDirectory stringByAppendingString:@"/usr/bin/FEX"], vulkaninfo, @"--summary"]
          status:0 root:root env:env limit:45];
    // Ends by calling a function that is not there: the log must name the caller ("x86 crash" lines).
    [self runFEX:@"x86 crash report (crashes on purpose)"
            argv:@[[FEXDirectory stringByAppendingString:@"/usr/bin/FEX"], @"/opt/pinguin/x86nullcall"]
          status:139 root:root env:env limit:45];
    pinguin_native_kill_all();
    dispatch_group_wait(helper, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

// FEX connects to a helper, FEXServer, that it would start itself by forking without exec, which the layer cannot
// do; the test starts the helper first and runs FEX once the helper's socket exists.
- (void)runFEXTestWithLine:(void (^)(NSString *))line done:(void (^)(void))done {
    _line = [line copy];
    void (^finished)(void) = [done copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeFEXTest.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        self->_began = NSDate.date.timeIntervalSince1970;
        [self emitBuild];
        [self emit:@"FEX test started"];
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        NSString *bin = [FEXDirectory stringByAppendingString:@"/usr/bin"];
        if (root && ![self fexInstalled:root]) {
            [self emit:@"FAIL FEX test: FEX could not be set up"];
            root = nil;
        }
        if (root) {
            // The engine reads these from the app's own environment, once per launch.
            setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
            setenv("PINGUIN_NATIVE_TRACE_ERRORS", "1", 1);
            [self checkFaultSignals:root];
            char low[512];
            pinguin_probe_low_memory(low, sizeof(low));
            [self emit:@(low)];
            NSString *rootfs = [self testX86Root:root];
            BOOL libraries = rootfs != nil, own = [rootfs isEqualToString:X86RootPath];
            NSArray<NSString *> *env = own ? with_x86_tools([self fexEnvironment]) : [self fexEnvironment];
            dispatch_group_t helper = dispatch_group_create();
            // Also after a run that had to be killed, which takes the server with it.
            void (^startServer)(void) = ^{ [self startFEXServer:root env:env group:helper]; };
            startServer();
            NSString *emulator = [bin stringByAppendingString:@"/FEX"];
            BOOL alive = [self runFEX:@"1 (x86 without libraries)" argv:@[emulator, @"/opt/pinguin/x86hello"]
                               status:7 << 8 root:root env:env limit:120];
            // The rest are the root's own programs, or ours using its libraries: {name, wait status, arguments}. In the
            // app's root they are in the tests' folder, where bash then looks for uname too.
            NSString *programs = own ? [X86ToolsPath stringByAppendingString:@"/bin/"]
                                     : [FEXRootPath stringByAppendingString:@"/usr/bin/"];
            NSString *search = own ? [NSString stringWithFormat:@"PATH=%@/bin:$PATH; ", X86ToolsPath] : @"";
            NSString *shell = [programs stringByAppendingString:@"bash"];
            NSArray<NSArray *> *runs = @[
                @[@"2 (the PC's own uname)", @0, @[[programs stringByAppendingString:@"uname"], @"-sm"]],
                @[@"3 (x86 with libraries and a thread)", @(7 << 8), @[@"/opt/pinguin/x86dyn"]],
                @[@"4 (the PC's bash)", @(7 << 8), @[shell, @"-c",
                    @"echo \"x86 bash $BASH_VERSION on $MACHTYPE\"; [[ $MACHTYPE == x86_64* ]] && exit 7"]],
                @[@"5 (a program started by the PC's bash)", @(7 << 8), @[shell, @"-c", [search stringByAppendingString:
                    @"m=$(uname -m); echo \"uname started by x86 bash says $m\"; [ \"$m\" = x86_64 ] && exit 7"]]],
                @[@"6 (the PC's OpenSSL, with its large libraries)", @0, @[[programs stringByAppendingString:@"openssl"], @"version"]],
                @[@"7 (x86 asking for low memory, MAP_32BIT jit+smc)", @(7 << 8), @[@"/opt/pinguin/x86map32"]],
                @[@"7b (non-PIE x86-64 ET_EXEC at 0x400000)", @(7 << 8), @[@"/opt/pinguin/x86nonpie"]],
                @[@"7c (the PC's non-PIE Python)", @0, @[[programs stringByAppendingString:@"python3"], @"-c",
                    @"import sys; print('x86 python', sys.version.split()[0], hex(id(sys)))"]],
            ];
            if (!libraries) [self emit:@"FEX tests 2-8 skipped: no x86 root"];
            for (NSArray *one in runs) {
                if (!libraries) break;
                if (!alive) startServer();
                alive = [self runFEX:one[0] argv:[@[emulator] arrayByAddingObjectsFromArray:one[2]]
                              status:[one[1] intValue] root:root env:env limit:120];
            }
            // The Unity game runs with Steam's runtime, which Steam installs with its first game.
            NSString *game = libraries && !own ? [self prepareUnityGame:root] : nil;
            if (libraries && !game)
                [self emit:own ? @"FEX test 8 skipped: no Unity game installed (it needs Steam's Linux runtime)"
                               : @"FEX test 8 skipped: no Unity game installed"];
            if (game) {
                if (!alive) startServer();
                // Without a display, the engine and its C# runtime still start. Still running after the time limit
                // means it started: the game then waits in its menu. Activity every 10 s and two dumps of what each
                // thread waits for tell a slow start from a stuck one: waiting longer told nothing more.
                [self startStatsFollowing:nil];
                __block BOOL running = YES;
                for (NSNumber *after in @[@20, @40])
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, after.intValue * NSEC_PER_SEC),
                                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                                       if (!running) return;
                                       [self emit:[NSString stringWithFormat:@"dump at %@ s", after]];
                                       [self dumpState];
                                   });
                [self runFEX:@"8 (stock Unity game without graphics or shims; stopped at the time limit if it runs)"
                        argv:@[emulator, game, @"-batchmode", @"-nographics", @"-logFile", @"-"] status:0 root:root
                         env:env limit:45];
                running = NO;
                if (self->_stats) { dispatch_source_cancel(self->_stats); self->_stats = nil; }
                atomic_store(&report_began_ns, 0);
            }
            pinguin_native_kill_all();
            dispatch_group_wait(helper, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
        }
        [self emit:@"FEX test finished"];
        [self->_logFile closeFile];
        self->_logFile = nil;
        dispatch_async(dispatch_get_main_queue(), finished);
    });
}

// Ends the session: every guest process gets SIGKILL until none runs (clients a session starts later are skipped).
- (void)stopWithDone:(void (^)(void))done {
    _generation++;
    pinguin_gamepad_release();
    pinguin_native_set_x86_interp(NULL);
    pinguin_native_clear_exec_redirects();
    pinguin_jit_trace_compiler(false);
    pinguin_vk_set_pass_options(0, 0);
    if (_stats) { dispatch_source_cancel(_stats); _stats = nil; }
    atomic_store(&report_began_ns, 0);
    if (_steamWatch) {
        dispatch_source_cancel(_steamWatch);
        _steamWatch = nil;
        [self setSteamSignedIn:NO state:@"the session stopped"];
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDate *start = NSDate.date;
        // SIGQUIT first: Java answers it with every thread's stack in the log, which shows what a slow program does.
        // Programs that do not handle it end on it.
        if (self->_running > 0) {
            pinguin_native_signal_all(3);
            for (int waited = 0; waited < 30 && self->_running > 0; waited++) usleep(100 * 1000);
        }
        while (self->_running > 0 && -start.timeIntervalSinceNow < 30) {
            pinguin_native_kill_all();
            usleep(200 * 1000);
        }
        if (self->_running) {
            [self emit:@"FAIL stop: guest processes still running after 30 s"];
        } else {
            NSMutableString *status = [NSMutableString stringWithFormat:@"session stopped after %.1f s", -start.timeIntervalSinceNow];
            task_vm_info_data_t vm;
            mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
            if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) == KERN_SUCCESS)
                [status appendFormat:@", footprint %llu MiB, internal %llu MiB, compressed %llu MiB, Metal allocations %llu MiB",
                                     vm.phys_footprint >> 20, vm.internal >> 20, vm.compressed >> 20,
                                     (unsigned long long)(MTLCreateSystemDefaultDevice().currentAllocatedSize >> 20)];
            [self emit:status];
            pinguin_native_memory_report();
        }
        self->_geometry = nil;
        pinguin_profile_set_pc_sampling(true);
        dispatch_async(dispatch_get_main_queue(), done);
    });
}

// Wraps a KosmicKrisp MTLHeap slice (VK_EXT_external_memory_metal) as a retained id<MTLTexture> matching
// KosmicKrisp's kk_image_layout_init descriptor so Screen can present directly from the GPU without X11 readback.
static void *make_metal_heap_texture(void *mtl_heap, uint64_t offset, uint32_t width, uint32_t height,
                                     uint32_t vk_format, uint32_t vk_usage, uint32_t vk_flags) {
    @autoreleasepool {
        id<MTLHeap> heap = (__bridge id<MTLHeap>)mtl_heap;
        if (!heap || !width || !height) return NULL;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType2D;
        desc.pixelFormat = vk_format == 50 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm;
        desc.width = width;
        desc.height = height;
        desc.depth = 1;
        desc.mipmapLevelCount = 1;
        desc.sampleCount = 1;
        desc.arrayLength = 1;
        desc.allowGPUOptimizedContents = !(vk_usage & (1u << 19)) && !(vk_flags & 0x80u);
        MTLTextureUsage usage = MTLTextureUsageUnknown;
        if (vk_usage & 0x0au) usage |= MTLTextureUsageShaderWrite;
        if (vk_usage & 0x8du) usage |= MTLTextureUsageShaderRead;
        if (vk_usage & 0x32u) usage |= MTLTextureUsageRenderTarget;
        if (vk_flags & 0x08u) usage |= MTLTextureUsagePixelFormatView;
        desc.usage = usage;
        desc.resourceOptions = heap.resourceOptions;
        id<MTLTexture> tex = [heap newTextureWithDescriptor:desc offset:(NSUInteger)offset];
        return tex ? (__bridge_retained void *)tex : NULL;
    }
}

static void release_metal_heap_texture(void *mtl_texture) {
    if (mtl_texture) CFRelease(mtl_texture);
}

// Serves the guest libEGL/libGLESv2 in /opt/pinguin/gl with the bundled ANGLE, and the guest libvulkan in
// /opt/pinguin/vk with KosmicKrisp (Mesa's Vulkan 1.4 Metal 4 ICD). Returns NO without ANGLE.
- (BOOL)registerHostGraphics {
    static void *egl, *gles, *kosmickrisp;
    static const pinguin_native_hostcall *glTable;
    static size_t glCount;
    static BOOL vulkanRegistered;
    pinguin_native_set_fast_hostcall_timing(!(self.benchSettings & PinguinBenchLightCounters));
    NSString *frameworks = NSBundle.mainBundle.privateFrameworksPath;
    if (!egl || !gles) {
        egl = dlopen([frameworks stringByAppendingPathComponent:@"EGL.framework/EGL"].fileSystemRepresentation, RTLD_NOW);
        gles = dlopen([frameworks stringByAppendingPathComponent:@"GLESv2.framework/GLESv2"].fileSystemRepresentation,
                      RTLD_NOW);
        if (!egl || !gles) {
            [self emit:[NSString stringWithFormat:@"FAIL gl: cannot open ANGLE (%s)", dlerror()]];
            return NO;
        }
        glTable = pinguin_gl_host_table(egl, gles, &glCount);
        pinguin_vk_set_metal_heap_bridge(make_metal_heap_texture, release_metal_heap_texture);
    }
    if (vulkanRegistered) return YES;
    if (!kosmickrisp) {
        kosmickrisp = dlopen(
            [frameworks stringByAppendingPathComponent:@"vulkan_kosmickrisp.framework/vulkan_kosmickrisp"]
                .fileSystemRepresentation,
            RTLD_NOW);
        if (!kosmickrisp)
            [self emit:[NSString stringWithFormat:@"FAIL vulkan: cannot open KosmicKrisp (%s)", dlerror()]];
    }
    size_t count = glCount;
    const pinguin_native_hostcall *table = kosmickrisp ? pinguin_vk_host_table(kosmickrisp, glTable, glCount, &count) : glTable;
    pinguin_native_set_hostcalls(table, count);
    if (kosmickrisp) {
        pinguin_native_set_fast_hostcalls(pinguin_vk_fast_hostcalls(), count);
        [self emit:@"vulkan driver: kosmickrisp"];
        vulkanRegistered = YES;
    }
    return YES;
}

// NativeSession.log becomes NativeSession.1.log, and so on up to .3.
- (void)keepEarlierLogs:(NSURL *)log {
    NSFileManager *files = NSFileManager.defaultManager;
    NSURL *base = log.URLByDeletingPathExtension;
    for (int i = 3; i >= 1; i--) {
        NSURL *to = [base URLByAppendingPathExtension:[NSString stringWithFormat:@"%d.log", i]];
        NSURL *from = i == 1 ? log : [base URLByAppendingPathExtension:[NSString stringWithFormat:@"%d.log", i - 1]];
        if (![files fileExistsAtPath:from.path]) continue;
        [files removeItemAtURL:to error:NULL];
        [files moveItemAtURL:from toURL:to error:NULL];
    }
}

// Starts the X server, connects the display, then runs each client in order (DISPLAY=:0 plus `env`).
- (void)startX11Clients:(NSArray<NSArray<NSString *> *> *)clients env:(NSArray<NSString *> *)env gl:(BOOL)gl
                   line:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startX11Clients:clients together:NO env:env gl:gl prepare:nil line:line attach:attach];
}

// Xtigervnc's RandR modes are all 60 Hz, so a program that times its frames by the monitor's refresh rate (RandR, or
// SDL's display mode) drew 60 a second on a 120 Hz screen. Add a mode of the X screen's size at the screen's highest
// rate and select it, as the X server of a Linux machine with that monitor reports it.
- (void)setScreenRefresh:(NSURL *)root {
    NSArray<NSString *> *size = [(self->_geometry ?: screen_geometry()) componentsSeparatedByString:@"x"];
    long w = size.count == 2 ? size[0].integerValue : 0, h = size.count == 2 ? size[1].integerValue : 0, hz = display_hz;
    NSString *skip = w <= 0 || h <= 0 ? @"no screen size"
                   : hz <= 60 ? [NSString stringWithFormat:@"the display gives %ld Hz", hz]
                   : ![NSFileManager.defaultManager fileExistsAtPath:[root.path stringByAppendingPathComponent:@"usr/bin/xrandr"]]
                   ? @"no /usr/bin/xrandr in the guest root" : nil;
    if (skip) {
        [self emit:[NSString stringWithFormat:@"X screen: left at Xtigervnc's 60 Hz (%@)", skip]];
        return;
    }
    long htotal = w + 160, vtotal = h + MAX(10L, h * 6 / 100);
    NSString *mode = [NSString stringWithFormat:@"%ldx%ld_%ld", w, h, hz];
    // Xtigervnc names its one output VNC-0.
    NSString *script = [NSString stringWithFormat:
        @"xrandr --newmode %@ %.3f %ld %ld %ld %ld %ld %ld %ld %ld -hsync +vsync && "
        @"xrandr --addmode VNC-0 %@ && xrandr --output VNC-0 --mode %@",
        mode, (double)htotal * vtotal * hz / 1e6, w, w + 48, w + 80, htotal, h, h + 3, h + 8, vtotal, mode, mode];
    int status = [self run:@[@"/bin/sh", @"-c", script] root:root x18Raw:NO extraEnv:@[@"DISPLAY=:0"]];
    [self emit:[NSString stringWithFormat:@"X screen: %@ (%ld Hz) %@", mode, hz,
                                          status == 0 ? @"selected" : [NSString stringWithFormat:@"not set, status %d", status]]];
}

// Every session has a window manager first, as a Linux desktop does: without one X gives the keyboard to no window,
// and programs that wait for it (LWJGL, SDL) believe they are in the background (Minecraft opened its pause menu by
// itself). matchbox shows each window full screen; a session may start its own as the first client. The clients
// begin 1.5 s later. `together`: the first client starts alone, the others 1.5 s after it and side by side; otherwise
// each client runs after the previous one exits. `prepare`, if any, gets the root first and may refuse.
- (void)startX11Clients:(NSArray<NSArray<NSString *> *> *)clients together:(BOOL)together env:(NSArray<NSString *> *)env
                     gl:(BOOL)gl prepare:(BOOL (^)(NSURL *root))prepare line:(void (^)(NSString *))line
                 attach:(void (^)(int))attach {
    [self startX11Clients:clients together:together env:env gl:gl prepare:prepare line:line attach:attach clientExit:nil];
}

- (void)startX11Clients:(NSArray<NSArray<NSString *> *> *)clients together:(BOOL)together env:(NSArray<NSString *> *)env
                     gl:(BOOL)gl prepare:(BOOL (^)(NSURL *root))prepare line:(void (^)(NSString *))line
                 attach:(void (^)(int))attach clientExit:(void (^)(int))clientExit {
    _line = [line copy];
    unsigned session = _generation;  // a stop bumps it: this session then starts nothing more
    pinguin_audio_start();
    pinguin_gamepad_start();
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeSession.log"];
        [self keepEarlierLogs:logURL];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        self->_began = NSDate.date.timeIntervalSince1970;
        [self emitBuild];
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (!root || (gl && ![self registerHostGraphics]) || (prepare && !prepare(root))) return;
        [self writeResolver:root];
        if (self->_generation != session) return;  // stopped while the root was being prepared
        for (NSString *stale in @[@"tmp/screen", @"tmp/.X0-lock", @"tmp/.X11-unix/X0"])
            [NSFileManager.defaultManager removeItemAtPath:[root.path stringByAppendingPathComponent:stale] error:NULL];
        [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:@"tmp/.X11-unix"]
                                withIntermediateDirectories:YES attributes:nil error:NULL];
        // XDG_RUNTIME_DIR (the base environment): its owner's alone, as programs check.
        [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:@"run/user/1000"]
                                withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions: @0700} error:NULL];
        [self emit:@"starting the X server"];
        // A Steam session with steamClientDirectory or steamClientDirectory32 names the X server in ~/.steam/steam.pid
        // while it runs: Steamworks reads the file to find a running client.
        BOOL hasSteamStandIn = self.steamClientDirectory.length || self.steamClientDirectory32.length;
        NSString *steamPid = self->_steamClientless && self->_steamSession == session && hasSteamStandIn
                             ? [root.path stringByAppendingPathComponent:@"home/deck/.steam/steam.pid"] : nil;
        NSMutableData *serverPid = [NSMutableData dataWithLength:sizeof(int)];
        // The server's GLX configs come from Mesa's dril shim. The bundled Mesa's has multisampled ones
        // (tools/mesa/patches/0013), which Ubuntu's leaves out without a GPU: SDL then found no visual for a game
        // that asks for multisampling.
        NSString *bundledDRI = @"/opt/pinguin/mesa/lib/dri";
        NSArray<NSString *> *serverEnv =
            [NSFileManager.defaultManager fileExistsAtPath:[root.path stringByAppendingFormat:@"%@/swrast_dri.so", bundledDRI]]
            ? @[[@"LIBGL_DRIVERS_PATH=" stringByAppendingString:bundledDRI]] : @[];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (self->_generation != session) return;  // stopped while the root was being prepared
            int status = [self run:@[@"/opt/pinguin/Xtigervnc", @":0", @"-geometry", self->_geometry ?: screen_geometry(), @"-depth", @"24",
                                     @"-fp", @"built-ins", @"-SecurityTypes", @"None", @"-rfbport", @"-1",
                                     @"-rfbunixpath", @"/tmp/screen", @"-nolisten", @"tcp", @"-AlwaysShared",
                                     @"-nocursor", @"-desktop", @"Pinguin"]
                              root:root x18Raw:NO extraEnv:serverEnv directory:@"/home/deck" pid:(int *)serverPid.mutableBytes];
            if (steamPid) [NSFileManager.defaultManager removeItemAtPath:steamPid error:NULL];
            [self emit:[NSString stringWithFormat:@"X server exited with status %d", status]];
        });
        int fd = -1;
        for (int attempt = 0; attempt < 600 && fd < 0; attempt++) {
            fd = pinguin_native_connect_unix("/tmp/screen");
            if (fd < 0) usleep(100 * 1000);
        }
        if (fd < 0) { [self emit:@"FAIL display: the X server did not open its RFB socket"]; return; }
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
        [self emit:@"display connected"];
        int pid = __atomic_load_n((int *)serverPid.mutableBytes, __ATOMIC_ACQUIRE);
        if (steamPid && pid > 0 && self->_generation == session) {
            [[NSString stringWithFormat:@"%d\n", pid] writeToFile:steamPid atomically:YES encoding:NSUTF8StringEncoding
                                                             error:NULL];
            NSMutableArray<NSString *> *sdks = [NSMutableArray array];
            if (self.steamClientDirectory.length)
                [sdks addObject:[@"sdk64 at " stringByAppendingString:self.steamClientDirectory]];
            if (self.steamClientDirectory32.length)
                [sdks addObject:[@"sdk32 at " stringByAppendingString:self.steamClientDirectory32]];
            [self emit:[NSString stringWithFormat:@"Steam client stand-in: guest pid %d, %@", pid,
                                                  [sdks componentsJoinedByString:@", "]]];
        }
        int x11 = -1;
        for (int attempt = 0; attempt < 600 && x11 < 0; attempt++) {
            x11 = pinguin_native_connect_unix("/tmp/.X11-unix/X0");
            if (x11 < 0) usleep(100 * 1000);
        }
        if (x11 >= 0) close(x11);
        if (x11 >= 0) [self setScreenRefresh:root];
        // Keyboard and mouse input by XTEST, for a controller standing in for them (Gamepad.m).
        if (x11 >= 0) {
            if (pinguin_native_x11_input_open("/tmp/.X11-unix/X0") != 0)
                [self emit:@"controller as keyboard and mouse: the X server did not answer"];
            else
                pinguin_gamepad_session_opened();
            [self watchWindows:session];
        }
        if (self->_generation != session) { close(fd); return; }
        dispatch_async(dispatch_get_main_queue(), ^{ attach(fd); });
        NSArray<NSString *> *clientEnv = [x11_client_environment() arrayByAddingObjectsFromArray:env];
        unsigned generation = session;
        int (^runClient)(NSArray<NSString *> *) = ^int(NSArray<NSString *> *client) {
            if (self->_generation != generation) return -1;  // stopped before this client started
            // Steam's client exits with 42 to be started again (after its updater installed files), which Valve's
            // steam.sh launcher does; the session starts the client directly, so it restarts it here.
            for (int restarts = 0;; restarts++) {
                [self emit:[@"running " stringByAppendingString:[client componentsJoinedByString:@" "]]];
                int status = [self run:client root:root x18Raw:NO extraEnv:clientEnv];
                [self emit:[NSString stringWithFormat:@"%@ exited with status %d", client.firstObject.lastPathComponent,
                                                      status]];
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 42 || restarts == 5 || self->_generation != generation)
                    return status;
            }
        };
        NSArray<NSString *> *manager = @[@"/usr/bin/matchbox-window-manager", @"-use_titlebar", @"no"];
        NSArray<NSArray<NSString *> *> *programs = [clients copy];
        if (programs.count && [programs.firstObject.firstObject hasSuffix:@"/matchbox-window-manager"]) {
            manager = programs.firstObject;
            programs = [programs subarrayWithRange:NSMakeRange(1, programs.count - 1)];
        }
        dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_async(queue, ^{ runClient(manager); });
        int64_t second = NSEC_PER_SEC;
        if (together) {
            for (NSUInteger i = 0; i < programs.count; i++) {
                NSArray<NSString *> *client = programs[i];
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, i ? 3 * second : 3 * second / 2), queue, ^{
                    int status = runClient(client);
                    if (clientExit && programs.count == 1) clientExit(status);
                });
            }
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * second / 2), queue, ^{
            for (NSArray<NSString *> *client in programs) runClient(client);
        });
    });
}

- (BOOL)hasRunningGuests { return _running > 0; }

// Logs each window title the window manager lists when it appears ("window: Steam"), stamped like every line, so the
// log says when a program's window came up. Looks once a second until the session stops.
- (void)watchWindows:(unsigned)session {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSSet<NSString *> *shown = [NSSet set];
        char titles[4096];
        while (self->_generation == session) {
            int fd = pinguin_native_connect_unix("/tmp/.X11-unix/X0");
            int count = fd >= 0 ? pinguin_native_x11_window_titles(fd, titles, sizeof(titles)) : -1;
            if (fd >= 0) close(fd);
            if (count >= 0) {
                NSString *text = [[NSString alloc] initWithBytes:titles length:strlen(titles)
                                                        encoding:NSUTF8StringEncoding]
                    ?: [[NSString alloc] initWithCString:titles encoding:NSISOLatin1StringEncoding];
                NSMutableSet<NSString *> *now = [NSMutableSet set];
                for (NSString *title in [text componentsSeparatedByString:@"\n"])
                    if (title.length) [now addObject:title];
                for (NSString *title in now) {
                    if ([shown containsObject:title]) continue;
                    [self emit:[@"window: " stringByAppendingString:title]];
                    @synchronized (self) {
                        if (self->_lastGame && !self->_lastGameWindow) self->_lastGameWindow = title;
                    }
                }
                shown = now;
            }
            sleep(1);
        }
    });
}

- (void)startMinesWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startX11Clients:@[@[@"/opt/pinguin/xdemineur", @"-geometry", @"24x14+135+50", @"-m", @"45"]] env:@[]
                       gl:NO line:line attach:attach];
}

- (void)startDesktopWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    // matchbox shows one window at a time, full screen; its title bar menu switches between them.
    [self startX11Clients:@[@[@"/usr/bin/matchbox-window-manager", @"-use_titlebar", @"yes"],
                            @[@"/usr/bin/xsetroot", @"-solid", @"#24303c"],
                            @[@"/opt/pinguin/xdemineur", @"-m", @"45"],
                            @[@"/opt/pinguin/es2gears_x11"],
                            @[@"/usr/bin/xmessage", @"-center", @"Pinguin desktop: switch windows from the title bar."]]
                 together:YES env:@[@"LD_LIBRARY_PATH=/opt/pinguin/gl"] gl:YES prepare:nil line:line attach:attach];
}

// The guest resolves names with the servers iOS uses now (Wi-Fi, cellular or a VPN), public ones as a fallback, and
// keeps the device's time zone.
- (void)writeResolver:(NSURL *)root {
    NSMutableString *text = [NSMutableString stringWithString:@"# written by Pinguin from the iOS resolver\n"];
    struct __res_state state;
    if (res_ninit(&state) == 0) {
        union res_sockaddr_union servers[8];
        int n = res_getservers(&state, servers, 8);
        for (int i = 0; i < n; i++) {
            char address[INET6_ADDRSTRLEN] = "";
            if (servers[i].sin.sin_family == AF_INET) inet_ntop(AF_INET, &servers[i].sin.sin_addr, address, sizeof(address));
            else if (servers[i].sin6.sin6_family == AF_INET6)
                inet_ntop(AF_INET6, &servers[i].sin6.sin6_addr, address, sizeof(address));
            if (*address) [text appendFormat:@"nameserver %s\n", address];
        }
        res_ndestroy(&state);
    }
    [text appendString:@"nameserver 1.1.1.1\nnameserver 8.8.8.8\n"];
    [text writeToURL:[root URLByAppendingPathComponent:@"etc/resolv.conf"] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    // The device's time zone, as glibc reads it: iOS keeps the same TZif data. Without the file a program runs in UTC,
    // and some look for it again and again (Unity: 37 times a second).
    NSData *zone = NSTimeZone.localTimeZone.data;
    if (zone.length > 4 && !memcmp(zone.bytes, "TZif", 4))
        [zone writeToURL:[root URLByAppendingPathComponent:@"etc/localtime"] atomically:YES];
}

- (NSURL *)steamDirectory:(NSURL *)root {
    return [root URLByAppendingPathComponent:@"home/deck/.local/share/Steam" isDirectory:YES];
}

- (void)installSteamWithLine:(void (^)(NSString *))line done:(void (^)(NSString *))done {
    _line = [line copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"SteamInstall.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        self->_began = NSDate.date.timeIntervalSince1970;
        [self emitBuild];
        NSURL *root = [self preparedRoot];
        if (!root) { dispatch_async(dispatch_get_main_queue(), ^{ done(@"no Linux root"); }); return; }
        NSURL *steam = [self steamDirectory:root];
        [NSFileManager.defaultManager createDirectoryAtURL:steam withIntermediateDirectories:YES attributes:nil error:NULL];
        // Steam's scripts reach the install through ~/.steam.
        NSString *dot = [root.path stringByAppendingPathComponent:@"home/deck/.steam"];
        [NSFileManager.defaultManager createDirectoryAtPath:dot withIntermediateDirectories:YES attributes:nil error:NULL];
        for (NSString *name in @[@"steam", @"root"])
            [NSFileManager.defaultManager createSymbolicLinkAtPath:[dot stringByAppendingPathComponent:name]
                                               withDestinationPath:@"/home/deck/.local/share/Steam" error:NULL];
        SteamInstaller *installer = [[SteamInstaller alloc] initWithSteamDirectory:steam];
        dispatch_semaphore_t finished = dispatch_semaphore_create(0);
        __block NSString *error = nil;
        [installer installWithLine:^(NSString *text) { [self emit:text]; } done:^(NSString *e) {
            error = e;
            dispatch_semaphore_signal(finished);
        }];
        dispatch_semaphore_wait(finished, DISPATCH_TIME_FOREVER);
        [self emit:error ? [@"FAIL steam install: " stringByAppendingString:error] : @"steam install finished"];
        dispatch_async(dispatch_get_main_queue(), ^{ done(error); });
    });
}

- (BOOL)steamInstalled {
    NSURL *root = [[self supportDirectory] URLByAppendingPathComponent:@"NativeRoot" isDirectory:YES];
    return [[[SteamInstaller alloc] initWithSteamDirectory:[self steamDirectory:root]] installedVersion] != nil;
}

static void report_at(const char *step) {
    atomic_store(&report_step, step);
    if (!step) atomic_store(&report_ended_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

// A report that has not finished 20 s after it began is stuck, and whatever it waits for most likely holds the
// game too (build 267: the reports, the game's own lines and its menu all stopped at once). Once per stuck report,
// logs the step it is in and every host thread's stack. A thread of its own: a stuck GCD queue cannot hold it up.
static void *report_watchdog(void *unused) {
    (void)unused;
    uint64_t told = 0;
    for (;;) {
        sleep(5);
        uint64_t began = atomic_load(&report_began_ns), ended = atomic_load(&report_ended_ns);
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        // Stuck in a step, or no longer run at all (its queue held up): the timer fires every 2 s.
        bool in_step = began && ended < began && now - began >= 20 * NSEC_PER_SEC;
        bool not_run = began && ended >= began && now - ended >= 30 * NSEC_PER_SEC;
        if (!(in_step || not_run) || told == began) continue;
        told = began;
        @autoreleasepool {
            PinguinEngine *engine = report_engine;
            [engine reportStuckFor:(double)(now - (in_step ? began : ended)) / 1e9
                                in:in_step ? atomic_load(&report_step) : NULL];
        }
    }
    return NULL;
}

struct stuck_log { int fd; double began; };

// Written straight to the session log's file: the lock emit takes, and the program's log pipe, may be what is held.
static void stuck_line(const char *text, void *arg) {
    const struct stuck_log *to = arg;
    char line[1100];
    int n = snprintf(line, sizeof(line), "PINGUIN [%.1f] %s\n",
                     to->began ? NSDate.date.timeIntervalSince1970 - to->began : 0.0, text);
    if (n > (int)sizeof(line) - 1) {
        n = (int)sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    ssize_t ignored = write(to->fd, line, (size_t)n);
    (void)ignored;
}

static void *dump_guest_threads(void *unused) {
    (void)unused;
    pinguin_native_dump();  // each guest thread and the system call it is in, through the program's log
    return NULL;
}

- (void)reportStuckFor:(double)seconds in:(const char *)step {
    struct stuck_log to = {_logFile ? _logFile.fileDescriptor : STDERR_FILENO, _began};
    char head[200];
    if (step)
        snprintf(head, sizeof(head), "stuck: the 10 s report has not finished after %.0f s, in %s; host threads:",
                 seconds, step);
    else
        snprintf(head, sizeof(head), "stuck: no 10 s report has run for %.0f s; host threads:", seconds);
    stuck_line(head, &to);
    void (^sink)(NSString *) = _line;
    NSString *said = [self stamped:@(head)];
    dispatch_async(dispatch_get_main_queue(), ^{ if (sink) sink(said); });
    pinguin_host_dump_threads(stuck_line, &to);
    // Last, on a thread of its own: it writes through the program's log, which may be full.
    pthread_t guest;
    if (!pthread_create(&guest, NULL, dump_guest_threads, NULL)) pthread_detach(guest);
}

// Every 10 s: the app's memory footprint (iOS ends apps over it without a log) and translator activity.
// Every 10 s: how busy the guest is (syscalls and translated blocks per second, so a still screen is not mistaken
// for a hang), the app's memory footprint (iOS ends apps over it without a log) and translator resets. With a
// `follow` file (Steam's bootstrap_log.txt), its new lines are copied into the log as they appear.
- (void)startStatsFollowing:(NSString *)follow {
    BOOL drawCounters = !(self.benchSettings & PinguinBenchLightCounters);
    if (_stats) return;
    __block uint64_t last_syscalls = pinguin_stats.syscall_exits, last_blocks = pinguin_stats.blocks_translated;
    __block uint64_t last_pages = pinguin_stats.pages_invalidated, last_dropped = pinguin_stats.blocks_invalidated;
    __block uint64_t last_translate = pinguin_stats.translate_ns, last_cpu = 0, last_lookups = pinguin_stats.lookup_exits;
    __block uint64_t last_wait = pinguin_stats.lock_wait_ns, last_emit = pinguin_stats.emit_ns, last_watch = pinguin_stats.watch_ns;
    __block uint64_t last_faults = pinguin_stats.write_faults, last_fault_ns = pinguin_stats.write_fault_ns;
    __block uint64_t last_remade = pinguin_stats.remade;
    __block uint64_t last_ic_lines = pinguin_stats.ic_lines, last_ic_blocks = pinguin_stats.ic_blocks;
    __block uint64_t last_smc = pinguin_stats.smc_faults, last_smc_near = pinguin_stats.smc_neighbour_faults;
    __block uint64_t last_in_place = pinguin_stats.smc_in_place, last_exceptions = pinguin_stats.exceptions;
    __block uint64_t last_exception_ns = pinguin_stats.exception_ns, last_returns = pinguin_stats.fault_returns;
    __block uint64_t last_return_ns = pinguin_stats.fault_return_ns;
    __block uint64_t last_return_futex_ns = pinguin_stats.fault_return_futex_ns;
    __block uint64_t last_return_syscall_ns = pinguin_stats.fault_return_syscall_ns;
    __block uint64_t last_return_syscalls = pinguin_stats.fault_return_syscalls;
    __block BOOL dumped = NO;
    struct rusage first;
    if (!getrusage(RUSAGE_SELF, &first))
        last_cpu = ((uint64_t)first.ru_utime.tv_sec + (uint64_t)first.ru_stime.tv_sec) * 1000000000u +
                   ((uint64_t)first.ru_utime.tv_usec + (uint64_t)first.ru_stime.tv_usec) * 1000u;
    __block unsigned long long followed = 0;
    __block BOOL started = NO;
    _stats = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(_stats, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
    __block unsigned tick = 0;
    report_engine = self;
    static dispatch_once_t watching;
    dispatch_once(&watching, ^{
        pthread_t watchdog;
        if (!pthread_create(&watchdog, NULL, report_watchdog, NULL)) pthread_detach(watchdog);
    });
    dispatch_source_set_event_handler(_stats, ^{
        atomic_store(&report_began_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        report_at("following Steam's log");
        if (follow) {
            NSFileHandle *file = [NSFileHandle fileHandleForReadingAtPath:follow];
            unsigned long long size = [file seekToEndOfFile];
            if (!started) { followed = size; started = YES; }  // only what this run writes
            if (size < followed) followed = 0;                  // the file was started over
            if (size > followed) {
                [file seekToFileOffset:followed];
                NSData *data = [file readDataOfLength:(NSUInteger)MIN(size - followed, 64 * 1024)];
                followed += data.length;
                NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
                for (NSString *entry in [text componentsSeparatedByString:@"\n"])
                    if (entry.length && ![entry containsString:@"Set percent complete"])
                        [self emit:[@"steam: " stringByAppendingString:entry]];
            }
            [file closeFile];
        }
        if (++tick % 5) { report_at(NULL); return; }
        report_at("footprint");
        task_vm_info_data_t info;
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        long long footprint = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS ?
            (long long)info.phys_footprint : -1;
        // Where the memory is, every minute, and as soon as the footprint has grown 512 MB since the last report: a
        // game that loads fast can use the phone's memory up between two minutes, and iOS ends the app without a word.
        static long long reported_footprint;
        if (footprint > 0 && footprint < reported_footprint) reported_footprint = footprint;  // freed, or a new session
        if (tick % 30 == 0 || (footprint > 0 && footprint - reported_footprint >= 512LL << 20)) {
            report_at("memory report");
            pinguin_native_memory_report();
            if (footprint > 0) reported_footprint = footprint;
        }
        report_at("cpu");
        uint64_t syscalls = pinguin_stats.syscall_exits, blocks = pinguin_stats.blocks_translated;
        uint64_t pages = pinguin_stats.pages_invalidated, dropped = pinguin_stats.blocks_invalidated;
        // CPU time of the whole app (all cores) against the time spent translating: whether the translator or
        // the translated code itself is what keeps the phone busy.
        uint64_t translate = pinguin_stats.translate_ns, cpu = last_cpu;
        struct rusage use;
        if (!getrusage(RUSAGE_SELF, &use))
            cpu = ((uint64_t)use.ru_utime.tv_sec + (uint64_t)use.ru_stime.tv_sec) * 1000000000u +
                  ((uint64_t)use.ru_utime.tv_usec + (uint64_t)use.ru_stime.tv_usec) * 1000u;
        // The first time a session that has run a while goes quiet, say what every thread is waiting in: a game that
        // waits while it loads is waiting for something it may never get.
        if (!dumped && (cpu - last_cpu) / 100000000u < 30 && self->_began &&
            NSDate.date.timeIntervalSince1970 - self->_began > 30) {
            dumped = YES;
            [self emit:@"quiet: dumping what the threads are waiting in"];
            report_at("quiet dump");
            pinguin_native_dump();
        }
        // Lookups are indirect branches and returns that missed the 4096-entry table and left translated code.
        uint64_t lookups = pinguin_stats.lookup_exits;
        // The app's wakeups as iOS counts them for energy (Xcode's energy gauge): each a processor woken, which an idle
        // session should seldom do (guest threads blocked in poll on host fds wake every 50 ms at most).
        static uint64_t last_wakeups, last_idle_wakeups;
        struct task_power_info power;
        mach_msg_type_number_t power_count = TASK_POWER_INFO_COUNT;
        uint64_t wakeups = last_wakeups, idle_wakeups = last_idle_wakeups;
        if (task_info(mach_task_self(), TASK_POWER_INFO, (task_info_t)&power, &power_count) == KERN_SUCCESS)
            wakeups = power.task_interrupt_wakeups, idle_wakeups = power.task_platform_idle_wakeups;
        [self emit:[NSString stringWithFormat:@"cpu: %llu%% of a core, translating %llu%% of a core; "
                                              @"%llu dispatcher lookups/s; %llu wakeups/s, %llu of them from idle",
                                              (cpu - last_cpu) / 100000000u, (translate - last_translate) / 100000000u,
                                              (lookups - last_lookups) / 10,
                                              last_wakeups ? (wakeups - last_wakeups) / 10 : 0,
                                              last_idle_wakeups ? (idle_wakeups - last_idle_wakeups) / 10 : 0]];
        last_wakeups = wakeups, last_idle_wakeups = idle_wakeups;
        // The translation cache: how full it is, the chains made through records because their target was out of a
        // direct branch's reach, and how long reserving it took (the debugger prepares its pages then).
        // Of the blocks translated, those whose loop check borrows a register they overwrite (cheaper), and the
        // guest addresses made with adrp from the translation (near) or with a mov sequence (far).
        [self emit:[NSString stringWithFormat:@"cache: %llu MB used, %llu far chains, reserved in %llu ms; "
                                              @"%llu of %llu blocks with a fast check entry; addresses %llu near, "
                                              @"%llu far",
                                              (uint64_t)pinguin_cache_used() >> 20, pinguin_stats.far_chains,
                                              pinguin_stats.cache_init_ms, pinguin_stats.fast_checks,
                                              pinguin_stats.blocks_translated, pinguin_stats.near_addresses,
                                              pinguin_stats.far_addresses]];
        // Where translation time goes: waiting for the translator's lock, translating while holding it, and of
        // that, write-protecting the source pages. A busy lock is what translating in parallel would help.
        uint64_t wait = pinguin_stats.lock_wait_ns, emit = pinguin_stats.emit_ns, watch = pinguin_stats.watch_ns;
        [self emit:[NSString stringWithFormat:@"translator: lock wait %llu%%, translating %llu%% (watching pages "
                                              @"%llu%%) of a core",
                                              (wait - last_wait) / 100000000u, (emit - last_emit) / 100000000u,
                                              (watch - last_watch) / 100000000u]];
        last_wait = wait;
        last_emit = emit;
        last_watch = watch;
        last_lookups = lookups;
        last_cpu = cpu;
        last_translate = translate;
        // Invalidations are guest writes to (or unmaps of) pages that hold translated code: each one discards
        // those translations, which are made again when the code runs.
        // What iOS still gives: free address space (an app without the increased memory limit gets far less: on
        // an iPad, 6 GiB above iOS's guard against 64 on an iPhone) and memory before it ends the app.
        uint64_t va_free, va_largest, left = pinguin_host_memory_available();
        pinguin_host_va_free(&va_free, &va_largest);
        [self emit:[NSString stringWithFormat:@"busy: %llu syscalls/s, %llu new blocks/s, %llu code pages/s "
                                              @"invalidated (%llu blocks/s); footprint %lld MB, cache resets %llu "
                                              @"(%llu full, %llu map); address space free %llu MiB (largest %llu), "
                                              @"memory left %@",
                                              (syscalls - last_syscalls) / 10, (blocks - last_blocks) / 10,
                                              (pages - last_pages) / 10, (dropped - last_dropped) / 10,
                                              footprint >> 20, pinguin_stats.resets, pinguin_stats.resets_space,
                                              pinguin_stats.resets_map, va_free >> 20, va_largest >> 20,
                                              left == UINT64_MAX ? @"unlimited"
                                                                 : [NSString stringWithFormat:@"%llu MB", left >> 20]]];
        // When the last reset came, on the log's clock, and how long the threads stood still for it (each reset
        // then translates everything again: a likely freeze).
        if (pinguin_stats.resets) {
            struct timespec mono;
            clock_gettime(CLOCK_MONOTONIC, &mono);
            double ago = ((double)mono.tv_sec * 1000 + mono.tv_nsec / 1e6 - (double)pinguin_stats.reset_at_ms) / 1000;
            [self emit:[NSString stringWithFormat:@"last cache reset at %.1f s, threads held %.1f ms",
                                                  NSDate.date.timeIntervalSince1970 - self->_began - ago,
                                                  pinguin_stats.reset_wait_us / 1000.0]];
        }
        // Where guest threads waited in host functions (Vulkan on MoltenVK): a pipeline compiled on first use, or a
        // long wait for the GPU, holds up the frame.
        char calls[400];
        pinguin_native_hostcall_report(calls, sizeof(calls), pinguin_vk_host_call_name);
        if (calls[0]) [self emit:[@"host calls, 10 s: " stringByAppendingString:@(calls)]];
        // Which Linux calls the "busy" rate is made of: a profile that puts a thread in the iOS kernel says how long,
        // this says doing what.
        char linux_calls[400];
        pinguin_native_syscall_report(linux_calls, sizeof(linux_calls));
        if (linux_calls[0]) [self emit:[@"system calls, 10 s: " stringByAppendingString:@(linux_calls)]];
        char opened[600];
        pinguin_native_path_report(opened, sizeof(opened));
        if (opened[0]) [self emit:[@"paths opened or checked most, 10 s: " stringByAppendingString:@(opened)]];
        char resolved[300];
        pinguin_vfs_lookup_report(resolved, sizeof(resolved));
        if (resolved[0]) [self emit:[@"path lookups, 10 s: " stringByAppendingString:@(resolved)]];
        // What the frames ask of the GPU besides pixels: submits, passes and what those load and store, barriers.
        char vk[1536];
        if (drawCounters && calls[0]) {
            pinguin_vk_call_report(vk, sizeof(vk), 10);
            if (vk[0]) [self emit:@(vk)];
            pinguin_vk_split_report(vk, sizeof(vk), 10);
            if (vk[0]) [self emit:@(vk)];
            pinguin_vk_memory_report(vk, sizeof(vk));
            if (vk[0]) [self emit:@(vk)];
            pinguin_vk_store_report(vk, sizeof(vk), 10);
            if (vk[0]) [self emit:@(vk)];
            while (pinguin_vk_pass_trace_line(vk, sizeof(vk))) [self emit:@(vk)];
        }
        // Once a minute, which targets the frames draw into: a game's own motion vectors would show there.
        static unsigned vkReports;
        if (calls[0] && ++vkReports % 6 == 0) {
            pinguin_vk_targets_report(vk, sizeof(vk), 60);
            if (vk[0]) [self emit:@(vk)];
        }
        char jit[600];
        pinguin_jit_report(jit, sizeof(jit));
        if (jit[0]) [self emit:@(jit)];
        pinguin_jit_compiler_report(jit, sizeof(jit));
        if (jit[0]) [self emit:@(jit)];
        uint64_t faults = pinguin_stats.write_faults, fault_ns = pinguin_stats.write_fault_ns, remade = pinguin_stats.remade;
        uint64_t ic_lines = pinguin_stats.ic_lines, ic_blocks = pinguin_stats.ic_blocks;
        [self emit:[NSString stringWithFormat:@"churn: %llu write faults/s (%llu%% of a core in their handling), "
                                              @"%llu blocks/s translated again unchanged; %llu code lines/s cleaned "
                                              @"(ic ivau), %llu blocks/s retired by them",
                                              (faults - last_faults) / 10, (fault_ns - last_fault_ns) / 100000000u,
                                              (remade - last_remade) / 10, (ic_lines - last_ic_lines) / 10,
                                              (ic_blocks - last_ic_blocks) / 10]];
        last_ic_lines = ic_lines;
        last_ic_blocks = ic_blocks;
        // FEX's own view of code changes: writes to x86 code it protected, and writes next to it on the same host
        // page that it is told about as writes to that code (it drops and compiles that code again).
        // Then the cost of faults: host exceptions and the exception thread's time on them, the stores done in place,
        // and faults handed to the program, from the fault to its handler's return.
        uint64_t smc = pinguin_stats.smc_faults, smc_near = pinguin_stats.smc_neighbour_faults;
        uint64_t in_place = pinguin_stats.smc_in_place, exceptions = pinguin_stats.exceptions;
        uint64_t exception_ns = pinguin_stats.exception_ns, returns = pinguin_stats.fault_returns;
        uint64_t return_ns = pinguin_stats.fault_return_ns;
        uint64_t return_futex_ns = pinguin_stats.fault_return_futex_ns;
        uint64_t return_syscall_ns = pinguin_stats.fault_return_syscall_ns;
        uint64_t return_syscalls = pinguin_stats.fault_return_syscalls;
        uint64_t new_returns = returns - last_returns, new_exceptions = exceptions - last_exceptions;
        double per_return = new_returns ? 1.0 / (double)new_returns : 0.0;
        [self emit:[NSString stringWithFormat:@"x86 code writes: %llu/s to protected code, %llu/s next to it, %llu/s "
                                              @"stores done in place; host exceptions %llu/s, %.0f us each in the "
                                              @"handler; faults returned from %llu/s, %.0f us each from fault to return "
                                              @"(%.0f us in futex waits, %.0f us in %.1f other system calls)",
                                              (smc - last_smc) / 10, (smc_near - last_smc_near) / 10,
                                              (in_place - last_in_place) / 10, new_exceptions / 10,
                                              new_exceptions ? (double)(exception_ns - last_exception_ns) / 1e3 / (double)new_exceptions : 0.0,
                                              new_returns / 10, (double)(return_ns - last_return_ns) / 1e3 * per_return,
                                              (double)(return_futex_ns - last_return_futex_ns) / 1e3 * per_return,
                                              (double)(return_syscall_ns - last_return_syscall_ns) / 1e3 * per_return,
                                              (double)(return_syscalls - last_return_syscalls) * per_return]];
        last_return_futex_ns = return_futex_ns;
        last_return_syscall_ns = return_syscall_ns;
        last_return_syscalls = return_syscalls;
        last_smc = smc;
        last_smc_near = smc_near;
        last_in_place = in_place;
        last_exceptions = exceptions;
        last_exception_ns = exception_ns;
        last_returns = returns;
        last_return_ns = return_ns;
        // Which guest threads used the processor, by the name the program gave them.
        report_at("thread and sound report");
        pinguin_native_thread_report();
        char audio[512];
        pinguin_audio_report(audio, sizeof(audio));
        if (audio[0]) [self emit:@(audio)];
        report_at(NULL);
        last_faults = faults;
        last_fault_ns = fault_ns;
        last_remade = remade;
        last_syscalls = syscalls;
        last_blocks = blocks;
        last_pages = pages;
        last_dropped = dropped;
    });
    dispatch_resume(_stats);
}

static void guest_unix_accept(int fd, void *block) {
    ((__bridge void (^)(int))block)(fd);
}

- (BOOL)listenGuestUnixPath:(NSString *)guestPath accept:(void (^)(int))accept {
    void (^block)(int) = [accept copy];
    @synchronized(self) {
        if (!_guestUnixServers) _guestUnixServers = [NSMutableDictionary dictionary];
        if (_guestUnixServers[guestPath]) return NO;
        // The dictionary keeps the block alive until stopGuestUnixPath, which waits for running accept calls first.
        if (pinguin_native_serve_unix(guestPath.fileSystemRepresentation, guest_unix_accept, (__bridge void *)block))
            return NO;
        _guestUnixServers[guestPath] = block;
    }
    return YES;
}

- (void)stopGuestUnixPath:(NSString *)guestPath {
    void (^block)(int);
    @synchronized(self) {
        block = _guestUnixServers[guestPath];
        if (!block) return;
        [_guestUnixServers removeObjectForKey:guestPath];
    }
    pinguin_native_stop_unix(guestPath.fileSystemRepresentation);
    block = nil;
}

// Steam's launch script links ~/.steam/sdk* to the matching folders; this session starts the client directly, so
// game launches found no ~/.steam/sdkarm64/steam-launch-wrapper and exited with "command not found".
// A session without the client and with steamClientDirectory / steamClientDirectory32 points sdk64 / sdk32 there
// instead; any other session puts back Steam's own folder in place of such a link (one that leads outside /home/deck).
- (void)linkSteamSDKs:(NSString *)root {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *dot = [root stringByAppendingPathComponent:@"home/deck/.steam"];
    [files createDirectoryAtPath:dot withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *client64 = _steamClientless && self.steamClientDirectory.length ? self.steamClientDirectory : nil;
    NSString *client32 = _steamClientless && self.steamClientDirectory32.length ? self.steamClientDirectory32 : nil;
    NSDictionary *links = @{@"sdkarm64" : @"linuxarm64", @"sdk64" : @"linux64", @"sdk32" : @"linux32"};
    for (NSString *name in links) {
        NSString *folder = links[name];
        NSString *link = [dot stringByAppendingPathComponent:name];
        NSString *current = [files destinationOfSymbolicLinkAtPath:link error:nil];
        NSString *override = [name isEqualToString:@"sdk64"] ? client64 :
                             [name isEqualToString:@"sdk32"] ? client32 : nil;
        if (override) {
            if ([current isEqualToString:override]) continue;
            [files removeItemAtPath:link error:nil];
            [files createSymbolicLinkAtPath:link withDestinationPath:override error:nil];
            continue;
        }
        BOOL isDirectory = NO;
        NSString *inRoot = [NSString stringWithFormat:@"%@/home/deck/.local/share/Steam/%@", root, folder];
        if (![files fileExistsAtPath:inRoot isDirectory:&isDirectory] || !isDirectory) continue;
        if (current && ![current hasPrefix:@"/home/deck/"]) [files removeItemAtPath:link error:nil];
        else if ([files attributesOfItemAtPath:link error:nil]) continue;
        [files createSymbolicLinkAtPath:link
                    withDestinationPath:[@"/home/deck/.local/share/Steam/" stringByAppendingString:folder]
                                  error:nil];
    }
}

- (void)startSteamWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    // Process exits with their program names: the client restarts helpers that fail.
    setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
    _geometry = self.steamGeometry ?: @"1280x800";  // the Steam Deck's screen, which this client build targets
    NSString *steam = SteamPath;
    NSURL *root = [[self supportDirectory] URLByAppendingPathComponent:@"NativeRoot" isDirectory:YES];
    PinguinBenchSettings settings = self.defaultGLXSettings;
    _steamClientless = NO;
    [self linkSteamSDKs:root.path];
    [self keepSteamDeckChannel:[root.path stringByAppendingString:steam]];
    [self startStatsFollowing:[root.path stringByAppendingPathComponent:@"home/deck/.local/share/Steam/logs/bootstrap_log.txt"]];
    NSMutableArray<NSString *> *client = [@[[steam stringByAppendingString:@"/steamrtarm64/steam"], @"-no-cef-sandbox",
                                            @"-cef-ozone-platform=x11"] mutableCopy];
    // Without steamWebHelperGPU, Chromium draws Steam's interface on the CPU.
    if (!self.steamWebHelperGPU) [client addObject:@"-cef-disable-gpu"];
    // The Deck's interface, as SteamOS starts it but without gamescope: -gamepadui is the full-screen interface,
    // -steamdeck has the client behave as on a Deck. SteamOS also passes -steamos3 and -steampal, which expect its
    // system services; an app can add them with steamArguments.
    if (self.steamDeckInterface) [client addObjectsFromArray:@[@"-gamepadui", @"-steamdeck"]];
    if (self.steamArguments) [client addObjectsFromArray:self.steamArguments];
    NSString *interface = [NSString stringWithFormat:@"%@, web helper on the %@",
                                                     self.steamDeckInterface ? @"Deck" : @"desktop",
                                                     self.steamWebHelperOff ? @"none (left out)"
                                                     : self.steamWebHelperGPU ? @"GPU (zink)" : @"CPU"];
    [self setWebHelperLeftOut:self.steamWebHelperOff];
    NSArray<NSString *> *env = [self steamEnvironment:settings];
    _steamEnv = [x11_client_environment() arrayByAddingObjectsFromArray:env];
    _steamSession = _generation;
    _steamClientless = NO;
    [self watchSteamSignIn:[root.path stringByAppendingPathComponent:@"home/deck/.local/share/Steam/logs"]];
    [self startX11Clients:@[client]
                 together:NO
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *prepared) {
                      [self emit:[@"Steam interface: " stringByAppendingString:interface]];
                      return [self prepareSteamRoot:prepared settings:settings];
                  }
                     line:line
                   attach:attach];
}

- (void)startSteamGameSessionWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
    _geometry = self.steamGeometry ?: screen_geometry();
    NSURL *root = [[self supportDirectory] URLByAppendingPathComponent:@"NativeRoot" isDirectory:YES];
    PinguinBenchSettings settings = self.defaultGLXSettings;
    _steamClientless = YES;
    [self linkSteamSDKs:root.path];
    // No client runs in this session: a steam.pid left by an earlier one is stale (startX11Clients writes a new one
    // when steamClientDirectory is set).
    [NSFileManager.defaultManager removeItemAtPath:[root.path stringByAppendingPathComponent:@"home/deck/.steam/steam.pid"]
                                             error:nil];
    [self startStatsFollowing:nil];
    NSArray<NSString *> *env = [self steamEnvironment:settings];
    _steamEnv = [x11_client_environment() arrayByAddingObjectsFromArray:env];
    _steamSession = _generation;
    [self startX11Clients:@[]
                 together:NO
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *prepared) {
                      [self emit:@"Steam games without the Steam client"];
                      return [self prepareSteamRoot:prepared settings:settings];
                  }
                     line:line
                   attach:attach];
}

// The environment the Steam client and its games run with, less the X11 client environment the session adds.
- (NSArray<NSString *> *)steamEnvironment:(PinguinBenchSettings)settings {
    NSString *steam = SteamPath;
    // Pinguin's libvulkan first: Steam's GPU topology query found no driver through the Linux loader
    // (CVulkanTopology: failed create vulkan instance: -9).
    NSString *libraries = [NSString stringWithFormat:@"/opt/pinguin/vk:%@/steamrtarm64:%@/steamrtarm64/panorama",
                                                     steam, steam];
    // The web helper's OpenGL is then Mesa's zink, as for X11 programs (glx_environment).
    NSArray<NSString *> *graphics = self.steamWebHelperGPU ? glx_environment(libraries, settings)
                                                           : @[[@"LD_LIBRARY_PATH=" stringByAppendingString:libraries]];
    NSArray<NSString *> *env = @[
        @"PATH=/opt/pinguin/steam-bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        @"STEAM_RUNTIME=1", @"STEAM_STEAMRT_RECURSION_GUARD=1",
        [@"PINGUIN_NO_WEBHELPER=" stringByAppendingString:NoWebHelperFlag],
        // Chromium in one process: every guest process shares the app's address space, and each
        // renderer reserves about 8 GiB (V8), which failed with 50 GiB mapped and looped on crashes.
        // V8 keeps its JIT: --jitless (build 30) took the sign-in window from 2 min 42 s
        // to 4 min 46 s after Steam started.
        [@"PINGUIN_WEBHELPER_FLAGS=--single-process --renderer-process-limit=1 --disable-smooth-scrolling --disable-background-networking --disable-component-update --disable-features=MediaRouter,OptimizationHints,Translate"
            stringByAppendingString:self.steamWebHelperFlags.count
                ? [@" " stringByAppendingString:[self.steamWebHelperFlags componentsJoinedByString:@" "]] : @""],
        // glibc gives each thread its own 64 MiB malloc arena reservation; with Steam's hundreds
        // of threads that is gigabytes of the 64 GiB the app can map. Two arenas are enough.
        @"MALLOC_ARENA_MAX=2",
        (settings & PinguinBenchMesa) ? @"PINGUIN_MESA=1" : @"PINGUIN_MESA=0",
        PinguinLowInputLag() ? @"PINGUIN_LOW_INPUT_LAG=1" : @"PINGUIN_LOW_INPUT_LAG=0"];
    return [env arrayByAddingObjectsFromArray:graphics];
}

// Readies a Steam session's root: Steam's SDK links, the OpenGL settings, then FEX, its server and the redirects that
// send Steam's x86 launch chain through Pinguin. NO when the OpenGL settings do not fit; without FEX, ARM64 only.
- (BOOL)prepareSteamRoot:(NSURL *)prepared settings:(PinguinBenchSettings)settings {
    [self linkSteamSDKs:prepared.path];
    if (![self checkGLXSettings:settings root:prepared]) return NO;
    if (![self fexInstalled:prepared]) {
        [self emit:@"Steam x86: FEX could not be set up (ARM64 only)"];
        return YES;
    }
    BOOL installed = [self steamRuntimePlatform:prepared] != nil;
    BOOL assembled = installed && [self prepareFEXRoot:prepared path:FEXRootPath];
    NSArray<NSString *> *fexEnv = assembled ? [self fexEnvironment] : with_x86_root([self fexEnvironment]);
    if (!assembled) {
        // steam/x86-exec takes the assembled root whenever it is there: one from an earlier version of the runtime
        // goes too, so games use the same root as FEXServer.
        [NSFileManager.defaultManager removeItemAtPath:[prepared.path stringByAppendingString:FEXRootPath] error:nil];
        if (installed)
            [self emit:@"Steam x86 root: SteamLinuxRuntime_4 could not be assembled; using bundled x86root"];
        else
            [self emit:[NSString stringWithFormat:@"Steam x86 root: SteamLinuxRuntime_4 not installed yet "
                                                  @"(StateFlags %ld); using bundled x86root",
                                                  steam_runtime_state(prepared)]];
    }
    [self startFEXServer:prepared env:fexEnv group:dispatch_group_create()];
    // Transparent x86/x86-64 binfmt_misc + compat-tool redirect so Steam -> Play runs unmodified
    // games (both SteamLinuxRuntime_* and "native") through Pinguin's FEX, KosmicKrisp and Zink.
    pinguin_native_set_x86_interp("/opt/pinguin/steam-bin/x86-exec");
    pinguin_native_clear_exec_redirects();
    pinguin_native_add_exec_redirect("/FEX-Emu/fex-compat-tool", "/opt/pinguin/steam-bin/compat-exec");
    pinguin_native_add_exec_redirect("/_v2-entry-point", "/opt/pinguin/steam-bin/compat-exec");
    pinguin_native_add_exec_redirect("/scout-on-soldier-entry-point-v2", "/opt/pinguin/steam-bin/compat-exec");
    pinguin_native_add_exec_redirect("/pressure-vessel-wrap", "/opt/pinguin/steam-bin/compat-exec");
    pinguin_native_add_exec_redirect("/FEX-Emu/usr/bin/FEX", "/opt/pinguin/steam-bin/compat-exec");
    [self emit:@"Steam x86 launch chain ready (binfmt + compat-exec + KosmicKrisp/Zink)"];
    return YES;
}

// A second Steam client finds the first through ~/.steam/steam.pipe, a FIFO the first one made (a real FIFO in the
// root) and reads line by line. It writes its own command line there, each argument in single quotes, and exits; with
// no arguments it writes its path and -foreground, and the first client brings its window up.
// The write end of the client's pipe, or -1 with errno set. Without a reader, opening for writing without blocking
// fails (ENXIO): no client is running.
- (int)openSteamPipe {
    NSString *pipe = [[self supportDirectory].path stringByAppendingPathComponent:@"NativeRoot/home/deck/.steam/steam.pipe"];
    int fd = open(pipe.fileSystemRepresentation, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || !S_ISFIFO(st.st_mode))) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

- (BOOL)steamClientRunning {
    int fd = [self openSteamPipe];
    if (fd >= 0) close(fd);
    return fd >= 0;
}

- (BOOL)tellSteam:(NSString *)arguments {
    int fd = [self openSteamPipe];
    if (fd < 0) {
        [self emit:[NSString stringWithFormat:@"steam: no client reads its pipe (%s)", strerror(errno)]];
        return NO;
    }
    NSString *line = [NSString stringWithFormat:@"'/home/deck/.local/share/Steam/steamrtarm64/steam' %@\n", arguments];
    NSData *bytes = [line dataUsingEncoding:NSUTF8StringEncoding];
    // Up to PIPE_BUF a write lands whole, never mixed with another writer's.
    ssize_t written = bytes.length <= PIPE_BUF ? write(fd, bytes.bytes, bytes.length) : -1;
    int error = errno;
    close(fd);
    if (written != (ssize_t)bytes.length) {
        [self emit:[NSString stringWithFormat:@"steam: could not write %@ to its pipe (%s)", arguments,
                                               written < 0 ? strerror(error) : "too long"]];
        return NO;
    }
    [self emit:[@"steam: handed the client " stringByAppendingString:arguments]];
    return YES;
}

- (BOOL)openSteamURL:(NSString *)url {
    // Quoted as the client quotes, which a URL needs no more than that: a quote in it would need escaping.
    if (![url hasPrefix:@"steam://"] || [url containsString:@"'"] ||
        [url rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound) {
        [self emit:[@"steam: not a URL to pass on: " stringByAppendingString:url]];
        return NO;
    }
    return [self tellSteam:[NSString stringWithFormat:@"'%@'", url]];
}

// The client hands each "+command args" part of a command line it reads to its console, which runs commands a user may
// type (app_install, ...). It cuts the parts at " +" and " -", so no argument may start with either.
- (BOOL)runSteamConsoleCommand:(NSString *)command arguments:(NSArray<NSString *> *)arguments {
    NSCharacterSet *name = [NSCharacterSet characterSetWithCharactersInString:
                            @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"];
    BOOL valid = command.length && [command stringByTrimmingCharactersInSet:name].length == 0;
    NSMutableString *line = [NSMutableString stringWithFormat:@"'+%@'", command];
    for (NSString *argument in arguments ?: @[]) {
        if (!argument.length || [argument containsString:@"'"] || [argument hasPrefix:@"+"] ||
            [argument hasPrefix:@"-"] ||
            [argument rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound)
            valid = NO;
        [line appendFormat:@" '%@'", argument];
    }
    if (!valid) {
        [self emit:[@"steam: not a console command to pass on: " stringByAppendingString:line]];
        return NO;
    }
    return [self tellSteam:line];
}

// The whole lines added to a file since *offset, which moves past them; from the start when the file was started over.
static NSArray<NSString *> *lines_since(NSString *path, unsigned long long *offset) {
    NSFileHandle *file = [NSFileHandle fileHandleForReadingAtPath:path];
    if (!file) return @[];
    unsigned long long size = [file seekToEndOfFile];
    if (size < *offset) *offset = 0;
    NSData *data = nil;
    if (size > *offset) {
        [file seekToFileOffset:*offset];
        data = [file readDataOfLength:(NSUInteger)MIN(size - *offset, 1024 * 1024)];
    }
    [file closeFile];
    NSUInteger end = data.length;
    while (end && ((const char *)data.bytes)[end - 1] != '\n') end--;
    *offset += end;
    NSString *text = end ? [[NSString alloc] initWithBytes:data.bytes length:end encoding:NSUTF8StringEncoding] : nil;
    return [text componentsSeparatedByString:@"\n"] ?: @[];
}

static unsigned long long file_size(NSString *path) {
    return [NSFileManager.defaultManager attributesOfItemAtPath:path error:NULL].fileSize;
}

// Waits up to limit seconds for a line of path holding text, written from *offset on.
static BOOL wait_for_line(NSString *path, unsigned long long *offset, NSString *text, NSTimeInterval limit) {
    NSDate *start = NSDate.date;
    do {
        for (NSString *line in lines_since(path, offset))
            if ([line containsString:text]) return YES;
        usleep(250 * 1000);
    } while (-start.timeIntervalSinceNow < limit);
    return NO;
}

// The client runs a command line read from its pipe (CSteamDoc::ExecCommandLine, which logs it to console_log.txt)
// only once its interface allows it: seen running with the web helper, and not with the stand-in. So the line goes
// first as it is; when the client does not take it, the helper comes back until the interface has signed in, the line
// goes again, and the helper is left out again once the client took it.
- (void)installSteamApp:(NSUInteger)appid done:(void (^)(BOOL started))done {
    void (^finished)(BOOL) = [done copy];
    void (^answer)(BOOL) = ^(BOOL started) {
        if (finished) dispatch_async(dispatch_get_main_queue(), ^{ finished(started); });
    };
    NSString *app = [NSString stringWithFormat:@"%lu", (unsigned long)appid];
    if (!appid || ![self steamClientRunning]) {
        [self emit:[NSString stringWithFormat:@"steam install %@: no client running", app]];
        answer(NO);
        return;
    }
    NSString *root = [[self supportDirectory].path stringByAppendingPathComponent:@"NativeRoot"];
    NSString *logs = [root stringByAppendingString:@"/home/deck/.local/share/Steam/logs"];
    NSString *console = [logs stringByAppendingPathComponent:@"console_log.txt"];
    NSString *login = [logs stringByAppendingPathComponent:@"steamui_login.txt"];
    BOOL helperWasOut = [NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingString:NoWebHelperFlag]];
    unsigned session = _generation;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDate *start = NSDate.date;
        unsigned long long consoleAt = file_size(console);
        if (![self runSteamConsoleCommand:@"app_install" arguments:@[app]]) { answer(NO); return; }
        if (wait_for_line(console, &consoleAt, @"app_install", 8)) {
            [self emit:[NSString stringWithFormat:@"steam install %@: the client took it after %.1f s", app,
                                                  -start.timeIntervalSinceNow]];
            answer(YES);
            return;
        }
        if (!helperWasOut || self->_generation != session) {
            [self emit:[NSString stringWithFormat:@"steam install %@: the client did not take it in 8 s", app]];
            answer(NO);
            return;
        }
        [self emit:[NSString stringWithFormat:@"steam install %@: not taken without the web helper; bringing it back",
                                              app]];
        unsigned long long loginAt = file_size(login);
        [self restoreSteamWebHelper];
        BOOL ready = wait_for_line(login, &loginAt, @"SetLoginState: Success", 90);
        [self emit:[NSString stringWithFormat:@"steam install %@: interface %@ after %.1f s", app,
                                              ready ? @"signed in" : @"not signed in", -start.timeIntervalSinceNow]];
        BOOL taken = NO;
        for (int attempt = 0; attempt < 3 && !taken && self->_generation == session; attempt++) {
            consoleAt = file_size(console);
            if (![self runSteamConsoleCommand:@"app_install" arguments:@[app]]) break;
            taken = wait_for_line(console, &consoleAt, @"app_install", 10);
        }
        [self emit:[NSString stringWithFormat:@"steam install %@: %@ after %.1f s with the web helper", app,
                                              taken ? @"the client took it" : @"the client still did not take it",
                                              -start.timeIntervalSinceNow]];
        if (self->_generation == session) [self stopSteamWebHelper];
        answer(taken);
    });
}

- (BOOL)installSteamApp:(NSUInteger)appid {
    if (!appid || ![self steamClientRunning]) return NO;
    [self installSteamApp:appid done:nil];
    return YES;
}

- (BOOL)showSteamWindow {
    return [self tellSteam:@"-foreground"];
}

- (BOOL)shutdownSteam {
    return [self tellSteam:@"'-shutdown'"];
}

- (void)shutdownSteamWaiting:(NSTimeInterval)limit done:(void (^)(BOOL exited))done {
    if (![self shutdownSteam]) {
        if (done) dispatch_async(dispatch_get_main_queue(), ^{ done(![self steamClientRunning]); });
        return;
    }
    NSDate *start = [NSDate date];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        BOOL running = YES;
        while ((running = [self steamClientRunning]) && -start.timeIntervalSinceNow < limit) usleep(250 * 1000);
        [self emit:running ? [NSString stringWithFormat:@"steam: the client still runs %.0f s after -shutdown", limit]
                           : [NSString stringWithFormat:@"steam: the client quit %.1f s after -shutdown",
                                                        -start.timeIntervalSinceNow]];
        if (done) dispatch_async(dispatch_get_main_queue(), ^{ done(!running); });
    });
}

// The client updates itself from the channel in package/beta. Its desktop interface clears a Deck channel it does not
// list, and the next start downloaded the plain linuxarm64 client over the Deck one (514 MB), which then failed to
// install. Before each start, a missing or other channel becomes the Deck channel whose files are installed (the
// newest .installed), else the installer's.
- (void)keepSteamDeckChannel:(NSString *)steam {
    NSString *packages = [steam stringByAppendingPathComponent:@"package"];
    NSString *betaPath = [packages stringByAppendingPathComponent:@"beta"];
    NSString *beta = [[NSString stringWithContentsOfFile:betaPath encoding:NSUTF8StringEncoding error:NULL]
                         stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if ([beta hasPrefix:@"steamdeck_"]) return;
    NSString *prefix = @"steam_client_", *suffix = @"_linuxarm64.installed", *channel = @"steamdeck_publicbeta";
    NSDate *newest = nil;
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:packages error:NULL]) {
        if (![name hasPrefix:@"steam_client_steamdeck_"] || ![name hasSuffix:suffix]) continue;
        NSDate *date = [NSFileManager.defaultManager attributesOfItemAtPath:[packages stringByAppendingPathComponent:name]
                                                                      error:NULL].fileModificationDate;
        if (newest && (!date || [date compare:newest] != NSOrderedDescending)) continue;
        newest = date ?: NSDate.distantPast;
        channel = [name substringWithRange:NSMakeRange(prefix.length, name.length - prefix.length - suffix.length)];
    }
    if (![channel writeToFile:betaPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]) return;
    [self emit:[NSString stringWithFormat:@"steam: update channel %@ set back to %@", beta.length ? beta : @"(none)", channel]];
}

// A guest path made of path, or of path under base when it is relative; nil when it is empty or steps up with "..".
static NSString *guest_path(NSString *base, NSString *path) {
    NSCharacterSet *nul = [NSCharacterSet characterSetWithRange:NSMakeRange(0, 1)];
    if (!path.length || [path rangeOfCharacterFromSet:nul].location != NSNotFound) return nil;
    for (NSString *part in [path componentsSeparatedByString:@"/"])
        if ([part isEqualToString:@".."]) return nil;
    return [path hasPrefix:@"/"] ? path.stringByStandardizingPath
                                 : [base stringByAppendingPathComponent:path].stringByStandardizingPath;
}

- (BOOL)launchSteamGame:(NSUInteger)appid installDir:(NSString *)installDir executable:(NSString *)executable
              arguments:(NSArray<NSString *> *)arguments directory:(NSString *)directory
                   exit:(void (^)(int status))exit {
    NSString *install = guest_path([SteamPath stringByAppendingString:@"/steamapps/common"], installDir);
    NSString *program = install ? guest_path(install, executable) : nil;
    NSString *cwd = install ? (directory.length ? guest_path(install, directory) : install) : nil;
    NSString *refusal = nil;
    NSString *rootPath = [[self supportDirectory].path stringByAppendingPathComponent:@"NativeRoot"];
    // Looked at in the root without following links, which point to guest paths: a link is taken as it is.
    int (^kind)(NSString *) = ^int(NSString *guest) {
        struct stat st;
        if (lstat([rootPath stringByAppendingString:guest].fileSystemRepresentation, &st)) return 0;
        return S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : 'f';
    };
    if (!appid || !program || !cwd) refusal = @"an app id, its install folder and its program are needed, without \"..\"";
    else if (!_steamEnv || _steamSession != _generation || (!_steamClientless && ![self steamClientRunning]))
        refusal = @"neither Steam nor a game session runs";
    else if (kind(program) == 0 || kind(program) == 'd') refusal = [@"no program at " stringByAppendingString:program];
    else if (kind(cwd) == 0 || kind(cwd) == 'f') refusal = [@"no folder at " stringByAppendingString:cwd];
    if (refusal) {
        [self emit:[NSString stringWithFormat:@"steam game %lu not started: %@", (unsigned long)appid, refusal]];
        return NO;
    }
    // What the client sets for a game it starts. compat-exec takes a program as it is, and moves Steam and its web
    // helper off the fast cores while it runs; an x86 program then goes on to FEX (x86-exec).
    NSString *app = [NSString stringWithFormat:@"%lu", (unsigned long)appid];
    // Paced to the rate shown now, which the screen keeps while the game runs (PinguinGameShownRate), and with low
    // input lag as it is set now.
    NSInteger shown = PinguinShownRate();
    NSMutableData *rate = [NSMutableData dataWithBytes:&shown length:sizeof(shown)];
    NSArray<NSString *> *env = [with_input_lag_now(_steamEnv) arrayByAddingObjectsFromArray:@[
        [NSString stringWithFormat:@"PINGUIN_DISPLAY_HZ=%ld", frame_rate_for(shown)],
        [@"SteamAppId=" stringByAppendingString:app], [@"SteamGameId=" stringByAppendingString:app],
        [@"SteamOverlayGameId=" stringByAppendingString:app], [@"STEAM_COMPAT_APP_ID=" stringByAppendingString:app],
        @"SteamClientLaunch=1", @"SteamEnv=1",
        [@"STEAM_COMPAT_CLIENT_INSTALL_PATH=" stringByAppendingString:SteamPath],
        [@"STEAM_COMPAT_INSTALL_PATH=" stringByAppendingString:install]]];
    NSArray<NSString *> *argv = [@[@"/opt/pinguin/steam-bin/compat-exec", program]
                                    arrayByAddingObjectsFromArray:arguments ?: @[]];
    NSURL *root = [NSURL fileURLWithPath:rootPath isDirectory:YES];
    unsigned session = _generation;
    [self emit:[NSString stringWithFormat:@"steam game %@: starting %@ in %@", app, [argv componentsJoinedByString:@" "], cwd]];
    void (^ended)(int) = [exit copy];
    NSMutableData *slot = [NSMutableData dataWithLength:sizeof(int)];  // the game's pid, once it starts
    @synchronized (self) {
        if (!_steamGames) _steamGames = [NSMutableArray array];
        [_steamGames addObject:slot];
        _lastGame = slot;
        _lastGameLaunched = NSDate.date;
        _lastGameWindow = nil;
    }
    NSMutableArray<NSMutableData *> *rates = game_shown_rates();
    @synchronized (rates) { [rates addObject:rate]; }
    // The game paces itself to its PINGUIN_DISPLAY_HZ, not to a rate the app asked of an earlier game.
    pinguin_native_set_pace(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDate *began = NSDate.date;
        int status = self->_generation == session
                         ? [self run:argv root:root x18Raw:NO extraEnv:env directory:cwd pid:(int *)slot.mutableBytes]
                         : -1;
        // The game is what its session runs, not only the program started: a wrapper script (compat-exec, a game's
        // launch script) can end while the program it started goes on. Hearts of Iron IV's run_hoi4 ended on SIGTERM
        // while hoi4 kept running with its sound, out of reach of stopSteamGameWithDone: once the slot was gone. The slot
        // stays until the session is empty; what is left runs on (a launcher may start its game and leave), and is
        // ended with the rest when the app asks the game to end.
        int sid = __atomic_load_n((int *)slot.mutableBytes, __ATOMIC_ACQUIRE);
        int left = sid > 0 ? pinguin_native_session_processes(sid) : 0;
        if (left > 0) {
            [self emit:[NSString stringWithFormat:@"steam game %@: its program ended with status %d, %d process(es) of "
                                                  @"its session still run", app, status, left]];
            while (self->_generation == session && pinguin_native_session_processes(sid) > 0) usleep(200 * 1000);
        }
        @synchronized (self) { [self->_steamGames removeObjectIdenticalTo:slot]; }
        @synchronized (rates) { [rates removeObjectIdenticalTo:rate]; }
        [self emit:[NSString stringWithFormat:@"steam game %@ exited with status %d after %.0f s", app, status,
                                              -began.timeIntervalSinceNow]];
        if (ended) dispatch_async(dispatch_get_main_queue(), ^{ ended(status); });
    });
    return YES;
}

- (BOOL)steamGameRunning {
    @synchronized (self) { return _steamGames.count > 0; }
}

- (PinguinGameLoad *)steamGameLoad {
    NSMutableData *slot;
    PinguinGameLoad *load = [PinguinGameLoad new];
    @synchronized (self) {
        if (!_lastGame || [_steamGames indexOfObjectIdenticalTo:_lastGame] == NSNotFound) return nil;
        slot = _lastGame;
        load.seconds = -_lastGameLaunched.timeIntervalSinceNow;
        load.window = _lastGameWindow;
    }
    int sid = __atomic_load_n((int *)slot.mutableBytes, __ATOMIC_ACQUIRE);
    pinguin_session_activity now;
    pinguin_native_session_activity(sid, &now);
    load.megabytesRead = (double)now.file_bytes_read / 1e6;
    @synchronized (self) {
        double since = _activityAt ? -_activityAt.timeIntervalSinceNow : 0;
        if (since > 0.05 && _activitySid == sid) {
            uint64_t (^grew)(uint64_t, uint64_t) = ^uint64_t(uint64_t to, uint64_t from) { return to > from ? to - from : 0; };
            load.megabytesPerSecond = (double)grew(now.file_bytes_read, _activity.file_bytes_read) / 1e6 / since;
            load.blocksPerSecond = (double)grew(now.fex_blocks, _activity.fex_blocks) / since;
            load.cores = (double)grew(now.cpu_ns, _activity.cpu_ns) / 1e9 / since;
            load.busiestCores = (double)now.busiest_ns / 1e9 / since;
            load.busiestThread = now.busiest[0] ? [NSString stringWithUTF8String:now.busiest] : nil;
        }
        _activity = now;
        _activityAt = NSDate.date;
        _activitySid = sid;
    }
    return load;
}

// Signals each running game's session (what it started, less what left it); how many processes got it.
- (int)signalSteamGames:(int)sig {
    int count = 0;
    @synchronized (self) {
        for (NSMutableData *slot in _steamGames)
            count += pinguin_native_signal_session(__atomic_load_n((int *)slot.mutableBytes, __ATOMIC_ACQUIRE), sig);
    }
    return count;
}

- (BOOL)stopSteamGameWithDone:(void (^)(BOOL ended))done {
    if (!self.steamGameRunning) return NO;
    int count = [self signalSteamGames:15];  // SIGTERM: a game can save and quit
    [self emit:[NSString stringWithFormat:@"steam game: asked %d process(es) to end", count]];
    void (^finished)(BOOL) = [done copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSDate *start = NSDate.date;
        BOOL killed = NO;
        while (self.steamGameRunning && -start.timeIntervalSinceNow < 10) {
            if (!killed && -start.timeIntervalSinceNow >= 5) {
                killed = YES;
                [self emit:[NSString stringWithFormat:@"steam game: still running after 5 s, killed %d process(es)",
                                                      [self signalSteamGames:9]]];
            }
            usleep(100 * 1000);
        }
        BOOL over = !self.steamGameRunning;
        [self emit:over ? [NSString stringWithFormat:@"steam game: ended after %.1f s", -start.timeIntervalSinceNow]
                        : @"steam game: still running 10 s after it was asked to end"];
        if (finished) dispatch_async(dispatch_get_main_queue(), ^{ finished(over); });
    });
    return YES;
}

// The client's state at the start of a connection_log.txt line ("[date] [Logged On, 4, 7] [U:1:...] ..."), or nil.
static NSString *steam_logon_state(NSString *line) {
    NSRange open = [line rangeOfString:@"] ["];
    if (open.location == NSNotFound) return nil;
    NSRange rest = NSMakeRange(NSMaxRange(open), line.length - NSMaxRange(open));
    NSRange comma = [line rangeOfString:@"," options:0 range:rest];
    NSRange close = [line rangeOfString:@"]" options:0 range:rest];
    if (comma.location == NSNotFound || close.location == NSNotFound || comma.location > close.location) return nil;
    return [line substringWithRange:NSMakeRange(rest.location, comma.location - rest.location)];
}

- (void)setSteamSignedIn:(BOOL)signedIn state:(NSString *)state {
    if (_steamSignedIn == signedIn) return;
    _steamSignedIn = signedIn;
    [self emit:signedIn ? @"steam: signed in" : [@"steam: not signed in: " stringByAppendingString:state]];
    void (^changed)(BOOL) = self.steamSignInChanged;
    if (changed) dispatch_async(dispatch_get_main_queue(), ^{ changed(signedIn); });
}

// Follows the client's sign-in in its logs: connection_log.txt gives its state on Steam's servers, steamui_login.txt
// says when the interface has finished signing in (post-logon callbacks done).
- (void)watchSteamSignIn:(NSString *)logs {
    if (_steamWatch) dispatch_source_cancel(_steamWatch);
    BOOL untilSignedIn = self.steamWebHelperUntilSignedIn && !self.steamWebHelperOff;
    NSArray<NSString *> *paths = @[[logs stringByAppendingPathComponent:@"connection_log.txt"],
                                   [logs stringByAppendingPathComponent:@"steamui_login.txt"]];
    NSMutableData *followed = [NSMutableData dataWithLength:2 * sizeof(unsigned long long)];
    unsigned long long *offsets = followed.mutableBytes;
    for (int i = 0; i < 2; i++)  // only what this run writes
        offsets[i] = [NSFileManager.defaultManager attributesOfItemAtPath:paths[i] error:NULL].fileSize;
    NSArray<NSString *> *(^newLines)(int) = ^NSArray<NSString *> *(int i) {
        (void)followed;  // keeps offsets alive with the block
        NSFileHandle *file = [NSFileHandle fileHandleForReadingAtPath:paths[i]];
        if (!file) return @[];
        unsigned long long size = [file seekToEndOfFile];
        if (size < offsets[i]) offsets[i] = 0;  // started over
        NSData *data = nil;
        if (size > offsets[i]) {
            [file seekToFileOffset:offsets[i]];
            data = [file readDataOfLength:(NSUInteger)MIN(size - offsets[i], 256 * 1024)];
        }
        [file closeFile];
        // Whole lines only: a line being written is read at the next tick.
        NSUInteger end = data.length;
        while (end && ((const char *)data.bytes)[end - 1] != '\n') end--;
        offsets[i] += end;
        NSString *text = end ? [[NSString alloc] initWithBytes:data.bytes length:end encoding:NSUTF8StringEncoding] : nil;
        return [text componentsSeparatedByString:@"\n"] ?: @[];
    };
    __block BOOL interfaceDone = NO, helperEnded = NO;
    __block NSDate *signedInAt = nil;
    self->_steamSignedIn = NO;
    dispatch_source_t watch = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                     dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(watch, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(watch, ^{
        for (NSString *line in newLines(0)) {
            NSString *state = steam_logon_state(line);
            if (!state) continue;
            [self setSteamSignedIn:[state isEqualToString:@"Logged On"] state:state];
            if (self->_steamSignedIn && !signedInAt) signedInAt = NSDate.date;
        }
        for (NSString *line in newLines(1))
            if ([line containsString:@"SetLoginState: Success"]) interfaceDone = YES;
        if (untilSignedIn && !helperEnded && self->_steamSignedIn &&
            (interfaceDone || -signedInAt.timeIntervalSinceNow > 15)) {
            helperEnded = YES;
            [self emit:interfaceDone ? @"steam: signed in, the interface is done signing in: ending the web helper"
                                     : @"steam: signed in 15 s ago: ending the web helper"];
            [self stopSteamWebHelper];
        }
    });
    _steamWatch = watch;
    dispatch_resume(watch);
}

- (void)setWebHelperLeftOut:(BOOL)off {
    NSString *flag = [[self supportDirectory].path stringByAppendingPathComponent:
                                                    [@"NativeRoot" stringByAppendingString:NoWebHelperFlag]];
    if (off) [NSData.data writeToFile:flag atomically:NO];
    else [NSFileManager.defaultManager removeItemAtPath:flag error:NULL];
}

- (void)restoreSteamWebHelper {
    [self setWebHelperLeftOut:NO];
    [self emit:@"steam: web helper wanted back; the stand-in ends within a second and the client starts the helper"];
}

- (int)stopSteamWebHelper {
    [self setWebHelperLeftOut:YES];
    int ended = pinguin_native_signal_named("steamwebhelper", 9);  // SIGKILL
    [self emit:[NSString stringWithFormat:@"steam: ended %d web helper process(es); the client gets a stand-in from now on", ended]];
    return ended;
}

// Khronos's vkcube on the guest's Vulkan; the library logs the frame rate.
- (void)startCubeWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startStatsFollowing:nil];
    [self startX11Clients:@[@[@"/opt/pinguin/vk/vkcube", @"--wsi", @"xcb", @"--width", @"360", @"--height", @"360"]]
                      env:@[@"LD_LIBRARY_PATH=/opt/pinguin/vk", @"PINGUIN_VK_STATS=1"] gl:YES line:line attach:attach];
}

- (PinguinBenchSettings)defaultGLXSettings {
    return [[NSBundle.mainBundle objectForInfoDictionaryKey:@"PinguinIncludesMesa"] boolValue]
        ? PinguinBenchMesa | PinguinBenchAsyncPresent : 0;
}

- (BOOL)checkGLXSettings:(PinguinBenchSettings)settings root:(NSURL *)root {
    if (!(settings & PinguinBenchMesa)) return YES;
    for (NSString *library in @[@"/opt/pinguin/mesa/lib/libGLX_mesa.so.0", @"/opt/pinguin/mesa/lib/dri/zink_dri.so"]) {
        if ([NSFileManager.defaultManager fileExistsAtPath:[root.path stringByAppendingString:library]]) continue;
        [self emit:[NSString stringWithFormat:@"FAIL GLX: missing bundled Mesa library %@", library]];
        return NO;
    }
    return YES;
}

// OpenGL is Mesa's, with zink drawing it on the guest's Vulkan. glxinfo says what that gives and glxgears draws,
// first as ARM64 programs for 10 s, then as PC programs under FEX, whose libGL is FEX's thunk to the same Mesa. The
// PC glxgears stays on screen until Stop.
- (void)startOpenGLWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startStatsFollowing:nil];
    NSString *fex = [FEXDirectory stringByAppendingString:@"/usr/bin/FEX"];
    PinguinBenchSettings settings = self.defaultGLXSettings;
    // Mutable: before Steam's runtime is installed, prepare puts the app's x86 root in it.
    NSMutableArray<NSString *> *env = [[[self fexGraphicsEnvironment:YES settings:settings]
                                         arrayByAddingObject:@"LIBGL_DEBUG=verbose"] mutableCopy];
    // The ARM64 programs: none of FEX's libraries.
    NSArray<NSString *> *arm = [@[@"/usr/bin/env"]
        arrayByAddingObjectsFromArray:glx_environment(@"/opt/pinguin/vk", settings)];
    NSArray<NSString *> *gears = @[@"-geometry", @"360x360+247+60"];
    // Bash counts the 10 s: Ubuntu's timeout is a Rust program, whose way of starting another does not work inside the
    // layer yet.
    NSArray<NSString *> *brief = @[@"/usr/bin/bash", @"-c",
                                   @"\"$@\" & p=$!; sleep 10; kill $p; wait $p; echo \"gears ended with $?\"", @"bash"];
    NSArray<NSString *> *armGears = [[arm arrayByAddingObject:@"/opt/pinguin/glxgears"]
        arrayByAddingObjectsFromArray:gears];
    // gldepth reads back whether the depth test works (selftest/gldepth.c).
    NSMutableArray<NSArray<NSString *> *> *clients = [NSMutableArray arrayWithArray:@[
        [arm arrayByAddingObjectsFromArray:@[@"/opt/pinguin/glxinfo", @"-B"]],
        [arm arrayByAddingObject:@"/opt/pinguin/gldepth"],
        [brief arrayByAddingObjectsFromArray:armGears]]];
    [self startX11Clients:clients
                 together:NO
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *root) {
                      if (![self checkGLXSettings:settings root:root]) return NO;
                      // Without FEX or an x86 root, the ARM64 half still runs.
                      NSString *rootfs = nil;
                      if (![self fexInstalled:root]) {
                          [self emit:@"x86 OpenGL not checked: FEX could not be set up"];
                      } else if (!(rootfs = [self testX86Root:root])) {
                          [self emit:@"x86 OpenGL not checked: no x86 root"];
                      } else {
                          if ([rootfs isEqualToString:X86RootPath]) [env setArray:with_x86_root(env)];
                          [self startFEXServer:root env:env group:dispatch_group_create()];
                          [clients addObject:@[fex, @"/opt/pinguin/x86/glxinfo", @"-B"]];
                          [clients addObject:[@[@"/usr/bin/env", @"PINGUIN_VK_STATS=1", fex, @"/opt/pinguin/x86/glxgears"]
                              arrayByAddingObjectsFromArray:gears]];
                      }
                      return YES;
                  }
                     line:line
                   attach:attach];
}

// ---- Diagnostics: short checks an app runs from its settings beside whatever runs (Steam, a game), each program in a
// session of its own, which is killed past the limit. They wait for nothing else and stop nothing else.

static const NSTimeInterval DiagnosticLimit = 20;

static dispatch_queue_t diagnostics_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("pinguin.diagnostics", DISPATCH_QUEUE_SERIAL); });
    return queue;
}

// Runs argv in a session of its own with its output into lines, and kills that session at deadline. The wait status;
// *late says whether it was killed for the deadline.
- (int)diagnose:(NSArray<NSString *> *)argv root:(NSURL *)root env:(NSArray<NSString *> *)env until:(NSDate *)deadline
          lines:(NSMutableArray<NSString *> *)lines late:(BOOL *)late {
    NSMutableData *pid = [NSMutableData dataWithLength:sizeof(int)];
    __block BOOL finished = NO, killed = NO;
    NSObject *guard = [NSObject new];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MAX(deadline.timeIntervalSinceNow, 0.1) * NSEC_PER_SEC)),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @synchronized (guard) {
            if (finished) return;
            killed = YES;
            pinguin_native_signal_session(__atomic_load_n((int *)pid.mutableBytes, __ATOMIC_ACQUIRE), 9);
        }
    });
    int status = [self run:argv root:root x18Raw:NO extraEnv:env directory:@"/home/deck" pid:(int *)pid.mutableBytes
                      sink:^(NSString *line) { @synchronized (lines) { [lines addObject:line]; } }];
    @synchronized (guard) { finished = YES; }
    if (late) *late = killed;
    return status;
}

// Ends a session the diagnostics started: SIGTERM, then SIGKILL after 2 s.
static void end_session(int sid) {
    if (sid <= 0) return;
    pinguin_native_signal_session(sid, 15);
    for (int i = 0; i < 20 && pinguin_native_session_processes(sid) > 0; i++) usleep(100 * 1000);
    if (pinguin_native_session_processes(sid) > 0) pinguin_native_signal_session(sid, 9);
}

// A failed check's program output, for the reason: its last 30 lines, as "diagnostics: <name>: <line>".
- (void)emitLast:(NSArray<NSString *> *)lines as:(NSString *)name {
    NSUInteger from = lines.count > 30 ? lines.count - 30 : 0;
    for (NSUInteger i = from; i < lines.count; i++)
        [self emit:[NSString stringWithFormat:@"diagnostics: %@: %@", name, lines[i]]];
    if (!lines.count) [self emit:[NSString stringWithFormat:@"diagnostics: %@: no output", name]];
}

static NSString *line_starting(NSArray<NSString *> *lines, NSString *prefix) {
    for (NSString *line in lines)
        if ([line hasPrefix:prefix]) return line;
    return nil;
}

- (void)checkFEXWithDone:(void (^)(BOOL ok, NSString *detail, NSTimeInterval seconds))done {
    void (^reply)(BOOL, NSString *, NSTimeInterval) = [done copy];
    dispatch_async(diagnostics_queue(), ^{
        // From when the check starts, not when it was asked for: one waiting behind another keeps its whole time.
        NSDate *began = NSDate.date;
        NSDate *deadline = [began dateByAddingTimeInterval:DiagnosticLimit];
        BOOL ok = NO;
        NSString *detail = nil;
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (!root) {
            detail = @"no JIT, or no guest root";
        } else if (![self fexInstalled:root]) {
            detail = @"FEX could not be set up";
        } else {
            NSArray<NSString *> *env = [self fexEnvironment];
            // FEX needs its server, which it cannot start itself in the layer. The session's own one serves when it runs
            // (Steam's, a game's); else one of the check's own, ended after it.
            NSMutableData *serverPid = nil;
            if (pinguin_native_processes_named("FEXServer") == 0) {
                serverPid = [NSMutableData dataWithLength:sizeof(int)];
                NSString *socket = [self clearFEXServer:root];
                NSString *server = [FEXDirectory stringByAppendingString:@"/usr/bin/FEXServer"];
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    [self run:@[server, @"-f", @"-p", @"30"] root:root x18Raw:NO extraEnv:env directory:@"/home/deck"
                          pid:(int *)serverPid.mutableBytes sink:^(NSString *line) { (void)line; }];
                });
                while (![NSFileManager.defaultManager fileExistsAtPath:socket] && deadline.timeIntervalSinceNow > 0)
                    usleep(100 * 1000);
            }
            NSMutableArray<NSString *> *lines = [NSMutableArray array];
            BOOL late = NO;
            int status = [self diagnose:@[[FEXDirectory stringByAppendingString:@"/usr/bin/FEX"], @"/opt/pinguin/x86hello"]
                                   root:root env:env until:deadline lines:lines late:&late];
            // selftest/x86hello.c writes one line and exits 7.
            NSString *said = line_starting(lines, @"x86 hello");
            ok = !late && status == 7 << 8 && said != nil;
            detail = late ? [NSString stringWithFormat:@"no answer within %.0f s", DiagnosticLimit]
                   : ok   ? said
                          : [NSString stringWithFormat:@"exited with status %d%@", status,
                                                       lines.lastObject ? [@": " stringByAppendingString:lines.lastObject] : @""];
            if (serverPid) end_session(*(int *)serverPid.mutableBytes);
        }
        NSTimeInterval seconds = -began.timeIntervalSinceNow;
        [self emit:[NSString stringWithFormat:@"diagnostics: FEX %@ in %.1f s: %@", ok ? @"works" : @"FAILED", seconds,
                                              detail]];
        dispatch_async(dispatch_get_main_queue(), ^{ if (reply) reply(ok, detail, seconds); });
    });
}

- (void)vulkanDeviceWithDone:(void (^)(NSDictionary<NSString *, NSString *> *info, NSString *error,
                                       NSTimeInterval seconds))done {
    void (^reply)(NSDictionary<NSString *, NSString *> *, NSString *, NSTimeInterval) = [done copy];
    dispatch_async(diagnostics_queue(), ^{
        // From when the check starts, not when it was asked for: one waiting behind another keeps its whole time.
        NSDate *began = NSDate.date;
        NSDate *deadline = [began dateByAddingTimeInterval:DiagnosticLimit];
        NSMutableDictionary<NSString *, NSString *> *info = [NSMutableDictionary dictionary];
        NSString *error = nil;
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (!root || ![self registerHostGraphics]) {
            error = root ? @"the host's graphics could not be set up" : @"no JIT, or no guest root";
        } else {
            NSMutableArray<NSString *> *lines = [NSMutableArray array];
            BOOL late = NO;
            int status = [self diagnose:@[@"/opt/pinguin/vk/vkprobe", @"--device"] root:root
                                    env:@[@"LD_LIBRARY_PATH=/opt/pinguin/vk"] until:deadline lines:lines late:&late];
            // selftest/vkprobe.c --device: "vkprobe device" and key=value fields, tab-separated.
            NSString *line = line_starting(lines, @"vkprobe device\t");
            NSArray<NSString *> *fields = line ? [line componentsSeparatedByString:@"\t"] : @[];
            for (NSUInteger i = 1; i < fields.count; i++) {
                NSRange equals = [fields[i] rangeOfString:@"="];
                if (equals.location != NSNotFound)
                    info[[fields[i] substringToIndex:equals.location]] = [fields[i] substringFromIndex:equals.location + 1];
            }
            if (late) error = [NSString stringWithFormat:@"no answer within %.0f s", DiagnosticLimit];
            else if (!line) error = lines.lastObject ?: [NSString stringWithFormat:@"exited with status %d", status];
        }
        NSTimeInterval seconds = -began.timeIntervalSinceNow;
        [self emit:[NSString stringWithFormat:@"diagnostics: Vulkan %@ in %.1f s: %@", error ? @"FAILED" : @"works",
                                              seconds, error ?: [NSString stringWithFormat:@"%@, %@ %@, Vulkan %@",
                                                                 info[@"deviceName"] ?: @"?", info[@"driverName"] ?: @"?",
                                                                 info[@"driverVersion"] ?: @"?", info[@"apiVersion"] ?: @"?"]]];
        NSDictionary<NSString *, NSString *> *result = [info copy];
        dispatch_async(dispatch_get_main_queue(), ^{ if (reply) reply(result, error, seconds); });
    });
}

- (void)checkOpenGLWithDone:(void (^)(BOOL ok, NSString *renderer, NSString *version, NSTimeInterval seconds))done {
    void (^reply)(BOOL, NSString *, NSString *, NSTimeInterval) = [done copy];
    dispatch_async(diagnostics_queue(), ^{
        // From when the check starts, not when it was asked for: one waiting behind another keeps its whole time.
        NSDate *began = NSDate.date;
        NSDate *deadline = [began dateByAddingTimeInterval:DiagnosticLimit];
        NSString *renderer = nil, *version = nil, *failure = nil;
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (!root || ![self registerHostGraphics]) {
            failure = root ? @"the host's graphics could not be set up" : @"no JIT, or no guest root";
        } else {
            // An X server of the check's own, on a display no session uses and nothing shows: glxinfo needs one.
            NSString *display = @"7";
            // Guest AF_UNIX names live in the layer's table (core/sys_net.c), not in host files: the server is up once
            // a connection to its name is accepted, as for the session's own server.
            const char *x11Name = [@"/tmp/.X11-unix/X" stringByAppendingString:display].UTF8String;
            [NSFileManager.defaultManager removeItemAtPath:[root.path stringByAppendingFormat:@"/tmp/.X%@-lock", display]
                                                     error:NULL];
            [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:@"tmp/.X11-unix"]
                                    withIntermediateDirectories:YES attributes:nil error:NULL];
            NSMutableData *serverPid = [NSMutableData dataWithLength:sizeof(int)];
            NSMutableArray<NSString *> *serverLines = [NSMutableArray array];
            __block int serverStatus = 0;
            __block BOOL serverEnded = NO;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                int status = [self run:@[@"/opt/pinguin/Xtigervnc", [@":" stringByAppendingString:display],
                                         @"-geometry", @"64x64", @"-depth", @"24", @"-fp", @"built-ins",
                                         // Without an RFB port or path, Xtigervnc stops as it starts ("No path or
                                         // port configured for incoming connections"): a path nothing connects to.
                                         @"-SecurityTypes", @"None", @"-rfbport", @"-1",
                                         @"-rfbunixpath", @"/tmp/.pinguin-check-screen", @"-nolisten", @"tcp"]
                                  root:root x18Raw:NO extraEnv:@[] directory:@"/home/deck"
                                   pid:(int *)serverPid.mutableBytes
                                  sink:^(NSString *line) { @synchronized (serverLines) { [serverLines addObject:line]; } }];
                @synchronized (serverLines) { serverStatus = status; serverEnded = YES; }
            });
            int x11 = -1;
            for (;;) {
                x11 = pinguin_native_connect_unix(x11Name);
                BOOL ended;
                @synchronized (serverLines) { ended = serverEnded; }
                if (x11 >= 0 || ended || deadline.timeIntervalSinceNow <= 0) break;
                usleep(100 * 1000);
            }
            if (x11 >= 0) close(x11);
            if (x11 < 0) {
                NSArray<NSString *> *said;
                BOOL ended;
                int status;
                @synchronized (serverLines) { said = [serverLines copy]; ended = serverEnded; status = serverStatus; }
                failure = ended ? [NSString stringWithFormat:@"the check's X server exited with status %d", status]
                                : [NSString stringWithFormat:@"the check's X server did not answer within %.0f s",
                                                             DiagnosticLimit];
                [self emitLast:said as:@"X server"];
            } else {
                // zink on KosmicKrisp, set up as the app's OpenGL sessions set it up.
                NSArray<NSString *> *argv = [[@[@"/usr/bin/env"]
                    arrayByAddingObjectsFromArray:glx_environment(@"/opt/pinguin/vk", self.defaultGLXSettings)]
                    arrayByAddingObjectsFromArray:@[@"/opt/pinguin/glxinfo", @"-B"]];
                NSMutableArray<NSString *> *lines = [NSMutableArray array];
                BOOL late = NO;
                int status = [self diagnose:argv root:root env:@[[@"DISPLAY=:" stringByAppendingString:display]]
                                      until:deadline lines:lines late:&late];
                NSString *(^value)(NSString *) = ^NSString *(NSString *prefix) {
                    NSString *line = line_starting(lines, prefix);
                    return line ? [[line substringFromIndex:prefix.length]
                                      stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] : nil;
                };
                renderer = value(@"OpenGL renderer string:");
                version = value(@"OpenGL version string:") ?: value(@"OpenGL core profile version string:");
                if (late) failure = [NSString stringWithFormat:@"no answer within %.0f s", DiagnosticLimit];
                else if (!renderer || !version) {
                    // The layer's own "pid N (...) exits with status" comes last: the program's reason is before it.
                    NSString *reason = nil;
                    @synchronized (lines) {
                        for (NSString *line in lines.reverseObjectEnumerator)
                            if (![line hasPrefix:@"pid "] && line.length) { reason = line; break; }
                    }
                    failure = [NSString stringWithFormat:@"glxinfo exited with status %d%@", status >> 8 & 0xff,
                                                         reason ? [@": " stringByAppendingString:reason] : @""];
                }
                if (failure) {
                    NSArray<NSString *> *said;
                    @synchronized (lines) { said = [lines copy]; }
                    [self emitLast:said as:@"glxinfo"];
                    @synchronized (serverLines) { said = [serverLines copy]; }
                    [self emitLast:said as:@"X server"];
                }
            }
            end_session(*(int *)serverPid.mutableBytes);
        }
        BOOL ok = failure == nil;
        NSTimeInterval seconds = -began.timeIntervalSinceNow;
        [self emit:[NSString stringWithFormat:@"diagnostics: OpenGL %@ in %.1f s: %@", ok ? @"works" : @"FAILED", seconds,
                                              ok ? [NSString stringWithFormat:@"%@, %@", renderer, version] : failure]];
        // Without an answer, the reason is in renderer's place.
        NSString *shown = ok ? renderer : failure;
        dispatch_async(dispatch_get_main_queue(), ^{ if (reply) reply(ok, shown, version, seconds); });
    });
}

// The guest path of the first installed Godot game whose engine tools/build-godot.sh can stand in for: a program
// ending in "GDPC", its data appended, of the engine's minor version.
- (NSString *)findGodotGame:(NSURL *)root major:(uint32_t)major minor:(uint32_t)minor {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *common = @"/home/deck/.local/share/Steam/steamapps/common";
    for (NSString *folder in [files contentsOfDirectoryAtPath:[root.path stringByAppendingString:common] error:nil]) {
        NSString *game = [common stringByAppendingPathComponent:folder];
        for (NSString *entry in [files contentsOfDirectoryAtPath:[root.path stringByAppendingString:game] error:nil]) {
            if (![entry hasSuffix:@".x86_64"]) continue;
            NSString *program = [game stringByAppendingPathComponent:entry];
            NSFileHandle *file =
                [NSFileHandle fileHandleForReadingAtPath:[root.path stringByAppendingString:program]];
            unsigned long long size = [file seekToEndOfFile];
            if (size < 12) continue;
            [file seekToFileOffset:size - 12];
            NSData *tail = [file readDataOfLength:12];
            uint64_t length = 0;
            if (tail.length != 12 || memcmp((const char *)tail.bytes + 8, "GDPC", 4)) continue;
            memcpy(&length, tail.bytes, 8);
            if (length > size - 12) continue;
            [file seekToFileOffset:size - 12 - length];
            NSData *header = [file readDataOfLength:20];
            uint32_t words[5] = {0};
            if (header.length != 20) continue;
            memcpy(words, header.bytes, 20);  // magic, format, major, minor, patch
            if (words[2] != major || words[3] != minor) {
                [self emit:[NSString stringWithFormat:@"%@ is made with Godot %u.%u, not %u.%u", folder, words[2],
                                                      words[3], major, minor]];
                continue;
            }
            return program;
        }
    }
    return nil;
}

// A Godot game's program is its engine at a fixed low address, which iOS has not, with the game's data appended. A
// position-independent build of the same engine (tools/build-godot.sh) runs that data instead, from a folder beside
// the game holding links to its libraries: Godot looks for them next to its own program. The game's files are not
// changed.
- (NSArray<NSString *> *)prepareGodotGame:(NSURL *)root {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *engine = @"/home/deck/.pinguin-godot/godot-4.7.2.x86_64";
    if (![files fileExistsAtPath:[root.path stringByAppendingString:engine]]) {
        [self emit:@"FAIL Godot game: the engine is not on the phone (ios/tools/device.py --engine)"];
        return nil;
    }
    NSString *program = [self findGodotGame:root major:4 minor:7];
    if (!program) {
        [self emit:@"FAIL Godot game: no installed Godot 4.7 game found"];
        return nil;
    }
    NSString *game = program.stringByDeletingLastPathComponent, *name = program.lastPathComponent;
    NSString *scratch = [@"/home/deck/.pinguin-godot/games/" stringByAppendingString:game.lastPathComponent];
    NSString *dir = [root.path stringByAppendingString:scratch];
    // Only links and a copy of the engine made here; removing a link leaves its target.
    [files removeItemAtPath:dir error:nil];
    [files createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    for (NSString *entry in [files contentsOfDirectoryAtPath:[root.path stringByAppendingString:game] error:nil]) {
        if ([entry isEqualToString:name]) continue;
        [files createSymbolicLinkAtPath:[dir stringByAppendingPathComponent:entry]
                    withDestinationPath:[game stringByAppendingPathComponent:entry] error:nil];
    }
    NSError *error = nil;
    NSString *copy = [dir stringByAppendingPathComponent:name];
    if (![files copyItemAtPath:[root.path stringByAppendingString:engine] toPath:copy error:&error] ||
        ![files setAttributes:@{NSFilePosixPermissions : @0755} ofItemAtPath:copy error:&error]) {
        [self emit:[NSString stringWithFormat:@"FAIL Godot game: %@", error.localizedDescription]];
        return nil;
    }
    [self emit:[NSString stringWithFormat:@"Godot game set up: %@", game.lastPathComponent]];
    return @[[scratch stringByAppendingPathComponent:name], program];
}

// The first installed Godot game, on the rebuilt engine under FEX.
- (void)startGodotGameWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startStatsFollowing:nil];
    // The engine reads this from the app's own environment, once per launch.
    setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
    NSString *fex = [FEXDirectory stringByAppendingString:@"/usr/bin/FEX"];
    NSArray<NSString *> *env = [[self fexVulkanEnvironment] arrayByAddingObject:@"PINGUIN_VK_STATS=1"];
    NSMutableArray<NSArray<NSString *> *> *clients = [NSMutableArray array];  // filled by prepare
    [self startX11Clients:clients
                 together:NO
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *root) {
                      if (![self fexInstalled:root]) {
                          [self emit:@"FAIL Godot game: FEX could not be set up"];
                          return NO;
                      }
                      if (![self prepareFEXRoot:root path:FEXRootPath]) return NO;
                      NSArray<NSString *> *game = [self prepareGodotGame:root];
                      if (!game) return NO;
                      [self startFEXServer:root env:env group:dispatch_group_create()];
                      // A second or two: what a write fault costs here (tests/guest/churncost.c).
                      [clients addObject:@[@"/opt/pinguin/churncost"]];
                      [clients addObject:@[fex, game[0], @"--main-pack", game[1], @"--display-driver", @"x11",
                                           @"--rendering-driver", @"vulkan", @"--resolution",
                                           self->_geometry ?: screen_geometry(), @"--position", @"0,0", @"--audio-driver",
                                           @"ALSA"]];
                      return YES;
                  }
                     line:line
                   attach:attach];
}

// Java on its own, as Minecraft needs it: Mojang's x86 Java 8 under FEX, from the guest's home (ios/tools/device.py
// --java), running a small program that computes, fills the heap from four threads and starts another program.
// Unpacks `name` in the Java folder, if it is there and new; then says whether `needed` is in place.
- (BOOL)prepareJava:(NSURL *)root archive:(NSString *)name folders:(NSArray<NSString *> *)folders
             needed:(NSString *)needed {
    NSURL *dir = [root URLByAppendingPathComponent:@"home/deck/.pinguin-java" isDirectory:YES];
    NSURL *archiveURL = [dir URLByAppendingPathComponent:name];
    NSURL *stamp = [dir URLByAppendingPathComponent:[@".unpacked-" stringByAppendingString:name]];
    NSNumber *size = nil;
    [archiveURL getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
    if (size && ![size.stringValue isEqualToString:[NSString stringWithContentsOfURL:stamp encoding:NSUTF8StringEncoding
                                                                              error:nil]]) {
        [self emit:[@"unpacking " stringByAppendingString:name]];
        // Only what the archive brings: the game's own saves and settings stay.
        for (NSString *old in folders)
            [NSFileManager.defaultManager removeItemAtURL:[dir URLByAppendingPathComponent:old] error:nil];
        if ([self unpack:archiveURL into:dir])
            [size.stringValue writeToURL:stamp atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
    if ([NSFileManager.defaultManager fileExistsAtPath:[dir.path stringByAppendingPathComponent:needed]]) return YES;
    [self emit:[NSString stringWithFormat:@"FAIL Java: %@ is not on the phone (ios/tools/device.py --java)", name]];
    return NO;
}

// Java's own `java` program loads at a fixed address iOS never gives: a position-independent copy of it goes beside it
// (selftest/java_launcher.c).
- (BOOL)prepareJavaLauncher:(NSURL *)root {
    NSString *launcher = [root.path stringByAppendingString:@"/home/deck/.pinguin-java/jre/bin/java-pie"];
    NSFileManager *files = NSFileManager.defaultManager;
    [files removeItemAtPath:launcher error:nil];
    NSError *error = nil;
    if ([files copyItemAtPath:[root.path stringByAppendingString:@"/opt/pinguin/x86/java-launcher"] toPath:launcher
                        error:&error] &&
        [files setAttributes:@{NSFilePosixPermissions : @0755} ofItemAtPath:launcher error:&error])
        return YES;
    [self emit:[NSString stringWithFormat:@"FAIL Java launcher: %@", error.localizedDescription]];
    return NO;
}

- (void)startJavaWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startStatsFollowing:nil];
    setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
    NSString *fex = [FEXDirectory stringByAppendingString:@"/usr/bin/FEX"];
    NSString *java = @"/home/deck/.pinguin-java/jre/bin/java-pie";
    NSArray<NSString *> *env = with_x86_root([self fexEnvironment]);
    NSArray<NSString *> *probe = @[@"-Xmx256m", @"-cp", @"/home/deck/.pinguin-java/probe", @"Probe"];
    NSMutableArray<NSArray<NSString *> *> *clients = [NSMutableArray array];  // filled by prepare
    [self startX11Clients:clients
                 together:NO
                      env:env
                       gl:NO
                  prepare:^BOOL(NSURL *root) {
                      if (![self fexInstalled:root] || ![self x86RootPresent:root] ||
                          ![self prepareJava:root archive:@"java-test.tar" folders:@[@"jre", @"probe"]
                                      needed:@"jre/bin/java"] ||
                          ![self prepareJavaLauncher:root])
                          return NO;
                      [self startFEXServer:root env:env group:dispatch_group_create()];
                      [clients addObject:@[fex, java, @"-version"]];
                      [clients addObject:[[@[fex, java, @"-Xint"] arrayByAddingObjectsFromArray:probe]
                          arrayByAddingObject:@"interpreted"]];
                      [clients addObject:[[@[fex, java] arrayByAddingObjectsFromArray:probe]
                          arrayByAddingObject:@"all done"]];
                      return YES;
                  }
                     line:line
                   attach:attach];
}

// Minecraft 1.7.10 from minecraft.tar (Mojang's own files for x86-64 Linux), on that Java under FEX, its OpenGL passed
// through FEX's thunk to zink. It starts offline under a placeholder name, without an account.

- (BOOL)prepareBench:(NSString *)game root:(NSURL *)root {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *base = [root.path stringByAppendingString:game];
    NSString *bench = [base stringByAppendingString:@"/bench"];
    NSString *world = [root.path stringByAppendingString:@"/opt/pinguin/bench-world"];
    BOOL worldCopy = (self.benchSettings & PinguinBenchWorldCopy) != 0;
    NSURL *input = [self.supportDirectory URLByAppendingPathComponent:@"BenchWorldInput"];
    if (worldCopy) world = [input URLByAppendingPathComponent:@"world"].path;
    NSError *error = nil;
    [files removeItemAtPath:[base stringByAppendingString:@"/bench-template"] error:nil];
    [files removeItemAtPath:bench error:nil];
    [files createDirectoryAtPath:[bench stringByAppendingString:@"/saves"] withIntermediateDirectories:YES attributes:nil
                           error:nil];
    NSString *save = [bench stringByAppendingString:worldCopy ? @"/saves/Replay" : @"/saves/Pinguin Port"];
    if (![files copyItemAtPath:world toPath:save error:&error]) {
        [self emit:[NSString stringWithFormat:@"FAIL bench: copying the bench world: %@", error.localizedDescription]];
        return NO;
    }
    if (worldCopy) {
        NSString *original = [NSString stringWithContentsOfURL:[input URLByAppendingPathComponent:@"options.txt"]
                                                     encoding:NSUTF8StringEncoding error:&error];
        if (original) {
            NSMutableArray *options = [NSMutableArray array];
            for (NSString *line in [original componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
                if (line.length && ![line hasPrefix:@"lang:"] &&
                    ![line hasPrefix:@"pauseOnLostFocus:"] && ![line hasPrefix:@"fullscreen:"]) [options addObject:line];
            }
            [options addObjectsFromArray:@[@"lang:en_US", @"pauseOnLostFocus:false", @"fullscreen:false", @""]];
            if ([[options componentsJoinedByString:@"\n"] writeToFile:[bench stringByAppendingString:@"/options.txt"]
                                                           atomically:YES encoding:NSUTF8StringEncoding error:&error]) return YES;
        }
        [self emit:[NSString stringWithFormat:@"FAIL bench: preparing replay options: %@", error.localizedDescription]];
        return NO;
    }
    // The player's usual settings, with the GUI scale the bench's clicks expect, no pause when the window loses focus,
    // and no music (which plays at random).
    NSString *options = @"invertYMouse:false\nmouseSensitivity:0.5\nfov:0.575\ngamma:1.0\nsaturation:0.0\n"
                        @"renderDistance:8\nguiScale:2\nparticles:1\nbobView:true\nanaglyph3d:false\nadvancedOpengl:false\n"
                        @"maxFps:260\ndifficulty:2\nfancyGraphics:false\nao:2\nclouds:false\n"
                        @"resourcePacks:[]\nlastServer:\nlang:en_US\nsnooperEnabled:false\nfullscreen:false\n"
                        @"enableVsync:false\npauseOnLostFocus:false\nshowInventoryAchievementHint:false\n"
                        @"mipmapLevels:0\nanisotropicFiltering:1\nforceUnicodeFont:false\nsoundCategory_master:1.0\n"
                        @"soundCategory_music:0.0\n";
    options = [options stringByAppendingString:self.benchSettings & PinguinBenchNoFramebuffer
                                              ? @"fboEnable:false\n" : @"fboEnable:true\n"];
    return [options writeToFile:[bench stringByAppendingString:@"/options.txt"] atomically:YES
                       encoding:NSUTF8StringEncoding error:nil];
}

- (void)startMinecraftWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    BOOL bench = self.benchMinecraft;
    void (^clientExit)(int) = nil;
    if (bench) clientExit = self.benchClientDidExit;
    self.benchClientDidExit = nil;
    PinguinBenchSettings settings = bench ? self.benchSettings : self.defaultGLXSettings;
    pinguin_profile_set_pc_sampling(!(settings & PinguinBenchNoPCSampling));
    pinguin_jit_trace_compiler(bench && (settings & PinguinBenchQuayTrace));
    pinguin_vk_set_pass_options(bench && (settings & PinguinBenchPassTrace), bench && (settings & PinguinBenchDepthPredict));
    NSInteger benchRate = bench ? self.benchFrameRate : 0;
    self.benchMinecraft = NO;
    [self startStatsFollowing:nil];
    setenv("PINGUIN_NATIVE_LOG_EXITS", "1", 1);
    NSString *fex = [FEXDirectory stringByAppendingString:@"/usr/bin/FEX"];
    NSString *home = @"/home/deck/.pinguin-java", *game = [home stringByAppendingString:@"/mc1710"];
    NSMutableArray<NSString *> *env = [with_x86_root([self fexGraphicsEnvironment:YES settings:settings]) mutableCopy];
    // Java hands a fault it cannot explain to whoever caught its signal before it: with the crash helper preloaded,
    // that dies without Java's own report, which names the compiled method and its instructions.
    [env removeObject:X86CrashPreload];
    [env addObject:@"PINGUIN_VK_STATS=1"];
    long width = screen_width(), height = screen_height();
    if (bench) {
        if (self.benchRenderSize.width > 0 && self.benchRenderSize.height > 0) {
            width = (long)self.benchRenderSize.width;
            height = (long)self.benchRenderSize.height;
        }
        [env addObject:[NSString stringWithFormat:@"PINGUIN_DISPLAY_HZ=%ld", (long)benchRate]];
        if (settings & PinguinBenchPushDescriptors) [env addObject:@"PINGUIN_ZINK_PUSH_DESCRIPTORS=1"];
        if (settings & PinguinBenchEagerReadback) [env addObject:@"PINGUIN_VK_EAGER_READBACK=1"];
        _geometry = [NSString stringWithFormat:@"%ldx%ld", width, height];
    }
    NSMutableArray<NSArray<NSString *> *> *clients = [NSMutableArray array];  // filled by prepare
    [self startX11Clients:clients
                 together:YES
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *root) {
                      if (bench) [self emit:[NSString stringWithFormat:@"bench settings: Mesa %@, async present %@, "
                                               "descriptor pools %@, fast call timing %@, cap %ld, guest PC sampling %@, "
                                               "frame generation %@",
                          settings & PinguinBenchMesa ? @"comparison" : @"stock",
                          settings & PinguinBenchAsyncPresent ? @"on" : @"off",
                          settings & PinguinBenchPushDescriptors ? @"off" : @"on",
                          settings & PinguinBenchLightCounters ? @"off" : @"on", (long)benchRate,
                          pinguin_profile_pc_sampling() ? @"on" : @"off",
                          settings & PinguinBenchFrameGeneration
                              ? @"performance, balanced, quality and off in turn, 5 s each" : @"off"]];
                      if (![self checkGLXSettings:settings root:root] ||
                          ![self fexInstalled:root] || ![self x86RootPresent:root] ||
                          ![self prepareJava:root archive:@"java-test.tar" folders:@[@"jre", @"probe"]
                                      needed:@"jre/bin/java"] ||
                          ![self prepareJavaLauncher:root] ||
                          ![self prepareJava:root archive:@"minecraft.tar"
                                     folders:@[@"mc1710/libraries", @"mc1710/natives", @"mc1710/assets"]
                                      needed:@"mc1710/client.jar"])
                          return NO;
                      NSString *at = [root.path stringByAppendingString:game];
                      // Outside the bench, mc1710/launch-play.json says what to run when it is there: the player's own
                      // setup, such as a client jar with a mod like OptiFine merged in. The bench always runs
                      // launch.json, Mojang's own jars, so its runs stay comparable from one build to the next.
                      NSData *data = bench ? nil : [NSData dataWithContentsOfFile:[at stringByAppendingString:@"/launch-play.json"]];
                      if (data) [self emit:@"Minecraft: launching the player's setup (launch-play.json)"];
                      else data = [NSData dataWithContentsOfFile:[at stringByAppendingString:@"/launch.json"]];
                      NSDictionary *launch = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
                      NSMutableArray<NSString *> *jars = [NSMutableArray array];
                      for (NSString *jar in launch[@"classpath"])
                          [jars addObject:[game stringByAppendingPathComponent:jar]];
                      if (!jars.count) {
                          [self emit:@"FAIL Minecraft: launch.json does not say what to run"];
                          return NO;
                      }
                      NSString *world = [game stringByAppendingString:bench ? @"/bench" : @"/game"];
                      if (bench && ![self prepareBench:game root:root]) return NO;
                      [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingString:world]
                                              withIntermediateDirectories:YES attributes:nil error:nil];
                      [self startFEXServer:root env:env group:dispatch_group_create()];
                      NSInteger maxMB = bench ? 1024 : [NSUserDefaults.standardUserDefaults integerForKey:PinguinMinecraftMemoryMBKey];
                      if (maxMB <= 0) {
                          NSNumber *profileMB = [launch[@"memoryMB"] isKindOfClass:NSNumber.class] ? launch[@"memoryMB"] : nil;
                          maxMB = profileMB.integerValue > 0 ? profileMB.integerValue : PinguinMinecraftDefaultMemoryMB();
                      }
                      maxMB = MIN(MAX(maxMB, 512), PinguinMinecraftMaxMemoryMB());
                      NSInteger minMB = MIN(512, maxMB / 2);
                      [self emit:[NSString stringWithFormat:@"Minecraft: JVM heap %ld-%ld MiB (G1GC)",
                                                            (long)minMB, (long)maxMB]];
                      NSMutableArray<NSString *> *java = [NSMutableArray arrayWithObjects:
                          fex, [home stringByAppendingString:@"/jre/bin/java-pie"],
                          [NSString stringWithFormat:@"-Xms%ldm", (long)minMB],
                          [NSString stringWithFormat:@"-Xmx%ldm", (long)maxMB],
                          @"-XX:+UseG1GC", @"-XX:MaxGCPauseMillis=15",
                          @"-XX:+UnlockExperimentalVMOptions", @"-XX:G1NewSizePercent=20",
                          @"-XX:G1ReservePercent=15", @"-XX:InitiatingHeapOccupancyPercent=45", nil];
                      if (!bench && [launch[@"jvmArgs"] isKindOfClass:NSArray.class]) {
                          for (id arg in launch[@"jvmArgs"])
                              if ([arg isKindOfClass:NSString.class]) [java addObject:arg];
                      }
                      if (bench && (settings & PinguinBenchQuayTrace)) {
                          [java addObjectsFromArray:@[@"-XX:+PrintGC", @"-XX:+PrintGCTimeStamps",
                                                      @"-XX:+PrintGCDateStamps", @"-XX:+PrintGCApplicationStoppedTime"]];
                          BOOL worldCopy = (settings & PinguinBenchWorldCopy) != 0;
                          if (worldCopy) [java addObject:@"-Dpinguin.bench.trackPlayer=true"];
                          NSString *agent = [game stringByAppendingPathComponent:worldCopy ? @"world-trace.jar" : @"quay-trace.jar"];
                          if ([NSFileManager.defaultManager fileExistsAtPath:[root.path stringByAppendingString:agent]])
                              [java addObject:[NSString stringWithFormat:@"-javaagent:%@=%@", agent, game]];
                          else if (worldCopy) {
                              [self emit:@"FAIL bench: missing world-trace.jar"];
                              return NO;
                          } else
                              [self emit:@"quay trace: missing quay-trace.jar, recording JVM pauses only"];
                      }
                      [java addObjectsFromArray:@[
                                           [@"-Djava.library.path=" stringByAppendingString:
                                               [game stringByAppendingString:@"/natives"]],
                                           @"-Dorg.lwjgl.util.Debug=true",
                                           [@"-XX:ErrorFile=" stringByAppendingString:
                                               [game stringByAppendingString:@"/hs_err.log"]], @"-cp", [jars componentsJoinedByString:@":"],
                                           launch[@"mainClass"], @"--username", @"Pinguin", @"--version", @"1.7.10",
                                           @"--gameDir", world, @"--assetsDir", [game stringByAppendingString:@"/assets"],
                                           @"--assetIndex", launch[@"assetIndex"],
                                           @"--uuid", @"00000000000000000000000000000000", @"--accessToken", @"0",
                                           @"--userProperties", @"{}", @"--userType", @"legacy",
                                           @"--width", @(width).stringValue, @"--height", @(height).stringValue]];
                      [clients addObject:java];
                      return YES;
                  }
                     line:line
                   attach:attach
               clientExit:clientExit];
}

// The PC's own vkcube through FEX and its Vulkan thunk: Steam's runtime's, or before Steam installs it the one in the
// app's x86 root. FEX's helper is the first client; vkcube starts 1.5 s later (the helper is ready within 0.1 s on the
// phone).
- (void)startX86CubeWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startStatsFollowing:nil];
    NSString *bin = [FEXDirectory stringByAppendingString:@"/usr/bin/"];
    // Mutable, so prepare can switch both to the app's x86 root.
    NSMutableArray<NSString *> *cube = [@[[bin stringByAppendingString:@"FEX"],
                                          [FEXRootPath stringByAppendingString:@"/usr/bin/vkcube"],
                                          @"--wsi", @"xcb", @"--width", @"360", @"--height", @"360"] mutableCopy];
    NSMutableArray<NSString *> *env = [[[self fexVulkanEnvironment] arrayByAddingObject:@"PINGUIN_VK_STATS=1"] mutableCopy];
    [self startX11Clients:@[@[[bin stringByAppendingString:@"FEXServer"], @"-f", @"-p", @"60"], cube]
                 together:YES
                      env:env
                       gl:YES
                  prepare:^BOOL(NSURL *root) {
                      if (![self fexInstalled:root]) {
                          [self emit:@"FAIL x86 cube: FEX could not be set up"];
                          return NO;
                      }
                      NSString *rootfs = [self testX86Root:root];
                      if (!rootfs) return NO;
                      if ([rootfs isEqualToString:X86RootPath]) {
                          cube[1] = [X86ToolsPath stringByAppendingString:@"/bin/vkcube"];
                          [env setArray:with_x86_tools(env)];
                      }
                      [self clearFEXServer:root];
                      return YES;
                  }
                     line:line
                   attach:attach];
}

- (void)startGearsWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startX11Clients:@[@[@"/opt/pinguin/es2_info"],
                            @[@"/opt/pinguin/es2gears_x11", @"-geometry", @"420x420+217+30"]]
                      env:@[@"LD_LIBRARY_PATH=/opt/pinguin/gl"] gl:YES line:line attach:attach];
}

@end
