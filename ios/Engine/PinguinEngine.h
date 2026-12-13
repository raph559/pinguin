#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>

// The X screen's size for a render scale in percent; 0 for the Render setting's (NSUserDefaults "renderScale", a
// percent that need not be whole: DLSS's presets are 77, 66.7, 58, 50 and 33.3).
CGSize PinguinRenderSize(CGSize target, NSInteger percent);
CGSize PinguinRenderSizeAt(CGSize target, double percent);  // the same for any percent
// Frame generation while playing (the app's Frame gen setting: NSUserDefaults "frameGeneration"), on any screen: a game
// then draws at the screen's rate divided by the multiplier (PINGUIN_DISPLAY_HZ) and the app makes the other frames, between
// each two of the game's (on a 60 Hz screen, x2 has the game draw 30).
BOOL PinguinFrameGeneration(void);
// Its preset (NSUserDefaults PinguinFrameGenerationPresetKey): 0 performance (the default), 1 balanced, 2 quality.
extern NSString *const PinguinFrameGenerationPresetKey;
NSInteger PinguinFrameGenerationPreset(void);
// Its multiplier (NSUserDefaults PinguinFrameGenerationMultiplierKey): the frames shown for each of the game's, 2 (the
// default), 3 or 4; or 0, auto: from 2, the app adds frames when the game falls short of the screen's rate, and tries
// fewer again later (Screen useMultiplier:).
extern NSString *const PinguinFrameGenerationMultiplierKey;
NSInteger PinguinFrameGenerationMultiplier(void);
// The frames a second the screen is to show (the FPS button, NSUserDefaults "maxFps"): the screen's highest, or 80, 60
// or 30 (ProMotion's rates: asked for 90, iOS gave 80). Without frame generation a game draws at most that many; with
// it, that divided by the multiplier, and the app makes the rest.
NSInteger PinguinShownRate(void);
// The rate shown that the latest game launchSteamGame started, and which still runs, is paced for; 0 when none runs.
// The screen refreshes at it without frame generation (Screen).
NSInteger PinguinGameShownRate(void);
// A new rate shown for the games running (Screen's useShownRate: without frame generation, a cap changed mid-game).
void PinguinSetGameShownRate(NSInteger rate);
// The frames shown for each of the game's at `shown` a second: the multiplier (0, auto, counts as its start, 2), but no
// more than keeps the game at 10 a second or more (guest pacing starts there): x3 at most for 30 shown.
NSInteger PinguinFactor(NSInteger shown, NSInteger multiplier);
// The game's rate for that, rounded up: with x3 for 80 shown the game is paced to 27 and the screen holds it at 26.7;
// paced to 26, a frame would be shown twice now and then.
NSInteger PinguinGameRate(NSInteger shown, NSInteger factor);
// Low input lag (NSUserDefaults PinguinLowInputLagKey, on unless set off), read when each program starts (a game
// launchSteamGame starts takes it as set then, not as it was when the session started): an OpenGL game
// waits for its frame's turn at the end of its swap, before it reads input for the next frame (zink's flushsync),
// rather than on zink's flush thread after the present, where the game had drawn its next frame with older input.
extern NSString *const PinguinLowInputLagKey;
BOOL PinguinLowInputLag(void);
// The short screen queue (NSUserDefaults PinguinShortScreenQueueKey, on unless set off): the game's schedule moves
// later when 3 or more shown frames wait ahead of its frames with at least 50 ms of excess wait (Screen watchQueue:).
extern NSString *const PinguinShortScreenQueueKey;
BOOL PinguinShortScreenQueue(void);
// Minecraft's maximum JVM heap in MiB (NSUserDefaults PinguinMinecraftMemoryMBKey): 0 for automatic (2048 MiB on
// >= 8 GB devices, 1536 on 6 GB, 768 otherwise), or an explicit limit in MiB up to the device's Jetsam ceiling
// (PinguinMinecraftMaxMemoryMB); read when Minecraft starts.
extern NSString *const PinguinMinecraftMemoryMBKey;
NSInteger PinguinMinecraftDefaultMemoryMB(void);
NSInteger PinguinMinecraftMaxMemoryMB(void);
NSInteger PinguinMinecraftMemoryMB(void);

