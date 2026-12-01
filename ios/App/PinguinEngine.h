#import <Foundation/Foundation.h>

// Runs Linux programs from the bundled NativeRoot through Pinguin. Output lines are prefixed "MD NATIVE " and go to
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
// Xtigervnc with vkcube drawing through MoltenVK (NativeSession.log).
- (void)startCubeWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with the PC (x86-64) vkcube run by FEX through its Vulkan thunk (NativeSession.log).
- (void)startX86CubeWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with glxinfo and glxgears on OpenGL through Mesa's zink and MoltenVK, as ARM64 and then as PC programs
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
// The next Minecraft start is a bench (Bench.h): its game folder is mc1710/bench, with a fresh copy of the bench world
// (the newest world when the first bench ran, kept in mc1710/bench-template) and fixed options.
@property(nonatomic) BOOL benchMinecraft;
// Application Support/Pinguin, where the logs are.
- (NSURL *)supportDirectory;
// Downloads and unpacks Valve's ARM64 Linux Steam client into the guest's home (SteamInstall.log). Runs no guest
// code, so it does not use the launch's single JIT authorization.
- (void)installSteamWithLine:(void (^)(NSString *line))line done:(void (^)(NSString *error))done;
- (BOOL)steamInstalled;
// The X screen size Steam gets, "WIDTHxHEIGHT"; nil for the Steam Deck's 1280x800.
@property(nonatomic, copy) NSString *steamGeometry;
// Xtigervnc (at steamGeometry) with matchbox and the Steam client (NativeSession.log; Steam's own logs in its logs/ folder).
- (void)startSteamWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Runs a small x86-64 program through the FEX-Emu that Steam installed, inside the guest root (NativeFEXTest.log).
- (void)runFEXTestWithLine:(void (^)(NSString *line))line done:(void (^)(void))done;
// Checks the guest's Vulkan on the bundled MoltenVK: lists the GPU and has it fill a buffer, then runs the PC's
// vulkaninfo through FEX's Vulkan thunk if FEX is installed (NativeVulkanTest.log).
- (void)runVulkanTestWithLine:(void (^)(NSString *line))line done:(void (^)(void))done;
// The test ios/tools/device.py asked to run as the app opens ("fextest", "selftest", "vktest", "vkcube", "x86cube", "opengl" or "godot"), once; nil otherwise.
- (NSString *)takeAutorun;
// Logs every guest process and thread with the syscall it is in (to the open log).
- (void)dumpState;
// Writes a line from the app shell to the open log.
- (void)record:(NSString *)line;
@end
