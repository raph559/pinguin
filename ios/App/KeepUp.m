// Keeping the GPU's clock up while a game misses its pace (KeepUp.h).
#import "KeepUp.h"
#import "GPUPasses.h"
#include <math.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

NSString *const KeepUpLabel = @"fg keep";  // main.m's GPUPartNames has the same

// Frame generation's clock probe (FrameGen.m): a chain of dependent multiply-adds on one SIMD group, whose time follows
// the GPU's clock. Its time for FullSteps is the clock's scale here: on this iPhone about 2000 us at the lowest clock,
// 1100-1450 at the middle ones, 500-850 at the highest (CHANGELOG, builds 242-251). KeepUp's probes take a quarter of the
// steps (their time times 4 on that scale), one in eight the full count to check the scale. Every fill piece is the
// same spin, sized for about PieceUs; a wide one runs 64 SIMD groups at once.
static NSString *const SpinSource =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"kernel void keep_spin(device float *out [[buffer(0)]], constant uint &steps [[buffer(1)]],\n"
    @"                      uint tid [[thread_position_in_grid]]) {\n"
    @"    float x = float(tid) * 0.001f;\n"
    @"    for (uint i = 0; i < steps; i++) x = fma(x, 0.9999f, 0.0001f);\n"
    @"    out[tid] = x;\n"
    @"}\n";
enum { FullSteps = 32768, ProbeSteps = 8192, GroupThreads = 32, WideGroups = 64 };
static const double PieceUs = 250, BucketCapMs = 20;
static const uint64_t TickNs = 250000000ull, SecondNs = 1000000000ull, ProbeWaitNs = 150000000ull;

enum { ClockUnknown, ClockLowest, ClockMiddle, ClockHigh };
static NSString *const ClockNames[] = {@"unknown", @"lowest", @"middle", @"highest"};
enum { StageNarrow, StageWide, StageAlongside, Stages };
static NSString *const StageNames[] = {@"narrow fill in the gaps", @"wide fill in the gaps",
                                       @"narrow fill alongside the game"};
enum { ModeOff, ModeOn, ModeAB, ModeForce, Modes };
static NSString *const ModeNames[] = {@"off", @"on", @"ab", @"force"};
enum { SkipGame, SkipApp, SkipBudget, SkipQueued, SkipReasons };
enum { WorkApp, WorkGame };
enum { PieceFill, PieceProbe };

static int clock_class(double us) {
    return us <= 0 ? ClockUnknown : us >= 1750 ? ClockLowest : us >= 1000 ? ClockMiddle : ClockHigh;
}

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

// Set once by KeepUpInstall, before the thread starts.
static id<MTLCommandQueue> keep_queue;
static id<MTLBuffer> keep_out;
static dispatch_semaphore_t keep_wake;
static void (*keep_totals)(uint64_t *, uint64_t *);
static int keep_mode = ModeAB;
static bool metal4_hooked;
static atomic_bool keep_started;
static os_unfair_lock log_lock = OS_UNFAIR_LOCK_INIT;
static void (^keep_log)(NSString *);
static NSString *keep_problem;  // why KeepUp is not running (under log_lock)

static void say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void say(NSString *format, ...) {
    va_list args;
    va_start(args, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:args];
    va_end(args);
    os_unfair_lock_lock(&log_lock);
    void (^log)(NSString *) = keep_log;
    os_unfair_lock_unlock(&log_lock);
    if (log) log([@"MD NATIVE keep-up: " stringByAppendingString:line]);
}

static void give_up(NSString *why) {
    os_unfair_lock_lock(&log_lock);
    keep_problem = why;
    os_unfair_lock_unlock(&log_lock);
    say(@"off: %@", why);
}

