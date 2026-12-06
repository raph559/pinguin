#import "SteamInstaller.h"
#include "SteamPackages.h"
#import <CommonCrypto/CommonDigest.h>

static NSString *const Channel = @"steam_client_steamdeck_publicbeta_linuxarm64";
static NSString *const Beta = @"steamdeck_publicbeta";
static NSString *const Platform = @"linuxarm64";

// Valve's KeyValues text: "key" "value" pairs and "key" { ... } blocks.
static NSDictionary *parse_keyvalues(NSString *text, NSUInteger *at) {
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    NSString *key = nil;
    while (*at < text.length) {
        unichar c = [text characterAtIndex:(*at)++];
        if (c == '}') return out;
        if (c == '{') {
            NSDictionary *child = parse_keyvalues(text, at);
            if (key) out[key] = child;
            key = nil;
        } else if (c == '"') {
            NSRange end = [text rangeOfString:@"\"" options:0 range:NSMakeRange(*at, text.length - *at)];
            if (end.location == NSNotFound) return out;
            NSString *token = [text substringWithRange:NSMakeRange(*at, end.location - *at)];
            *at = end.location + 1;
            if (key) { out[key] = token; key = nil; }
            else key = token;
        }
    }
    return out;
}

static NSString *sha256_of_file(NSURL *url) {
    NSInputStream *stream = [NSInputStream inputStreamWithURL:url];
    if (!stream) return nil;
    [stream open];
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    uint8_t buffer[256 * 1024];
    NSInteger n;
    while ((n = [stream read:buffer maxLength:sizeof(buffer)]) > 0) CC_SHA256_Update(&ctx, buffer, (CC_LONG)n);
    [stream close];
    if (n < 0) return nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    NSMutableString *hex = [NSMutableString string];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [hex appendFormat:@"%02x", digest[i]];
    return hex;
}

static BOOL safe_name(NSString *name) {
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"^[A-Za-z0-9_.-]+$" options:0 error:NULL];
    return name.length && ![name containsString:@".."] &&
           [re numberOfMatchesInString:name options:0 range:NSMakeRange(0, name.length)] == 1;
}

@implementation SteamInstaller {
    NSURL *_steam, *_packages;
    NSURLSession *_session;
}

- (instancetype)initWithSteamDirectory:(NSURL *)steam {
    if ((self = [super init])) {
        _steam = steam;
        _packages = [steam URLByAppendingPathComponent:@"package" isDirectory:YES];
        NSURLSessionConfiguration *config = NSURLSessionConfiguration.defaultSessionConfiguration;
        config.timeoutIntervalForRequest = 60;
        config.timeoutIntervalForResource = 3600;
        config.HTTPMaximumConnectionsPerHost = 4;
        _session = [NSURLSession sessionWithConfiguration:config];
    }
    return self;
}

- (NSURL *)stamp { return [_packages URLByAppendingPathComponent:@"pinguin-installed-version"]; }

- (NSString *)installedVersion {
    return [NSString stringWithContentsOfURL:[self stamp] encoding:NSUTF8StringEncoding error:NULL];
}

// Valve serves the same files from several CDN names; each attempt moves to the next.
- (NSURL *)urlFor:(NSString *)name attempt:(NSUInteger)attempt {
    NSArray *hosts = @[@"client-update.steamstatic.com", @"client-update.akamai.steamstatic.com",
                       @"client-update.fastly.steamstatic.com"];
    return [NSURL URLWithString:[NSString stringWithFormat:@"https://%@/%@", hosts[attempt % hosts.count], name]];
}

- (NSData *)fetch:(NSString *)name error:(NSString **)error {
    for (NSUInteger attempt = 0; attempt < 3; attempt++) {
        __block NSData *data = nil;
        __block NSString *why = nil;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [[_session dataTaskWithURL:[self urlFor:name attempt:attempt]
                 completionHandler:^(NSData *body, NSURLResponse *response, NSError *e) {
            NSInteger status = [(NSHTTPURLResponse *)response statusCode];
            if (body && status == 200) data = body;
            else why = e ? e.localizedDescription : [NSString stringWithFormat:@"HTTP %ld", (long)status];
            dispatch_semaphore_signal(done);
        }] resume];
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        if (data) return data;
        *error = why;
    }
    return nil;
}

// Downloads `name` to `dest` unless it is already there with `sha`; returns nil or an error message.
- (NSString *)download:(NSString *)name sha:(NSString *)sha to:(NSURL *)dest {
    NSFileManager *files = NSFileManager.defaultManager;
    if ([files fileExistsAtPath:dest.path] && [sha256_of_file(dest) isEqualToString:sha]) return nil;
    NSString *why = @"download failed";
    for (NSUInteger attempt = 0; attempt < 3; attempt++) {
        __block NSURL *saved = nil;
        __block NSString *error = nil;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [[_session downloadTaskWithURL:[self urlFor:name attempt:attempt]
                     completionHandler:^(NSURL *location, NSURLResponse *response, NSError *e) {
            NSInteger status = [(NSHTTPURLResponse *)response statusCode];
            if (location && status == 200) {
                // The temporary file is removed when this handler returns: move it out first.
                NSURL *partial = [dest URLByAppendingPathExtension:@"part"];
                [files removeItemAtURL:partial error:NULL];
                if ([files moveItemAtURL:location toURL:partial error:NULL]) saved = partial;
            } else {
                error = e ? e.localizedDescription : [NSString stringWithFormat:@"HTTP %ld", (long)status];
            }
            dispatch_semaphore_signal(done);
        }] resume];
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        if (saved) {
            if ([sha256_of_file(saved) isEqualToString:sha]) {
                [files removeItemAtURL:dest error:NULL];
                if ([files moveItemAtURL:saved toURL:dest error:NULL]) return nil;
                why = @"cannot store the package";
            } else {
                why = @"checksum mismatch";
            }
            [files removeItemAtURL:saved error:NULL];
        } else if (error) {
            why = error;
        }
    }
    return [NSString stringWithFormat:@"%@: %@", name, why];
}

