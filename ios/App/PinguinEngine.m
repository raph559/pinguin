#import "PinguinEngine.h"
#include "Probe.h"
#include "host_gl.h"
#include "mdnative.h"
#include <dlfcn.h>
#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>

static NSString *const NativeRootStamp = @"NativeRoot.version";

@implementation PinguinEngine {
    dispatch_queue_t _queue;
    NSFileHandle *_logFile;
    void (^_line)(NSString *);
}

- (instancetype)init {
    if ((self = [super init])) _queue = dispatch_queue_create("pinguin.engine", DISPATCH_QUEUE_SERIAL);
    return self;
}

- (NSURL *)supportDirectory {
    NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                          inDomains:NSUserDomainMask].firstObject;
    NSURL *dir = [support URLByAppendingPathComponent:@"Pinguin" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    return dir;
}

- (void)emit:(NSString *)text {
    NSString *line = [@"MD NATIVE " stringByAppendingString:text];
    @synchronized(self) { [_logFile writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]]; }
    void (^sink)(NSString *) = _line;
    dispatch_async(dispatch_get_main_queue(), ^{ if (sink) sink(line); });
}

- (void)emitBuild {
    NSBundle *bundle = NSBundle.mainBundle;
    [self emit:[NSString stringWithFormat:@"Pinguin %@ (%@)", [bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                                          [bundle objectForInfoDictionaryKey:@"CFBundleVersion"]]];
}

- (void)dumpState {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ md_native_dump(); });
}