// The work KeepUp waits for: the app's Metal 3 command buffers and the game's Metal 4 commits in flight, and the time
// nothing was (as the CPU sees it: from the last completion handler to the next commit).
static os_unfair_lock flight_lock = OS_UNFAIR_LOCK_INIT;
static long flight[2];       // [WorkApp], [WorkGame]
static long flight_fewest;   // the fewest in flight at once in the report window
static uint64_t idle_since;  // since when nothing is in flight (0: something is)
static uint64_t nothing_ns, nothing_count;  // the report window's time with nothing in flight, and how often it began
static atomic_bool want_idle;               // KeepUp's thread waits for nothing to be in flight
static _Atomic uint64_t game_commits, game_spans, frames_total, last_frame_ns;
static _Atomic long game_pace;
static _Atomic int keep_queued;  // KeepUp's own buffers in flight
static atomic_bool keep_failed;

static void work_begin(int kind) {
    os_unfair_lock_lock(&flight_lock);
    if (idle_since) {
        uint64_t now = now_ns();
        if (now > idle_since) nothing_ns += now - idle_since;
        idle_since = 0;
    }
    flight[kind]++;
    os_unfair_lock_unlock(&flight_lock);
}

static void work_end(int kind) {
    bool idle = false;
    os_unfair_lock_lock(&flight_lock);
    if (flight[kind] > 0) flight[kind]--;
    long total = flight[WorkApp] + flight[WorkGame];
    if (total < flight_fewest) flight_fewest = total;
    if (!total && !idle_since) {
        idle_since = now_ns();
        nothing_count++;
        idle = true;
    }
    os_unfair_lock_unlock(&flight_lock);
    if (idle && atomic_load_explicit(&want_idle, memory_order_relaxed)) dispatch_semaphore_signal(keep_wake);
}

static void in_flight(long *app, long *game) {
    os_unfair_lock_lock(&flight_lock);
    *app = flight[WorkApp];
    *game = flight[WorkGame];
    os_unfair_lock_unlock(&flight_lock);
}

void KeepUpWorkCommitted(void) {
    work_begin(WorkApp);
}

void KeepUpWorkCompleted(void) {
    work_end(WorkApp);
}

void KeepUpGameSpan(void) {
    atomic_fetch_add_explicit(&game_spans, 1, memory_order_relaxed);
}

void KeepUpGameFrame(long pace) {
    atomic_store_explicit(&game_pace, pace, memory_order_relaxed);
    atomic_store_explicit(&last_frame_ns, now_ns(), memory_order_relaxed);
    atomic_fetch_add_explicit(&frames_total, 1, memory_order_relaxed);
}

BOOL KeepUpOwns(id<MTLCommandBuffer> buffer) {
    return keep_queue && buffer.commandQueue == keep_queue;
}

// KosmicKrisp commits the game's Vulkan work with -[MTL4CommandQueue commit:count:options:]: each commit is counted in
// flight until its feedback handler runs (the GPU is done with it).
typedef void (*Metal4Commit)(id, SEL, const void *, NSUInteger, id);
static Metal4Commit original_metal4_commit;

static void counted_metal4_commit(id queue, SEL selector, const void *buffers, NSUInteger count, id options)
    API_AVAILABLE(ios(26.0));
static void counted_metal4_commit(id queue, SEL selector, const void *buffers, NSUInteger count, id options) {
    MTL4CommitOptions *commit = options ?: [[NSClassFromString(@"MTL4CommitOptions") alloc] init];
    if (commit) {
        atomic_fetch_add_explicit(&game_commits, 1, memory_order_relaxed);
        work_begin(WorkGame);
        [commit addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            work_end(WorkGame);
        }];
    }
    original_metal4_commit(queue, selector, buffers, count, commit ?: options);
}