- (void)installWithLine:(void (^)(NSString *))line done:(void (^)(NSString *))done {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *error = [self installWithLine:line];
        dispatch_async(dispatch_get_main_queue(), ^{ done(error); });
    });
}

- (NSString *)installWithLine:(void (^)(NSString *))line {
    NSFileManager *files = NSFileManager.defaultManager;
    [files createDirectoryAtURL:_packages withIntermediateDirectories:YES attributes:nil error:NULL];
    NSString *error = nil;
    NSData *manifestData = [self fetch:Channel error:&error];
    if (!manifestData) return [@"cannot download the Steam manifest: " stringByAppendingString:error ?: @"?"];
    NSString *text = [[NSString alloc] initWithData:manifestData encoding:NSUTF8StringEncoding];
    NSUInteger at = 0;
    NSDictionary *manifest = parse_keyvalues(text ?: @"", &at)[Platform];
    NSString *version = manifest[@"version"];
    if (![version isKindOfClass:NSString.class]) return @"the Steam manifest has no linuxarm64 version";
    if ([[self installedVersion] isEqualToString:version]) { line([@"Steam is installed: client " stringByAppendingString:version]); return nil; }

    NSMutableArray<NSDictionary *> *parts = [NSMutableArray array];
    long long total = 0;
    for (NSString *key in [manifest.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSDictionary *p = manifest[key];
        if (![p isKindOfClass:NSDictionary.class] || ![p[@"file"] isKindOfClass:NSString.class]) continue;
        BOOL vz = [p[@"zipvz"] isKindOfClass:NSString.class];
        NSString *name = vz ? p[@"zipvz"] : p[@"file"], *sha = vz ? p[@"sha2vz"] : p[@"sha2"];
        if (!safe_name(name) || ![sha isKindOfClass:NSString.class] || sha.length != 64) return @"unexpected manifest entry";
        long long size = vz ? [[name componentsSeparatedByString:@"_"].lastObject longLongValue] : [p[@"size"] longLongValue];
        total += size;
        [parts addObject:@{@"name": name, @"sha": sha, @"vz": @(vz), @"size": @(size), @"key": key}];
    }
    line([NSString stringWithFormat:@"Steam client %@: %lu packages, %.0f MB to check or download", version,
                                    (unsigned long)parts.count, total / 1e6]);

    // Four downloads at a time; each one verifies its SHA-256.
    NSDate *start = NSDate.date;
    __block long long fetched = 0;
    __block NSString *failure = nil;
    NSObject *lock = [NSObject new];
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t slots = dispatch_semaphore_create(4);
    for (NSDictionary *part in parts) {
        dispatch_semaphore_wait(slots, DISPATCH_TIME_FOREVER);
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            NSString *why = [self download:part[@"name"] sha:part[@"sha"]
                                        to:[self->_packages URLByAppendingPathComponent:part[@"name"]]];
            @synchronized(lock) {
                if (why && !failure) failure = why;
                fetched += [part[@"size"] longLongValue];
                line([NSString stringWithFormat:@"Steam packages: %.0f of %.0f MB", fetched / 1e6, total / 1e6]);
            }
            dispatch_semaphore_signal(slots);
        });
    }
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    if (failure) return failure;
    line([NSString stringWithFormat:@"Steam packages ready after %.0f s; unpacking", -start.timeIntervalSinceNow]);

    char why[1024];  // libarchive's messages carry the full destination path
    for (NSDictionary *part in parts) {
        NSURL *package = [_packages URLByAppendingPathComponent:part[@"name"]];
        NSURL *zip = package;
        if ([part[@"vz"] boolValue]) {
            zip = [[files.temporaryDirectory URLByAppendingPathComponent:part[@"name"]] URLByAppendingPathExtension:@"zip"];
            if (pinguin_steam_unwrap(package.fileSystemRepresentation, zip.fileSystemRepresentation, why, sizeof(why))) {
                [files removeItemAtURL:zip error:NULL];
                [files removeItemAtURL:package error:NULL];  // fetched again next time
                return [NSString stringWithFormat:@"%@: %s", part[@"name"], why];
            }
        }
        int r = pinguin_steam_extract(zip.fileSystemRepresentation, _steam.fileSystemRepresentation, why, sizeof(why));
        if (zip != package) [files removeItemAtURL:zip error:NULL];
        if (r) return [NSString stringWithFormat:@"%@: %s", part[@"name"], why];
    }
    [manifestData writeToURL:[_packages URLByAppendingPathComponent:[Channel stringByAppendingString:@".manifest"]] atomically:YES];
    [Beta writeToURL:[_packages URLByAppendingPathComponent:@"beta"] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    [version writeToURL:[self stamp] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    line([NSString stringWithFormat:@"Steam client %@ installed in %.0f s", version, -start.timeIntervalSinceNow]);
    return nil;
}
@end