typedef NS_OPTIONS(NSUInteger, PinguinBenchSettings) {
    PinguinBenchLightCounters = 1 << 0,
    PinguinBenchAsyncPresent = 1 << 1,
    PinguinBenchPushDescriptors = 1 << 2,  // zink with push descriptors, as before build 198 (pools by default)
    PinguinBenchEagerReadback = 1 << 4,
    PinguinBenchMesa = 1 << 5,
    PinguinBenchNoFramebuffer = 1 << 6,
    PinguinBenchQuayTrace = 1 << 7,
    PinguinBenchWorldCopy = 1 << 8,
    PinguinBenchNoPCSampling = 1 << 10,
    PinguinBenchPassTrace = 1 << 11,
    PinguinBenchDepthPredict = 1 << 12,
    PinguinBenchFrameGeneration = 1 << 13,  // the screen makes a frame between each two (FrameGen.h); set by the app
};

// What a game launchSteamGame started does while it loads (PinguinEngine.steamGameLoad), for the app to show until the
// game draws. Rates are over the time since the previous steamGameLoad, and 0 on the first.
@interface PinguinGameLoad : NSObject
@property(nonatomic, readonly) NSTimeInterval seconds;         // since launchSteamGame
@property(nonatomic, readonly, copy) NSString *window;         // the first window that appeared since, or nil
@property(nonatomic, readonly) double megabytesRead;           // what the game read from files so far
@property(nonatomic, readonly) double megabytesPerSecond;      // what it reads from files
@property(nonatomic, readonly) double blocksPerSecond;         // x86 blocks FEX compiles for it: code run the first time
@property(nonatomic, readonly) double cores;                   // the processor it uses, in cores
@property(nonatomic, readonly, copy) NSString *busiestThread;  // the name of its thread that used the most, or nil
@property(nonatomic, readonly) double busiestCores;            // what that thread used, in cores
@property(nonatomic, readonly, copy) NSString *summary;        // all of it in one English line
@end