static void hook_metal4(id<MTLDevice> device) {
    if (@available(iOS 26.0, *)) {
        if (![device respondsToSelector:@selector(newMTL4CommandQueue)]) return;
        id<MTL4CommandQueue> sample = [device newMTL4CommandQueue];
        if (!sample) return;
        Class cls = object_getClass(sample);
        SEL selector = @selector(commit:count:options:);
        Method method = class_getInstanceMethod(cls, selector);
        if (!method) return;
        original_metal4_commit = (Metal4Commit)method_getImplementation(method);
        IMP hook = (IMP)counted_metal4_commit;
        if (!class_addMethod(cls, selector, hook, method_getTypeEncoding(method))) method_setImplementation(method, hook);
        metal4_hooked = true;
    }
}

// The report window's numbers (under report_lock), and what the thread decided at its last tick.
typedef struct {
    uint64_t pieces, wide, piece_ns, clock_pieces;
    double clock_piece_sum;  // narrow pieces' time on the clock's scale
    uint64_t probes, full_probes;
    double probe_sum, probe_min, full_sum;
    uint64_t skips[SkipReasons], failures;
} Window;
static os_unfair_lock report_lock = OS_UNFAIR_LOCK_INIT;
static Window window;
static NSString *shown_state;  // what the thread decided at its last tick
static double probe_us[2];      // the last two probes on the clock's scale, newest first
static uint64_t probe_at[2];
static double piece_ms = PieceUs / 1000;  // a fill piece's GPU time, averaged

static void piece_done(id<MTLCommandBuffer> done, int piece, unsigned steps, unsigned groups) {
    double span = done.GPUEndTime - done.GPUStartTime;
    bool failed = done.status == MTLCommandBufferStatusError;
    double us = span * 1e6 * FullSteps / steps;
    uint64_t now = now_ns();
    os_unfair_lock_lock(&report_lock);
    if (failed) {
        window.failures++;
    } else if (span > 0 && piece == PieceProbe) {
        window.probes++;
        window.probe_sum += us;
        if (!window.probe_min || us < window.probe_min) window.probe_min = us;
        if (steps == FullSteps) {
            window.full_probes++;
            window.full_sum += us;
        }
        probe_us[1] = probe_us[0];
        probe_at[1] = probe_at[0];
        probe_us[0] = us;
        probe_at[0] = now;
    } else if (span > 0) {
        window.pieces++;
        window.piece_ns += (uint64_t)(span * 1e9);
        if (groups > 1) {
            window.wide++;
        } else {
            window.clock_pieces++;
            window.clock_piece_sum += us;
        }
        piece_ms += (span * 1e3 - piece_ms) * 0.2;
    }
    os_unfair_lock_unlock(&report_lock);
    if (failed && !atomic_exchange(&keep_failed, true))
        say(@"off: a fill piece failed on the GPU (%@)", done.error.localizedDescription ?: @"no reason given");
}

// The clock now on the probe's scale (0: unknown): the faster of the last two probes when 0.6 s apart or less (a probe
// that shared the GPU reads slow), none after 2 s.
static double clock_now(uint64_t now) {
    os_unfair_lock_lock(&report_lock);
    double newest = probe_us[0], before = probe_us[1];
    uint64_t at = probe_at[0], before_at = probe_at[1];
    os_unfair_lock_unlock(&report_lock);
    if (!at || (now > at && now - at > 2 * SecondNs)) return 0;
    return before_at && at >= before_at && at - before_at <= 600000000ull ? fmin(newest, before) : newest;
}

static id<MTLComputePipelineState> keep_spin;

static void commit_spin(unsigned steps, unsigned groups, int piece) {
    id<MTLCommandBuffer> buffer = [keep_queue commandBuffer];
    buffer.label = KeepUpLabel;
    id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];
    if (!encoder) return;
    uint32_t n = steps;
    [encoder setComputePipelineState:keep_spin];
    [encoder setBuffer:keep_out offset:0 atIndex:0];
    [encoder setBytes:&n length:sizeof(n) atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(GroupThreads, 1, 1)];
    [encoder endEncoding];
    atomic_fetch_add(&keep_queued, 1);
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        piece_done(done, piece, steps, groups);
        atomic_fetch_sub(&keep_queued, 1);
        dispatch_semaphore_signal(keep_wake);
    }];
    [buffer commit];
}

