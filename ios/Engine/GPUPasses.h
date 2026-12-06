// The game's GPU time by pass: what each render, blit and compute pass MoltenVK encodes for a guest costs on the GPU,
// grouped by what the pass draws into (its size, attachments, formats, loads and stores), for the session log.
#import <Metal/Metal.h>

// Once, with the app's own queue (its command buffers are not the game's, so they are left alone): hooks the creation
// of encoders on the device's command buffers. Logs nothing; GPUPassesReport says when timing is unavailable.
void GPUPassesInstall(id<MTLCommandQueue> appQueue);

// Another queue of the app's own (KeepUp.h's fillers): its command buffers are left alone too.
void GPUPassesIgnore(id<MTLCommandQueue> queue);

// From the command buffers' commit hook, before the commit: the buffer's passes are read once the GPU is done with it.
void GPUPassesCommit(id<MTLCommandBuffer> buffer);

// Every report window (the screen's 5 s): one line on the window's passes and their draws, per game frame, or nil
// before any game pass. Each call also decides the next window: passes are timed in every other one (the windows
// between show what the timing itself costs), and nothing is recorded unless `timing` (NO on the bench, whose numbers
// stay comparable, unless its plan asks for the passes). The draw hooks go in with the first game pass recorded.
NSString *GPUPassesReport(double seconds, uint64_t gameFrames, BOOL timing);