// Runs Linux programs from the bundled NativeRoot through Pinguin. Output lines are prefixed "PINGUIN " and go to
// `line` on the main queue and to a log file in Application Support/Pinguin.
@interface PinguinEngine : NSObject
// The M1 self-test and the host register probes (NativeSelfTest.log).
- (void)runSelfTestWithLine:(void (^)(NSString *line))line done:(void (^)(void))done;
// Ends the running session (SIGKILL to every guest process) so another can start in the same launch: the JIT
// region authorized at the first run stays usable.
- (void)stopWithDone:(void (^)(void))done;
// Xtigervnc with xdemineur (NativeSession.log). `attach` receives the X server's RFB socket on the main queue.
- (void)startMinesWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with matchbox-window-manager, Mines, GL gears and xmessage running together (NativeSession.log).
- (void)startDesktopWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with es2_info and es2gears_x11 drawing through ANGLE (NativeSession.log).
- (void)startGearsWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with vkcube drawing through KosmicKrisp (NativeSession.log).
- (void)startCubeWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with the PC (x86-64) vkcube run by FEX through its Vulkan thunk (NativeSession.log).
- (void)startX86CubeWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with glxinfo and glxgears on OpenGL through Mesa's zink and KosmicKrisp, as ARM64 and then as PC programs
// under FEX through its OpenGL thunk (NativeSession.log).
- (void)startOpenGLWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with the first installed Godot game, run by a position-independent build of its engine under FEX
// (NativeSession.log).
- (void)startGodotGameWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Mojang's x86 Java 8, from the guest's home, run by FEX: its version, then a small program interpreted and compiled
// (NativeSession.log).
- (void)startJavaWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Minecraft 1.7.10, as a Linux PC runs it, on that Java (NativeSession.log).
- (void)startMinecraftWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// The next Minecraft start is a bench: its game folder is mc1710/bench, with a fresh copy of the bench world
// and fixed options.
@property(nonatomic) BOOL benchMinecraft;
// Invoked on the client's runner queue with the Linux wait status, only for the next Minecraft bench.
@property(nonatomic, copy) void (^benchClientDidExit)(int status);
@property(nonatomic, readonly) BOOL hasRunningGuests;
// Whether this process can run guest programs: a debugger is attached (Launch with JIT), or it authorised the code
// memory before it left, or a program already ran. Does not wait; while the debugger is still authorising the code
// memory it says YES, and checkJIT: gives the final answer.
@property(nonatomic, readonly) BOOL jitAvailable;
// jitAvailable once the code memory reserved as the app opened is authorised or refused; done runs on the main queue.
// Starts that authorisation if it has not started.
- (void)checkJIT:(void (^)(BOOL available))done;
// YES before the first engine is made: init does not start the code memory's authorisation, which stops the whole
// process while StikDebug answers (2.5 to 3 s, no frame drawn), and the app calls prepareCodeMemory once its first
// frame is on screen. Call it within seconds: until it is asked, StikDebug runs a core flat out, and iOS kills it after
// about 48 s. checkJIT:, and a game's start, begin it too if it has not begun.
+ (void)setPreparesCodeMemoryLater:(BOOL)later;
// Reserves the code memory and asks the debugger to authorise it, once a launch; returns at once.
- (void)prepareCodeMemory;
@property(nonatomic) PinguinBenchSettings benchSettings;
@property(nonatomic) NSInteger benchFrameRate;
@property(nonatomic) CGSize benchRenderSize;
- (PinguinBenchSettings)defaultGLXSettings;
// Application Support/Pinguin, where the logs are.
- (NSURL *)supportDirectory;
// Downloads and unpacks Valve's ARM64 Linux Steam client into the guest's home (SteamInstall.log). Runs no guest
// code, so it does not use the launch's single JIT authorization.
- (void)installSteamWithLine:(void (^)(NSString *line))line done:(void (^)(NSString *error))done;
- (BOOL)steamInstalled;
// The X screen size Steam gets, "WIDTHxHEIGHT"; nil for the Steam Deck's 1280x800.
@property(nonatomic, copy) NSString *steamGeometry;
// Steam's Deck interface (-gamepadui -steamdeck) in place of its desktop one, from the next startSteam.
@property(nonatomic) BOOL steamDeckInterface;
// Steam's web helper (Chromium) draws with OpenGL on zink instead of on the CPU (-cef-disable-gpu), from the next
// startSteam.
@property(nonatomic) BOOL steamWebHelperGPU;
// More arguments for the Steam client, after Pinguin's, from the next startSteam; e.g. @[@"-steamos3"].
@property(nonatomic, copy) NSArray<NSString *> *steamArguments;
// More Chromium switches for Steam's web helper, after Pinguin's, from the next startSteam; e.g.
// @[@"--enable-low-end-device-mode"]. Chromium keeps the last of a repeated switch: --disable-features given here
// replaces Pinguin's MediaRouter,OptimizationHints,Translate, so list those again. No switch may hold a space.
@property(nonatomic, copy) NSArray<NSString *> *steamWebHelperFlags;
// Starts Steam without its web helper (Chromium, the whole interface), from the next startSteam: each time the client
// launches it, a silent stand-in runs in its place. For finding out what the client does without it.
@property(nonatomic) BOOL steamWebHelperOff;
// Xtigervnc (at steamGeometry) with matchbox and the Steam client (NativeSession.log; Steam's own logs in its logs/ folder).
- (void)startSteamWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// A session for launchSteamGame without the Steam client: Xtigervnc (at steamGeometry, or the screen's size) with
// matchbox, FEXServer and the redirects that run Steam's x86 launch chain through FEX, as startSteam sets them up.
// Nothing serves Steamworks then: a game whose SteamAPI_Init must succeed (most with Steam DRM) quits or asks for Steam.
- (void)startSteamGameSessionWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// A guest folder holding a Steam client library (steamclient.so) for that session. When set, the session points
// ~/.steam/sdk64 at it (replacing the link there) and, while its X server runs, names that server's guest pid in
// ~/.steam/steam.pid, where Steamworks looks for a running client; the file is removed when the session ends. nil:
// sdk64 stays as it is, and the session has no steam.pid (one left by an earlier session is removed).
@property(nonatomic, copy) NSString *steamClientDirectory;
// The 32-bit counterpart of steamClientDirectory: a guest folder holding a 32-bit steamclient.so. When set in a
// session without the Steam client, ~/.steam/sdk32 points at it instead of Steam's linux32 (and enables
// ~/.steam/steam.pid as steamClientDirectory does). nil leaves sdk32 as it is.
@property(nonatomic, copy) NSString *steamClientDirectory32;
// Serves AF_UNIX stream connections at a guest path (absolute, no symlinks): each guest connect() there gets a
// connected socket, and accept receives the host end (blocking; the caller closes it). accept runs on the connecting
// guest's thread before its connect() returns, so it should hand the fd off. No file appears at the path, and
// descriptors sent over these connections are not passed. Lasts across sessions. NO when the path is served or bound.
- (BOOL)listenGuestUnixPath:(NSString *)guestPath accept:(void (^)(int fd))accept;
// Stops serving the path; returns once no accept call for it runs. Connections already made stay open.
- (void)stopGuestUnixPath:(NSString *)guestPath;
// Hands a steam:// URL to the running Steam client, as `steam <url>` does on Linux when a client already runs: one
// line in ~/.steam/steam.pipe. E.g. steam://rungameid/<appid>, steam://install/<appid>, steam://open/bigpicture,
// steam://open/main. NO when no client reads the pipe, or the URL holds a single quote or a line break.
- (BOOL)openSteamURL:(NSString *)url;
// Runs a command of the running client's console through its pipe, as `steam +<command> <arguments>` does on Linux:
// the client runs the commands a user may type there, without its interface. The client must be past its start (it
// answers "not allowed yet" before). NO when no client reads the pipe, the command is not a plain name, or an
// argument is empty, starts with + or -, or holds a single quote or a line break.
- (BOOL)runSteamConsoleCommand:(NSString *)command arguments:(NSArray<NSString *> *)arguments;
// Starts installing an app to the default library folder (console command app_install). The download shows in
// steamapps/appmanifest_<appid>.acf and runs without the web helper. The client takes the command only while its
// interface runs, so when the helper is left out and the client does not take it within 8 s, the helper comes back
// until the interface has signed in, the command goes again, and the helper is left out again. done runs on the main
// queue with whether the client took it (its console_log.txt says ExecCommandLine ... app_install); about 30 s with
// the helper brought back. The session log says each step.
- (void)installSteamApp:(NSUInteger)appid done:(void (^)(BOOL started))done;
// installSteamApp:done: without done; NO when no client runs.
- (BOOL)installSteamApp:(NSUInteger)appid;
// Has the running Steam client bring its window up, as a bare `steam` does on Linux (e.g. after -silent).
- (BOOL)showSteamWindow;
// Asks the running Steam client to quit, as `steam -shutdown` does on Linux. A client ended any other way starts
// next time with "didn't shutdown cleanly" and checks for an update.
- (BOOL)shutdownSteam;
// shutdownSteam, then waits up to limit seconds for the client to close its pipe. done runs on the main queue, with
// whether the client quit.
- (void)shutdownSteamWaiting:(NSTimeInterval)limit done:(void (^)(BOOL exited))done;
// Whether a Steam client has its pipe open, which it does from early in its start until it quits.
- (BOOL)steamClientRunning;
// Starts a game of the Steam session itself, with the environment the client gives the games it starts (SteamAppId,
// SteamGameId, SteamClientLaunch, ...) and the client's display and libraries, so it works without the client's
// interface. installDir is the folder under steamapps/common (appinfo's installdir) or a full guest path; executable,
// and directory when given, are relative to it (a launch option's executable and workingdir); the folder itself is
// the working directory otherwise. An x86 program runs through FEX. exit runs on the main queue when the game's
// process ends, with its wait status (-1 when the session stopped before it started). NO, after saying why in the log,
// when neither the Steam client nor startSteamGameSession runs in this session, or a path is missing or steps up with "..".
- (BOOL)launchSteamGame:(NSUInteger)appid installDir:(NSString *)installDir executable:(NSString *)executable
              arguments:(NSArray<NSString *> *)arguments directory:(NSString *)directory
                   exit:(void (^)(int status))exit;