static unsigned fill_steps(uint64_t now) {
    double clock = clock_now(now);
    double steps = PieceUs * FullSteps / (clock > 0 ? clock : 2000);
    return (unsigned)fmin(fmax(steps, 512), FullSteps);
}

// The thread's own state.
typedef struct { uint64_t t, busy, keep, frames; } Sample;
enum { Samples = 9 };  // two seconds of ticks
static Sample samples[Samples];
static int sampled;
typedef struct {
    Sample start;
    int ticks, classes[4], clocked;
    double clock_sum, busiest;
    double changed;  // seconds in when the clock left the lowest (filling) or fell to it (pausing); -1: it did not
} Phase;
static Phase phase;
static bool armed, filling, uncounted, holding;
static int stage, best_stage = -1, force_round, last_class = ClockUnknown;
static int arm_ticks, stop_ticks, light_ticks, stuck_ticks;
static double rate_ms;  // fill allowed, ms a second
static bool probe_waiting;
static uint64_t probe_due, probe_deadline;
static unsigned probe_count;
enum { StageTicks = 28 };  // 7 s of the most fill with no higher clock: the next fill

static void push_sample(Sample s) {
    if (sampled == Samples) {
        memmove(&samples[0], &samples[1], (Samples - 1) * sizeof(Sample));
        sampled--;
    }
    samples[sampled++] = s;
}

// The last `ticks` ticks (or as many as there are): the GPU's busy fraction, KeepUp's part of it, and game frames a second.
static void over(int ticks, double *busy, double *keep, double *fps) {
    *busy = *keep = *fps = 0;
    if (sampled < 2) return;
    int back = ticks < sampled - 1 ? ticks : sampled - 1;
    Sample a = samples[sampled - 1 - back], b = samples[sampled - 1];
    double seconds = (b.t - a.t) / 1e9;
    if (seconds <= 0) return;
    *busy = (b.busy - a.busy) / 1e9 / seconds;
    *keep = (b.keep - a.keep) / 1e9 / seconds;
    *fps = (b.frames - a.frames) / seconds;
}

static NSString *heat_name(NSProcessInfoThermalState heat) {
    static NSString *const names[] = {@"nominal", @"fair", @"serious", @"critical"};
    return heat >= 0 && heat <= 3 ? names[heat] : @"unknown";
}

static void begin_phase(Sample s, bool fill) {
    phase = (Phase){.start = s, .changed = -1};
    filling = fill;
    stuck_ticks = 0;
    holding = false;
    if (fill) stage = keep_mode == ModeForce ? force_round++ % Stages : best_stage >= 0 ? best_stage : StageNarrow;
}

static NSString *phase_summary(Sample s) {
    double seconds = (s.t - phase.start.t) / 1e9, ticks = phase.ticks ? phase.ticks : 1;
    uint64_t frames = s.frames - phase.start.frames;
    double busy = (s.busy - phase.start.busy) / 1e9, keep = (s.keep - phase.start.keep) / 1e9;
    NSString *changed = phase.changed < 0 ? @""
                      : [NSString stringWithFormat:filling ? @", the clock first rose after %.1f s"
                                                           : @", the clock first fell after %.1f s", phase.changed];
    return [NSString stringWithFormat:
        @"%.0f s, %.1f game frames/s, the GPU %.0f %% busy (%.0f %% without the fill), the game and app %.1f ms a game "
        @"frame and the fill %.1f; clock probe %.0f us mean, lowest %.0f %%, middle %.0f %%, highest %.0f %% of the "
        @"time%@; busiest second %.0f %%",
        seconds, seconds > 0 ? frames / seconds : 0.0, seconds > 0 ? busy * 100 / seconds : 0.0,
        seconds > 0 ? (busy - keep) * 100 / seconds : 0.0, frames ? (busy - keep) * 1e3 / frames : 0.0,
        frames ? keep * 1e3 / frames : 0.0, phase.clocked ? phase.clock_sum / phase.clocked : 0.0,
        phase.classes[ClockLowest] * 100 / ticks, phase.classes[ClockMiddle] * 100 / ticks,
        phase.classes[ClockHigh] * 100 / ticks, changed, phase.busiest * 100];
}