- (void)record:(NSString *)line {
    NSString *text = [line hasPrefix:@"MD NATIVE "] ? line : [@"MD NATIVE " stringByAppendingString:line];
    @synchronized(self) { [_logFile writeData:[[text stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]]; }
}

// Unpacks NativeRoot.tar from the bundle once per app build.
- (NSURL *)preparedRoot {
    NSBundle *bundle = NSBundle.mainBundle;
    NSURL *archiveURL = [bundle URLForResource:@"NativeRoot" withExtension:@"tar"];
    if (!archiveURL) { [self emit:@"FAIL root: NativeRoot.tar is missing from the app"]; return nil; }
    NSURL *root = [[self supportDirectory] URLByAppendingPathComponent:@"NativeRoot" isDirectory:YES];
    NSURL *stamp = [[self supportDirectory] URLByAppendingPathComponent:NativeRootStamp];
    NSString *build = [bundle objectForInfoDictionaryKey:@"CFBundleVersion"] ?: @"";
    NSString *done = [NSString stringWithContentsOfURL:stamp encoding:NSUTF8StringEncoding error:NULL];
    if ([done isEqualToString:build] && [NSFileManager.defaultManager fileExistsAtPath:root.path]) return root;
    [self emit:@"unpacking the Linux root"];
    [NSFileManager.defaultManager removeItemAtURL:root error:NULL];
    [NSFileManager.defaultManager createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:NULL];
    struct archive *in = archive_read_new();
    archive_read_support_format_tar(in);
    struct archive *out = archive_write_disk_new();
    archive_write_disk_set_options(out, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_SECURE_NODOTDOT);
    BOOL ok = archive_read_open_filename(in, archiveURL.fileSystemRepresentation, 1 << 20) == ARCHIVE_OK;
    struct archive_entry *entry;
    while (ok && archive_read_next_header(in, &entry) == ARCHIVE_OK) {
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
    for (NSString *dir in @[@"tmp", @"home/deck", @"proc", @"dev/shm"])
        [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:dir]
                                withIntermediateDirectories:YES attributes:nil error:NULL];
    if (ok) [build writeToURL:stamp atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    return ok ? root : nil;
}

- (BOOL)jitAttached {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info = {0};
    size_t size = sizeof(info);
    if (!sysctl(mib, 4, &info, &size, NULL, 0) && (info.kp_proc.p_flag & P_TRACED)) return YES;
    [self emit:@"FAIL jit: reopen Pinguin with Launch with JIT in LiveContainer"];
    return NO;
}

// Runs argv in the root with stdout/stderr forwarded line by line; returns the wait status.
- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw {
    return [self run:argv root:root x18Raw:raw extraEnv:@[]];
}

- (int)run:(NSArray<NSString *> *)argv root:(NSURL *)root x18Raw:(BOOL)raw extraEnv:(NSArray<NSString *> *)extra {
    int out[2];
    if (pipe(out)) return -1;
    dispatch_semaphore_t drained = dispatch_semaphore_create(0);
    int readFd = out[0];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        FILE *stream = fdopen(readFd, "r");
        char buffer[4096];
        while (stream && fgets(buffer, sizeof(buffer), stream)) {
            NSString *text = [[NSString alloc] initWithUTF8String:buffer] ?: @"(binary output)";
            NSString *trimmed = [text stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet];
            if ([trimmed hasPrefix:@"MD NATIVE "]) trimmed = [trimmed substringFromIndex:10];
            [self emit:trimmed];
        }
        if (stream) fclose(stream);
        dispatch_semaphore_signal(drained);
    });
    const char **args = calloc(argv.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < argv.count; i++) args[i] = argv[i].UTF8String;
    NSArray<NSString *> *base = @[@"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                                  @"HOME=/home/deck", @"USER=deck", @"LANG=C.UTF-8", @"TERM=dumb"];
    NSArray<NSString *> *all = [base arrayByAddingObjectsFromArray:extra];
    const char **env = calloc(all.count + 1, sizeof(char *));
    for (NSUInteger i = 0; i < all.count; i++) env[i] = all[i].UTF8String;
    int devnull = open("/dev/null", O_RDONLY);
    md_native_config cfg = {
        .root = root.fileSystemRepresentation, .argv = args, .envp = env, .cwd = "/home/deck",
        .stdio = {devnull, out[1], out[1]}, .log_fd = out[1], .jit_bytes = 256u << 20, .x18_raw = raw,
    };
    int status = md_native_run(&cfg);
    close(out[1]);
    close(devnull);
    dispatch_semaphore_wait(drained, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    free(args);
    free(env);
    return status;
}

- (void)runSelfTestWithLine:(void (^)(NSString *))line {
    _line = [line copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeSelfTest.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        [self emitBuild];
        [self emit:@"self-test started"];
        if (![self jitAttached]) {
            [self emit:@"self-test finished"];
            [self->_logFile closeFile];
            self->_logFile = nil;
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
        }
        // Last, so a misbehaving register write cannot take the results above with it.
        char probe[256];
        pinguin_probe_tpidr(probe, sizeof(probe));
        [self emit:@(probe)];
        [self emit:@"self-test finished"];
        [self->_logFile closeFile];
        self->_logFile = nil;
    });
}

// Serves the guest libEGL/libGLESv2 in /opt/pinguin/gl with the bundled ANGLE (Metal).
- (BOOL)registerHostGL {
    static BOOL registered;
    if (registered) return YES;
    NSString *frameworks = NSBundle.mainBundle.privateFrameworksPath;
    void *egl = dlopen([frameworks stringByAppendingPathComponent:@"EGL.framework/EGL"].fileSystemRepresentation, RTLD_NOW);
    void *gles = dlopen([frameworks stringByAppendingPathComponent:@"GLESv2.framework/GLESv2"].fileSystemRepresentation,
                        RTLD_NOW);
    if (!egl || !gles) {
        [self emit:[NSString stringWithFormat:@"FAIL gl: cannot open ANGLE (%s)", dlerror()]];
        return NO;
    }
    size_t count;
    const md_native_hostcall *table = md_gl_host_table(egl, gles, &count);
    md_native_set_hostcalls(table, count);
    registered = YES;
    return YES;
}

// Starts the X server, connects the display, then runs each client in order (DISPLAY=:0 plus `env`).
- (void)startX11Clients:(NSArray<NSArray<NSString *> *> *)clients env:(NSArray<NSString *> *)env gl:(BOOL)gl
                   line:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startX11Clients:clients together:NO env:env gl:gl line:line attach:attach];
}