// Whether a game launchSteamGame started still runs.
@property(nonatomic, readonly) BOOL steamGameRunning;
// What the game launchSteamGame started last does now (PinguinGameLoad); nil once it ended. Meant to be called about
// once a second, from any queue, while the game has drawn nothing yet.
- (PinguinGameLoad *)steamGameLoad;
// Ends the games launchSteamGame started and every process they started: SIGTERM, then SIGKILL after 5 s. done runs
// on the main queue once they ended (YES) or 10 s passed (NO). NO, without calling done, when none runs.
- (BOOL)stopSteamGameWithDone:(void (^)(BOOL ended))done;
// Whether the Steam client is signed in to Steam's servers, from its connection log (connection_log.txt).
@property(nonatomic, readonly) BOOL steamSignedIn;
// Runs on the main queue each time steamSignedIn changes.
@property(nonatomic, copy) void (^steamSignInChanged)(BOOL signedIn);
// The web helper runs from the start, as the client's sign-in waits for its interface, and the engine ends it
// (stopSteamWebHelper) once the client is signed in and the interface has finished signing in, or 15 s after the
// client signed in. From the next startSteam; steamWebHelperOff, which leaves it out from the start, comes first.
@property(nonatomic) BOOL steamWebHelperUntilSignedIn;
// Has the client run its real web helper again, for its interface (store, friends, an install, a new sign-in): the
// stand-in ends as a killed helper does, within a second, and the client starts the helper as it starts one that
// died. stopSteamWebHelper leaves it out again.
- (void)restoreSteamWebHelper;
// Ends Steam's running web helper; when the client launches it again, the silent stand-in runs instead
// (steamWebHelperOff). Returns how many web helper processes it ended.
- (int)stopSteamWebHelper;
// Runs a small x86-64 program through the FEX-Emu that Steam installed, inside the guest root (NativeFEXTest.log).
- (void)runFEXTestWithLine:(void (^)(NSString *line))line done:(void (^)(void))done;
// Checks the guest's Vulkan on KosmicKrisp: lists the GPU and has it fill a buffer, then runs the PC's
// vulkaninfo through FEX's Vulkan thunk if FEX is installed (NativeVulkanTest.log).
- (void)runVulkanTestWithLine:(void (^)(NSString *line))line done:(void (^)(void))done;
// Diagnostics for an app's settings: each runs a small program in a session of its own beside whatever runs (Steam, a
// game, or nothing), stops nothing, and takes at most about 20 s from when it starts, past which it is killed and the
// check fails. They run one after another; a check asked for while another runs starts, and counts its time, once that
// one is over. done runs on the main queue with the seconds the check itself took; one line goes to the open log. They
// need the JIT authorised.
// FEX: an x86-64 program without libraries (selftest/x86hello.c) through FEX, with the session's FEXServer when one
// runs, else one of its own that it ends. detail is the line the program wrote, or why it failed.
- (void)checkFEXWithDone:(void (^)(BOOL ok, NSString *detail, NSTimeInterval seconds))done;
// Vulkan: the first GPU the guest is given (vkprobe --device), with the keys deviceName, driverName, driverInfo
// (VkPhysicalDeviceDriverProperties), driverVersion and apiVersion ("1.3.x"), each left out when the driver gives it
// empty. error is nil when the device was read.
- (void)vulkanDeviceWithDone:(void (^)(NSDictionary<NSString *, NSString *> *info, NSString *error,
                                       NSTimeInterval seconds))done;
// OpenGL: GL_RENDERER and GL_VERSION from zink on KosmicKrisp (glxinfo -B, ARM64), on an X server of its own that
// nothing shows. When it fails, renderer holds the reason and version is nil.
- (void)checkOpenGLWithDone:(void (^)(BOOL ok, NSString *renderer, NSString *version, NSTimeInterval seconds))done;
// The test ios/tools/device.py asked to run as the app opens ("fextest", "selftest", "vktest", "vkcube", "x86cube", "opengl" or "godot"), once; nil otherwise.
- (NSString *)takeAutorun;
// Logs every guest process and thread with the syscall it is in (to the open log).
- (void)dumpState;
// Dumps the next four frames a Vulkan or OpenGL game shows (pinguin_native_dump_frame): every render pass sampled,
// the attachments as PNG files while memory lasts, frame.txt with the passes of each frame in order and samples.txt, in
// Application Support/Pinguin/FrameDumps/<date and time>. The folder's path, or nil when a dump is already under way;
// the log says when it is written ("frame dump: ...").
- (NSString *)dumpNextFrame;
// Writes a line from the app shell to the open log.
- (void)record:(NSString *)line;
@end