static void publish(NSString *state) {
    os_unfair_lock_lock(&report_lock);
    shown_state = state;
    os_unfair_lock_unlock(&report_lock);
}

// Every TickNs: whether to fill, which fill, and how much.
static void tick(uint64_t now) {
    uint64_t busy_ns = 0, keep_ns = 0;
    keep_totals(&busy_ns, &keep_ns);
    Sample s = {now, busy_ns, keep_ns, atomic_load(&frames_total)};
    push_sample(s);
    double busy1, keep1, fps1, busy2, keep2, fps2;
    over(4, &busy1, &keep1, &fps1);
    over(8, &busy2, &keep2, &fps2);
    double real1 = busy1 - keep1;
    long pace = atomic_load(&game_pace);
    uint64_t last = atomic_load(&last_frame_ns);
    bool forced = keep_mode == ModeForce;
    bool frames = last && (now <= last || now - last < SecondNs) && fps1 >= 5;
    bool running = frames && (pace > 0 || forced);
    bool missing = pace > 0 && fps2 < pace - 1.5;  // the game under the rate it is paced to
    NSProcessInfoThermalState heat = NSProcessInfo.processInfo.thermalState;
    bool critical = heat >= NSProcessInfoThermalStateCritical;
    double clock = clock_now(now);
    int cls = clock_class(clock);

    // KosmicKrisp's work seen without its commits: the gaps cannot be found, so never fill (that would be build 249's
    // bursts again).
    if (!uncounted && atomic_load(&game_spans) >= 100 && !atomic_load(&game_commits)) {
        uncounted = true;
        give_up(metal4_hooked ? @"the game's Metal 4 commits do not go through the hook, so its gaps cannot be found"
                              : @"no Metal 4 hook, so the game's gaps cannot be found");
    }
    // Probes: each second while a game runs, each tick while armed; sent at the first moment nothing is in flight. None
    // when turned off, so "off" puts nothing on the GPU.
    if (keep_mode != ModeOff && (running || armed) && !probe_waiting && now >= probe_due) {
        probe_waiting = true;
        probe_deadline = now + ProbeWaitNs;
    }
    bool broken = uncounted || atomic_load(&keep_failed);
    if (!armed) {
        // It starts when the game is under its pace with the GPU at least 80 % busy below the highest clock, whatever
        // the heat (build 252's session fell to the lowest clock at `nominal`); the report says what it waits for.
        NSString *wait = broken                 ? (uncounted ? @"the game's commits are not counted" : @"a fill piece failed")
                       : keep_mode == ModeOff   ? @"turned off"
                       : !frames                ? @"no game frames"
                       : !running               ? @"the game is not paced"
                       : critical               ? @"critical heat"
                       : forced                 ? nil
                       : !missing               ? @"the game keeps its pace"
                       : cls == ClockUnknown    ? @"no clock probe yet"
                       : cls == ClockHigh       ? @"the clock at its highest"
                       : busy1 < 0.80           ? [NSString stringWithFormat:@"the GPU %.0f %% busy", busy1 * 100]
                                                : nil;
        arm_ticks = wait ? 0 : arm_ticks + 1;
        if (!wait && arm_ticks >= (forced ? 2 : 4)) {
            armed = true;
            stop_ticks = light_ticks = 0;
            last_class = cls;
            say(@"on (%@): %.1f game frames/s for %ld, the GPU %.0f %% busy, clock probe %.0f us (%@), heat %@",
                ModeNames[keep_mode], fps2, pace, busy1 * 100, clock, ClockNames[cls], heat_name(heat));
            begin_phase(s, true);
            say(@"filling: %@", StageNames[stage]);
        } else {
            publish([NSString stringWithFormat:@"waiting (%@)", wait ?: @"about to start"]);
            return;
        }
    }
    stop_ticks = running ? 0 : stop_ticks + 1;
    // Fill alongside the game overlaps its work, so the busy time without the fill reads low then: not counted.
    light_ticks = real1 < 0.5 && !(filling && stage == StageAlongside) ? light_ticks + 1 : 0;
    NSString *why = broken                ? @"it cannot fill"
                  : stop_ticks >= 8       ? @"the game's frames stopped"
                  : critical              ? @"critical heat"
                  : forced                ? nil
                  : keep_mode == ModeOff  ? @"turned off"
                  : light_ticks >= 20     ? @"the game and app kept the GPU under 50 % busy for 5 s"
                                          : nil;
    if (why) {
        say(@"off (%@); the last %@: %@", why, filling ? StageNames[stage] : @"pause", phase_summary(s));
        armed = filling = holding = false;
        rate_ms = 0;
        arm_ticks = 0;
        publish(@"waiting (just stopped)");
        return;
    }
    phase.ticks++;
    phase.classes[cls]++;
    if (clock > 0) {
        phase.clock_sum += clock;
        phase.clocked++;
    }
    if (busy1 > phase.busiest) phase.busiest = busy1;
    double into = (now - phase.start.t) / 1e9;
    bool rose = false;
    if (cls != ClockUnknown && last_class != ClockUnknown && cls != last_class) {
        rose = cls > last_class;
        say(@"clock %@ to %@ (probe %.0f us) %.1f s into the %@, the GPU %.0f %% busy (%.0f %% without the fill), "
            @"%.1f game frames/s, heat %@", ClockNames[last_class], ClockNames[cls], clock, into,
            filling ? StageNames[stage] : @"pause", busy1 * 100, real1 * 100, fps1, heat_name(heat));
        if (phase.changed < 0 && (filling ? rose : !rose)) phase.changed = into;
        if (filling && rose) best_stage = stage;
    }
    if (cls != ClockUnknown) last_class = cls;
    // A/B: filling and pausing in turn, each logged with the one before.
    if (keep_mode == ModeAB || forced) {
        double length = forced ? 10 : filling ? 60 : 20;
        if (into >= length) {
            NSString *before = filling ? StageNames[stage] : @"pause";
            NSString *summary = phase_summary(s);
            begin_phase(s, !filling);
            say(@"%@ now; the %@ before: %@", filling ? StageNames[stage] : @"pause", before, summary);
        }
    }
    // The most fill while the game is under its pace below the highest clock; still no higher clock after 7 s of it,
    // the next fill (narrow, then wide; alongside the game only in the "force" test).
    bool most = filling && (forced || (missing && cls != ClockHigh));
    stuck_ticks = most && !rose ? stuck_ticks + 1 : 0;
    if (!forced && stuck_ticks >= StageTicks && stage < StageWide) {
        say(@"no higher clock after 7 s of %@ (the GPU up to %.0f %% busy in a second); now %@", StageNames[stage],
            phase.busiest * 100, StageNames[stage + 1]);
        stage++;
        stuck_ticks = 0;
    }
    // How much: all it can then; at a middle clock with the game at its pace, enough for about 90 % busy; else none.
    NSString *state;
    if (!filling) {
        rate_ms = 0;
        holding = false;
        state = @"armed, pausing (A/B)";
    } else if (most) {
        rate_ms = stage == StageAlongside ? 1000 : 250;
        holding = false;
        state = [NSString stringWithFormat:@"filling all it can (%@)", StageNames[stage]];
    } else if (cls == ClockMiddle) {
        if (!holding) rate_ms = fmax(keep1 * 1000 * 0.85, 50);
        holding = true;
        rate_ms = fmin(fmax(rate_ms + 100 * (0.90 - busy1), 0), 700);
        state = [NSString stringWithFormat:@"holding about 90 %% busy (%@, up to %.0f ms a second)", StageNames[stage],
                                           rate_ms];
    } else {
        rate_ms = 0;
        holding = false;
        state = cls == ClockHigh ? @"armed, no fill at the highest clock" : @"armed, no fill (the game keeps its pace)";
    }
    publish(state);
}

