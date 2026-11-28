#import <Foundation/Foundation.h>

// Runs Linux programs from the bundled NativeRoot through Pinguin. Output lines are prefixed "MD NATIVE " and go to
// `line` on the main queue and to a log file in Application Support/Pinguin.
@interface PinguinEngine : NSObject
// The M1 self-test and the host register probes (NativeSelfTest.log).
- (void)runSelfTestWithLine:(void (^)(NSString *line))line;
// Xtigervnc with xdemineur (NativeSession.log). `attach` receives the X server's RFB socket on the main queue.
- (void)startMinesWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
// Xtigervnc with es2_info and es2gears_x11 drawing through ANGLE (NativeSession.log).
- (void)startGearsWithLine:(void (^)(NSString *line))line attach:(void (^)(int fd))attach;
@end