// `together`: the first client starts alone (a window manager), the others a second later and side by side;
// otherwise each client runs after the previous one exits.
- (void)startX11Clients:(NSArray<NSArray<NSString *> *> *)clients together:(BOOL)together env:(NSArray<NSString *> *)env
                     gl:(BOOL)gl line:(void (^)(NSString *))line attach:(void (^)(int))attach {
    _line = [line copy];
    dispatch_async(_queue, ^{
        NSURL *logURL = [[self supportDirectory] URLByAppendingPathComponent:@"NativeSession.log"];
        [@"" writeToURL:logURL atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        self->_logFile = [NSFileHandle fileHandleForWritingAtPath:logURL.path];
        [self emitBuild];
        NSURL *root = [self jitAttached] ? [self preparedRoot] : nil;
        if (!root || (gl && ![self registerHostGL])) return;
        for (NSString *stale in @[@"tmp/screen", @"tmp/.X0-lock", @"tmp/.X11-unix/X0"])
            [NSFileManager.defaultManager removeItemAtPath:[root.path stringByAppendingPathComponent:stale] error:NULL];
        [NSFileManager.defaultManager createDirectoryAtPath:[root.path stringByAppendingPathComponent:@"tmp/.X11-unix"]
                                withIntermediateDirectories:YES attributes:nil error:NULL];
        [self emit:@"starting the X server"];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            int status = [self run:@[@"/opt/pinguin/Xtigervnc", @":0", @"-geometry", @"854x480", @"-depth", @"24",
                                     @"-fp", @"built-ins", @"-SecurityTypes", @"None", @"-rfbport", @"-1",
                                     @"-rfbunixpath", @"/tmp/screen", @"-nolisten", @"tcp", @"-AlwaysShared",
                                     @"-nocursor", @"-desktop", @"Pinguin"]
                              root:root x18Raw:NO extraEnv:@[]];
            [self emit:[NSString stringWithFormat:@"X server exited with status %d", status]];
        });
        int fd = -1;
        for (int attempt = 0; attempt < 600 && fd < 0; attempt++) {
            fd = md_native_connect_unix("/tmp/screen");
            if (fd < 0) usleep(100 * 1000);
        }
        if (fd < 0) { [self emit:@"FAIL display: the X server did not open its RFB socket"]; return; }
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
        [self emit:@"display connected"];
        int x11 = -1;
        for (int attempt = 0; attempt < 600 && x11 < 0; attempt++) {
            x11 = md_native_connect_unix("/tmp/.X11-unix/X0");
            if (x11 < 0) usleep(100 * 1000);
        }
        if (x11 >= 0) close(x11);
        dispatch_async(dispatch_get_main_queue(), ^{ attach(fd); });
        NSArray<NSString *> *clientEnv = [@[@"DISPLAY=:0"] arrayByAddingObjectsFromArray:env];
        void (^runClient)(NSArray<NSString *> *) = ^(NSArray<NSString *> *client) {
            [self emit:[@"running " stringByAppendingString:[client componentsJoinedByString:@" "]]];
            int status = [self run:client root:root x18Raw:NO extraEnv:clientEnv];
            [self emit:[NSString stringWithFormat:@"%@ exited with status %d", client.firstObject.lastPathComponent,
                                                  status]];
        };
        if (together) {
            for (NSUInteger i = 0; i < clients.count; i++) {
                dispatch_time_t when = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(i ? 1.5 : 0) * NSEC_PER_SEC);
                NSArray<NSString *> *client = clients[i];
                dispatch_after(when, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ runClient(client); });
            }
            return;
        }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            for (NSArray<NSString *> *client in clients) runClient(client);
        });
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
                 together:YES env:@[@"LD_LIBRARY_PATH=/opt/pinguin/gl"] gl:YES line:line attach:attach];
}

- (void)startGearsWithLine:(void (^)(NSString *))line attach:(void (^)(int))attach {
    [self startX11Clients:@[@[@"/opt/pinguin/es2_info"],
                            @[@"/opt/pinguin/es2gears_x11", @"-geometry", @"420x420+217+30"]]
                      env:@[@"LD_LIBRARY_PATH=/opt/pinguin/gl"] gl:YES line:line attach:attach];
}

@end