static void *keep_main(void *unused) {
    pthread_setname_np("pinguin keep-up");
    @autoreleasepool {
        NSError *error = nil;
        id<MTLDevice> device = keep_queue.device;
        id<MTLLibrary> library = [device newLibraryWithSource:SpinSource options:nil error:&error];
        id<MTLFunction> function = [library newFunctionWithName:@"keep_spin"];
        keep_spin = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
        if (!keep_spin) {
            give_up([NSString stringWithFormat:@"the fill kernel did not build (%@)",
                                               error.localizedDescription ?: @"no reason given"]);
            return NULL;
        }
    }
    atomic_store(&keep_started, true);
    uint64_t now = now_ns(), next_tick = now + TickNs, refilled = now;
    double bucket = 0;
    for (;;) {
        @autoreleasepool {
            now = now_ns();
            if (now >= next_tick) {
                tick(now);
                next_tick += TickNs;
                if (next_tick <= now) next_tick = now + TickNs;
            }
            bool fill = armed && filling && rate_ms > 0 && !atomic_load(&keep_failed);
            bucket = fill ? fmin(bucket + rate_ms * ((now - refilled) / 1e9), BucketCapMs) : 0;
            refilled = now;
            // Asked before looking, so a gap that begins after the look still wakes the thread.
            atomic_store(&want_idle, fill || probe_waiting);
            long app = 0, game = 0;
            in_flight(&app, &game);
            int queued = atomic_load(&keep_queued);
            if (probe_waiting && queued < 2 && ((!app && !game) || now >= probe_deadline)) {
                probe_waiting = false;
                probe_due = now + (armed ? TickNs : 4 * TickNs);
                commit_spin(probe_count++ % 8 ? ProbeSteps : FullSteps, 1, PieceProbe);
                continue;
            }
            os_unfair_lock_lock(&report_lock);
            double piece = piece_ms;
            os_unfair_lock_unlock(&report_lock);
            if (fill) {
                bool alongside = stage == StageAlongside;
                int skip = queued >= 2             ? SkipQueued
                         : !alongside && game      ? SkipGame
                         : !alongside && app       ? SkipApp
                         : bucket < piece          ? SkipBudget
                                                   : -1;
                if (skip < 0) {
                    commit_spin(fill_steps(now), stage == StageWide ? WideGroups : 1, PieceFill);
                    bucket -= piece;
                    continue;
                }
                os_unfair_lock_lock(&report_lock);
                window.skips[skip]++;
                os_unfair_lock_unlock(&report_lock);
            }
            // Sleep until the next tick, the probe's deadline or enough budget; a gap beginning (when asked) and each
            // piece done wake it sooner.
            uint64_t until = next_tick;
            if (probe_waiting && probe_deadline > now && probe_deadline < until) until = probe_deadline;
            if (fill && bucket < piece) {
                uint64_t refill = now + (uint64_t)((piece - bucket) / rate_ms * 1e9);
                if (refill < until) until = refill;
            }
            if (until > now) dispatch_semaphore_wait(keep_wake, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(until - now)));
        }
    }
    return NULL;
}

