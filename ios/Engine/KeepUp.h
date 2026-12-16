// Keeping the GPU's clock up (builds 252-254), off since: it adds no GPU work unless a test asks for it ("ab" or
// "force" below), what remains being its measures of the game's frames and commits in the 5 s report. The player's
// rule: nothing is added on the GPU (it went on pushing at "serious" heat on Tomb Raider, iPhone build 348).
// What it did: iOS raises the GPU's clock when it is busy about 93 % of the time and
// lowers it at about 89 %, whatever the heat (CHANGELOG, build 253); a game held under that by its own idle gaps (about
// 4 ms a frame here) drops to a low clock and misses its pace. KeepUp fills those gaps with small useless GPU work:
// - pushing: all it can while the game misses its pace with its own work keeping the GPU at least 75 % busy. Narrow
//   pieces first, wide ones after 7 s without a faster clock, and after 7 s more, 30 s of holding instead;
// - holding: while the game keeps its pace, enough to keep the GPU about 92 % busy, as long as the game needs that
//   clock (its own work at least 74 % of the time, and a slower level seen). The aim moves up when the clock falls
//   anyway and down when it rises;
// - otherwise nothing, and nothing at all from "serious" heat on: what it adds then only heats the device further.
// It learns the clock's levels from its probes rather than assuming any. NSUserDefaults "keepGPUUp": "off" (the
// default, nothing on the GPU; "on" no longer fills either), "ab" (a test: 60 s filling, 20 s pausing, in turn, to
// compare in one session), or "force" (a test: fills whenever frames come, 10 s on, 10 s off, each fill in turn, one
// of them alongside the game's work).
// Everything it does goes to the session log, with a summary each minute by clock level; the 5 s report says what it
// does and, while it waits, what for.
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
