// Keeping the GPU's clock up (builds 252-253). iOS seems to raise the GPU's clock only while it is busy more than about
// 92 % of the time (CHANGELOG, build 251), whatever the heat (build 252's session fell to the lowest clock at `nominal`);
// a game held at 88-91 % by its own idle gaps then stays at a low clock and misses its pace. KeepUp fills those gaps
// with small useless GPU work: all it can while the game misses its pace below the highest clock (narrow pieces, then
// wide ones after 7 s with no higher clock), at a middle clock with the game at its pace just enough to keep the GPU
// about 90 % busy, at the highest not at all. NSUserDefaults "keepGPUUp": "ab" (default: filling 60 s, pausing 20 s,
// in turn from the moment it starts, to compare in one session), "on", "off" (nothing on the GPU), or "force" (a test:
// fills whenever frames come, 10 s on, 10 s off, each fill in turn, one of them alongside the game's work). Everything
// it does goes to the session log, and the 5 s report says what it waits for while it does not fill.
#import <Metal/Metal.h>

// The label of KeepUp's command buffers (the GPU busy time's part "fg keep").
extern NSString *const KeepUpLabel;

// After the app's commit hook is in (main.m's time_gpu): starts KeepUp once and counts the game's Metal 4 commits
// (KosmicKrisp's). `log` takes lines for the session log from any thread (each call replaces it); `totals` returns the
// GPU's busy time so far and the part of it that was KeepUp's own.
void KeepUpInstall(id<MTLDevice> device, void (^log)(NSString *line), void (*totals)(uint64_t *busy_ns, uint64_t *keep_ns));

// Whether a command buffer is KeepUp's own (the app's other buffers are work it waits for).
BOOL KeepUpOwns(id<MTLCommandBuffer> buffer);

// The app's other Metal 3 command buffers (the presenter's, and MoltenVK's for a game): committed, then done on the GPU.
void KeepUpWorkCommitted(void);
void KeepUpWorkCompleted(void);

// Each span of KosmicKrisp's work the app is told about: with none of its commits seen, KeepUp never fills.
void KeepUpGameSpan(void);

// Each game frame shown, with the rate the game is paced to (0: not paced, as on the bench).
void KeepUpGameFrame(long pace);

// The 5 s report's part on KeepUp for the window that ended (its counts then start over); nil if KeepUp is not running.
NSString *KeepUpReport(double seconds);