void KeepUpInstall(id<MTLDevice> device, void (^log)(NSString *line), void (*totals)(uint64_t *busy_ns, uint64_t *keep_ns)) {
    os_unfair_lock_lock(&log_lock);
    keep_log = log;
    os_unfair_lock_unlock(&log_lock);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *mode = [NSUserDefaults.standardUserDefaults stringForKey:@"keepGPUUp"];
        for (int i = 0; i < Modes; i++)
            if ([mode isEqualToString:ModeNames[i]]) keep_mode = i;
        keep_totals = totals;
        keep_wake = dispatch_semaphore_create(0);
        keep_queue = [device newCommandQueue];
        keep_out = [device newBufferWithLength:WideGroups * GroupThreads * sizeof(float)
                                       options:MTLResourceStorageModePrivate];
        if (!keep_queue || !keep_out) {
            give_up(@"no queue or buffer for the fill");
            return;
        }
        keep_queue.label = @"Pinguin keep-up";
        GPUPassesIgnore(keep_queue);
        hook_metal4(device);
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        if (pthread_create(&thread, &attributes, keep_main, NULL)) give_up(@"its thread did not start");
        pthread_attr_destroy(&attributes);
    });
}

NSString *KeepUpReport(double seconds) {
    static uint64_t frames_reported, commits_reported;  // the main thread's
    uint64_t now = now_ns();
    os_unfair_lock_lock(&flight_lock);
    if (idle_since) {
        if (now > idle_since) nothing_ns += now - idle_since;
        idle_since = now;
    }
    uint64_t nothing = nothing_ns, gaps = nothing_count;
    long fewest = flight_fewest;
    nothing_ns = nothing_count = 0;
    flight_fewest = flight[WorkApp] + flight[WorkGame];
    os_unfair_lock_unlock(&flight_lock);
    os_unfair_lock_lock(&report_lock);
    Window w = window;
    NSString *state = shown_state;
    memset(&window, 0, sizeof(window));
    os_unfair_lock_unlock(&report_lock);
    uint64_t frames_now = atomic_load(&frames_total), commits_now = atomic_load(&game_commits);
    uint64_t frames = frames_now - frames_reported, commits = commits_now - commits_reported;
    frames_reported = frames_now;
    commits_reported = commits_now;
    if (seconds <= 0) return nil;
    os_unfair_lock_lock(&log_lock);
    NSString *problem = keep_problem;
    os_unfair_lock_unlock(&log_lock);
    if (problem) return [NSString stringWithFormat:@"; keep-up off: %@", problem];
    if (!atomic_load(&keep_started)) return nil;
    double f = frames ? (double)frames : 1;
    NSString *doing = state ?: @"starting";
    NSMutableString *line = [NSMutableString stringWithFormat:
        @"; keep-up %@, %@: nothing in flight %.2f ms a game frame (%.2f times), fewest in flight %ld, %.0f Metal 4 "
        @"commits/s%@; clock probe %.0f us mean, %.0f fastest (%llu probes",
        ModeNames[keep_mode], doing, nothing / 1e6 / f, gaps / f, fewest, commits / seconds,
        metal4_hooked ? @"" : @" (no Metal 4 hook)", w.probes ? w.probe_sum / w.probes : 0.0, w.probe_min, w.probes];
    if (w.full_probes) [line appendFormat:@", the %d-step ones %.0f us", FullSteps, w.full_sum / w.full_probes];
    [line appendString:@")"];
    if (w.pieces || w.skips[SkipGame] || w.skips[SkipApp] || w.skips[SkipBudget] || w.skips[SkipQueued])
        [line appendFormat:@"; filled %.2f ms a game frame (%.1f pieces, %llu wide, %.0f us each, clock from the narrow "
                           @"ones %.0f us); not filled when woken: %llu game in flight, %llu app in flight, %llu budget, "
                           @"%llu two queued",
                           w.piece_ns / 1e6 / f, w.pieces / f, w.wide, w.pieces ? w.piece_ns / 1e3 / w.pieces : 0.0,
                           w.clock_pieces ? w.clock_piece_sum / w.clock_pieces : 0.0, w.skips[SkipGame],
                           w.skips[SkipApp], w.skips[SkipBudget], w.skips[SkipQueued]];
    if (w.failures) [line appendFormat:@"; %llu pieces failed", w.failures];
    return line;
}
