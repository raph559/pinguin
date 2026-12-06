#import <Foundation/Foundation.h>

// Installs Valve's ARM64 Linux Steam client into a Steam directory the way Steam's own updater lays it out: the
// channel's manifest, every package it lists (kept in package/, as Steam keeps them), and their contents unpacked.
// Downloads resume per package (a package already present with the right SHA-256 is not fetched again). Runs no
// guest code, so it does not need JIT.
@interface SteamInstaller : NSObject
- (instancetype)initWithSteamDirectory:(NSURL *)steam;
// The manifest version installed in the directory, or nil.
- (NSString *)installedVersion;
// Installs or updates on a background queue. `line` gets progress lines; `done` gets nil or an error message.
- (void)installWithLine:(void (^)(NSString *line))line done:(void (^)(NSString *error))done;
@end
