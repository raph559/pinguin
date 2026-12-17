#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *root;               // host directory holding the guest root filesystem
    const char *const *argv;        // guest argv; argv[0] is the guest path to run
    const char *const *envp;
    const char *cwd;                // guest working directory, "/" when NULL
    int stdio[3];                   // host fds for guest fds 0, 1 and 2
    int log_fd;                     // host fd for "PINGUIN" diagnostics
    size_t jit_bytes;               // translation cache size; 0 selects 256 MiB
    int x18_raw;                    // leave guest x18 in the host register (probe of the host's behaviour)
    int *pid;                       // when set, gets the first process's guest pid once it starts, which also
                                    // names its session (pinguin_native_signal_session)
} pinguin_native_config;

// Runs the guest program and every process it starts; returns the first process's wait status.
int pinguin_native_run(const pinguin_native_config *cfg);

// Does now what the first pinguin_native_run does otherwise: reserves the code memory (jit_bytes as in pinguin_native_config)
// and, on iOS under a debugger, has it authorised. A host calls it at launch, while the debugger that gives JIT is
// still attached (StikDebug answers one request and leaves). Returns 0 or a negative Linux errno; once only, later
// calls return the first's result.
int pinguin_native_prepare(size_t jit_bytes);

// Checks the host primitives that processes forked without exec need side by side (core/family.c), on pages of its
// own, and writes each result to log_fd as "PINGUIN family probe: ..." lines. Returns 0 if all passed, 1 if not. Once
// per engine: later calls return the first result. Changes nothing else.
int pinguin_native_family_probe(int log_fd);

// Connects to the guest AF_UNIX stream socket bound at guest_path (absolute, no symlinks).
// Returns a host socket fd, or -1 with errno set while nothing listens there.
int pinguin_native_connect_unix(const char *guest_path);

// Serves AF_UNIX stream connections at guest_path (absolute, no symlinks) from the host: each guest connect() there
// gets a connected socket, and accept receives the other end (blocking, close-on-exec; the host closes it). accept
// runs on the connecting guest thread before connect() returns, so it should hand the fd off quickly. No file appears
// at the path, and descriptors sent over these connections are not passed. Returns 0, or -1 with errno EINVAL or
// EADDRINUSE (the path is served or bound already). Lasts across sessions until pinguin_native_stop_unix.
int pinguin_native_serve_unix(const char *guest_path, void (*accept)(int fd, void *arg), void *arg);
// Stops serving guest_path; returns once no accept call for it is running. Open connections stay open.
void pinguin_native_stop_unix(const char *guest_path);

// Logs every guest process and thread, with the syscall each one is in.
void pinguin_native_dump(void);
// Logs, per guest process, its threads that used the most processor time since the last call (by name and tid).
void pinguin_native_thread_report(void);
// Logs what the app's memory is made of: written and compressed pages (what the iOS memory limit counts) of the
// translation cache, of each guest program, and of the rest of the app (where the host can tell).
void pinguin_native_memory_report(void);

// Sends SIGKILL to every guest process. Each pinguin_native_run then returns as its process ends, so a host can end a
// session and start another in the same process.
void pinguin_native_kill_all(void);
// Sends a Linux signal (its Linux number) to every guest process.
void pinguin_native_signal_all(int sig);
// Sends a Linux signal to every guest process whose program has this file name; returns how many there were.
int pinguin_native_signal_named(const char *name, int sig);
// How many guest processes run a program with this file name.
int pinguin_native_processes_named(const char *name);
// Sends a Linux signal to every guest process in session sid (what a pinguin_native_run starts, less what left it
// with setsid); returns how many there were.
int pinguin_native_signal_session(int sid, int sig);
// How many guest processes are in session sid now.
int pinguin_native_session_processes(int sid);

// What the processes of session sid do, for a loading screen. The totals only grow while the processes live; a
// process that ended takes its counts with it.
typedef struct pinguin_session_activity {
    int processes, threads;
    uint64_t cpu_ns;           // processor time their threads used so far
    uint64_t file_bytes_read;  // what their reads from files returned so far
    uint64_t fex_blocks;       // x86 blocks FEX compiled for them so far
    uint64_t busiest_ns;       // processor time the busiest thread used since the previous call (0 on the first)
    char busiest[16];          // that thread's name (prctl), empty when it has none
} pinguin_session_activity;
// Fills *out; returns how many processes session sid has (0 when none).
int pinguin_native_session_activity(int sid, pinguin_session_activity *out);

// While paused, guest Vulkan programs wait at their next queue submission. A host app pauses when it stops being in
// front: iOS refuses graphics work from the background, which loses the program its Vulkan device for good.
void pinguin_native_set_gpu_paused(int paused);
// Pauses or resumes the whole guest: GPU submissions and guest CPU threads stop cleanly at their next safe point
// without holding host locks. Guest playback is silenced and queued audio is discarded.
void pinguin_native_set_paused(int paused);

// Shows guest Vulkan frames without copying them through the CPU: a program whose window fills the X screen has
// each frame it presents handed to `present` as a Metal texture (an unretained id<MTLTexture>) of width x height,
// already rendered. `present` returns once the GPU has copied it (nonzero), or 0 when it will not show it: that
// swapchain then puts its frames into the X window, as without a presenter. NULL removes it.
typedef int (*pinguin_native_present_fn)(void *texture, unsigned width, unsigned height, void *context);
void pinguin_native_set_presenter(pinguin_native_present_fn present, void *context);
// Frame generation's depth: whether the presenter wants the depth of the frames it is given (off by default: nothing is
// copied). When it does, the guest copies the depth image each frame drew most into, after the frame on its queue, and
// inside `present` pinguin_native_present_depth gives that copy (an unretained id<MTLTexture> of a depth format as the
// game drew it, covering the frame's drawn part) and flags (1: reversed, 1 near and 0 far; 2: upside down from the
// frame, as a GL program's own framebuffer through zink), 1; 0 when the frame came without (a menu, a 2D game, or no
// depth wanted).
void pinguin_native_want_depth(int want);
int pinguin_native_present_depth(void **texture, unsigned *flags);
// The frames a second those programs are paced to from their next shown frame on (10 to 240), in place of the rate
// they were started with (PINGUIN_DISPLAY_HZ): the rate shown changed, or frame generation changing how many frames it
// makes between two of theirs. 0 brings every program back to its own rate from its next shown frame.
void pinguin_native_set_pace(unsigned hz);
// Whether the program shown follows the X screen's size: after each pinguin_native_x11_resize, and once a program that
// starts showing frames from the GPU has shown its first ones, `watcher` is called once, on an engine thread, with the
// size the program renders at and whether that follows the screen. A game may
// size what it renders once, at launch, and keep it while its swapchain follows its window (Tomb Raider rendered at
// 2360x1640 under a screen made 1368x950). The size is the largest colour pass of a frame into an image never shown,
// square ones (shadow and reflection maps) left out, or without one the part of the frame the program draws into. It
// follows when that is the screen's size, or changed in the screen's proportion (a program rendering at a share of its
// window; after a resize only). Told as soon as three frames in a row show it following, else 2 s after the resize or
// the program's first frame with what the last frame showed: the size from before the resize when no frame came since,
// the screen's when the program never drew with the GPU. A new program is one whose process had not shown frames
// before: pauses and loading screens tell nothing again. A resize or a new program before the answer replaces the one
// before it, which is not told. NULL stops watching.
typedef void (*pinguin_native_follow_fn)(int followed, unsigned width, unsigned height, void *context);
void pinguin_native_set_follow_watcher(pinguin_native_follow_fn watcher, void *context);
// Dumps the next `frames` frames a Vulkan program shows from the GPU (16 at most): after each of their render passes,
// every attachment it drew into is sampled on a 12 by 8 grid, and copied whole while 512 MiB last. Once the last frame
// is shown they are written to `directory` (which must exist): frame.txt lists every pass of every frame in order, with
// its attachments, formats, sizes, load and store operations, what its command buffer did since its pass before and
// what the samples show; samples.txt the samples; each whole copy a PNG. The log says how many were written
// ("vulkan: frame dump: ..."). 0 when armed, -1 when a dump is already under way.
int pinguin_native_dump_frames(const char *directory, unsigned frames);
// pinguin_native_dump_frames over four frames: enough to hold a frame drawn right and one drawn wrong when the fault
// comes and goes.
int pinguin_native_dump_frame(const char *directory);
// Moves the schedule those programs keep later by `microseconds`, once, from their next shown frame: frames that wait
// in front of the screen are shown meanwhile, and the next ones wait less.
void pinguin_native_delay_pace(unsigned microseconds);

// A host function guest code can call; `sig` is described in core/hostcall.h.
typedef struct { const void *fn; const char *sig; } pinguin_native_hostcall;
// Resource ownership belongs to one guest process image. Register a static table before launching its clients.
// Tracked calls use the dispatcher. before can edit the outgoing integer registers for this call only.
// complete sees the original guest registers.
typedef struct {
    const uint8_t *tracked;
    size_t count;
    void (*before)(const void *owner, size_t index, uint64_t args[8]);
    void (*complete)(const void *owner, size_t index, const uint64_t args[8], uint64_t result);
    void (*ended)(const void *owner);
} pinguin_native_hostcall_lifecycle;
void pinguin_native_set_hostcall_lifecycle(const pinguin_native_hostcall_lifecycle *hooks);
int pinguin_native_hostcall_owner_pid(const void *owner);  // only during a lifecycle callback
int pinguin_native_hostcall_caller_pid(void);  // the guest process making the host call now, 0 outside one
// Guest code reaches calls[i] with `mov x16, #i; mov x8, #0x4d44; svc #0`. The table must stay valid.
void pinguin_native_set_hostcalls(const pinguin_native_hostcall *calls, size_t count);
// Calls the host marks fast (fast[i] nonzero; set after the table): short, never blocking, never calling back into
// guest code (recording Vulkan commands). Those whose arguments all travel in registers the same way on the guest
// and the host (no 8- or 16-bit integer, at most eight of each kind) are made from translated code on the host's
// stack, without leaving it for the dispatcher, which saves and restores every register. NULL clears them.
void pinguin_native_set_fast_hostcalls(const uint8_t *fast, size_t count);
// Enabled by default. When disabled, calls made from translated code skip the per-call count and timer.
// The setting takes effect on the next call. Dispatcher calls, GPU and frame measurements keep their own counters.
void pinguin_native_set_fast_hostcall_timing(int enabled);
// The four host functions guest code spent the most time in since the last report: "name N x, T ms in all, longest
// L ms; ..." (name_of(index) names them, or NULL), into out. Empty when none was called.
void pinguin_native_hostcall_report(char *out, size_t cap, const char *(*name_of)(size_t index));
// How many times host function `index` was called in the window the last pinguin_native_hostcall_report closed.
uint64_t pinguin_native_hostcall_window_calls(size_t index);
// The six Linux system calls made most often since the last report: "name N x, T ms; ..." into out, the time
// including waiting (futex, ppoll). Empty when none was made.
void pinguin_native_syscall_report(char *out, size_t cap);
// The four paths opened or checked most since the last report (openat, faccessat, newfstatat): "path N x (F failed);
// ..." into out, a long path shortened to its end. Empty when none was.
void pinguin_native_path_report(char *out, size_t cap);
// Path resolves since the last report: those one host lookup answered and those that walked the path one name at a
// time, with their cost. Empty when there were none.
void pinguin_vfs_lookup_report(char *out, size_t cap);

// The state of the virtual Xbox 360 controller at /dev/input/event0. Sticks point as Linux's do (down and right are
// positive), triggers are 0 to 255, the d-pad is -1, 0 or 1 in each direction.
enum { PINGUIN_PAD_A = 1 << 0, PINGUIN_PAD_B = 1 << 1, PINGUIN_PAD_X = 1 << 2, PINGUIN_PAD_Y = 1 << 3, PINGUIN_PAD_LB = 1 << 4,
       PINGUIN_PAD_RB = 1 << 5, PINGUIN_PAD_BACK = 1 << 6, PINGUIN_PAD_START = 1 << 7, PINGUIN_PAD_GUIDE = 1 << 8, PINGUIN_PAD_LS = 1 << 9,
       PINGUIN_PAD_RS = 1 << 10 };
typedef struct {
    uint32_t buttons;  // PINGUIN_PAD_ bits
    int16_t lx, ly, rx, ry;
    uint8_t lt, rt;
    int8_t hat_x, hat_y;
} pinguin_native_gamepad;
void pinguin_native_set_gamepad(const pinguin_native_gamepad *state);
// How many opens of that controller are live: 0 when no guest program reads it (counted as of the last
// pinguin_native_set_gamepad, which notices the ones closed since).
int pinguin_native_gamepad_readers(void);
// Force feedback a program plays on that controller (EV_FF: rumble, and periodic effects as rumble, scaled by its gain,
// as Linux's xpad plays them): the levels of its strong (low-frequency) and weak (high-frequency) motor, 0 to 65535,
// each time either changes; 0, 0 stops. Called on the layer's own thread. NULL drops it; the effects play unheard.
void pinguin_native_set_rumble_sink(void (*sink)(uint16_t strong, uint16_t weak, void *context), void *context);

// Keyboard and mouse input into the guest's X session, through its X server's XTEST extension (core/xinput.c): keys by
// keysym, buttons (1 left, 2 middle, 3 right, 4/5 wheel up/down), and motion by an amount, which games that capture
// the pointer need (RFB only places it). Open with the server's socket, e.g. "/tmp/.X11-unix/X0": 0, or -1 when no
// X server answers there. The connection ends by itself with the server. The others return 0, or -1 when it is not
// open or the keysym has no key.
int pinguin_native_x11_input_open(const char *socket_path);
void pinguin_native_x11_input_close(void);
// Requests WM_DELETE_WINDOW on a unique viewable client window with this exact title. Use a fresh connected X11 fd.
// Returns 0 after the server accepts the event, -1 if unsafe, unsupported, or unanswered within one second.
int pinguin_native_x11_close_window(int fd, const char *title);
// The titles of the window manager's client windows (_NET_CLIENT_LIST), each followed by a newline, into out (cap
// bytes, NUL-terminated). Use a fresh connected X11 fd. Returns how many, 0 before a window manager runs, -1 if the
// server does not answer within one second.
int pinguin_native_x11_window_titles(int fd, char *out, size_t cap);
// The box on the X screen around the windows shown (viewable top-level windows of at least 16x16 pixels), for a
// front end to scale it to fit as gamescope does with a window smaller than the screen (a game's splash, a launcher).
// Use a fresh connected X11 fd. 1 with the box, 0 when the windows cover the whole screen or none is shown, -1 if the
// server does not answer within one second.
int pinguin_native_x11_shown_area(int fd, int *x, int *y, int *width, int *height);
// The same, and in `why` what each window counted for: its geometry, its size hints and the part of it shown, as
// "0x400001 2248x1206+0+0 max 1024x640: 1024x640+0+0; ..." (a frame: the hints of the program's window it holds).
int pinguin_native_x11_shown_area_why(int fd, int *x, int *y, int *width, int *height, char *why, size_t cap);
int pinguin_native_x11_key(uint32_t keysym, int pressed);
int pinguin_native_x11_button(int button, int pressed);
int pinguin_native_x11_motion(int dx, int dy);
// 1 when a program has captured the pointer (it grabbed it: a game's mouse look), 0 when the pointer is free (menus,
// desktop programs), -1 when that cannot be told. A round trip to the X server.
int pinguin_native_x11_pointer_captured(void);
// The pointer's place on the X screen and its shape, for a front end to draw it (the screen comes without it): its
// image is width x height pixels, ARGB with premultiplied alpha, its hot spot at (xhot, yhot) placed at (x, y); a
// program that hides it gives an image that is all transparent. serial changes with the shape. Fills up to
// max_pixels of `pixels` (width and height are 0 for a bigger one): 0, or -1 when it cannot be told.
typedef struct { int16_t x, y; uint16_t width, height, xhot, yhot; uint32_t serial; } pinguin_native_cursor;
int pinguin_native_x11_cursor(pinguin_native_cursor *cursor, uint32_t *pixels, size_t max_pixels);
// Goes up each time the shape shown changes (the server reports it; a new connection counts as one): read the shape
// again only then. Costs nothing.
unsigned pinguin_native_x11_cursor_changes(void);
// Where the pointer is on the X screen: 0, or -1. A round trip, smaller than pinguin_native_x11_cursor's.
int pinguin_native_x11_pointer_position(int *x, int *y);
// Current X11 QueryPointer modifier+button mask (Button1Mask 0x100, Button2Mask 0x200, Button3Mask 0x400), or -1.
int pinguin_native_x11_pointer_buttons(void);
// Resizes the guest X screen live via RANDR (even dimensions, >= 320x200). Fullscreen clients resized by the WM
// recreate their Vulkan swapchains automatically. Returns 0 on success, -1 on failure.
int pinguin_native_x11_resize(int width, int height);

// What guest programs write to /dev/pinguin-audio (signed 16-bit little-endian stereo at 48 kHz, as Pinguin's ALSA
// configuration sends it) can be read from the socket `sink` receives at each open; the receiver closes it. Writes
// wait while nothing reads, so reading at playback speed paces the program. Without a sink the device does not open.
void pinguin_native_set_audio_sink(void (*sink)(int fd, void *context), void *context);

// Optional direct output for the ALSA mixer. Register before opening streams. The sink runs on the card's clock
// thread and must copy the 48 kHz stereo frames without blocking. NULL data ends the last stream.
void pinguin_native_set_pcm_sink(void (*sink)(const int16_t *samples, size_t frames));
// Host output hook, called at registration and on transitions, serialized with the PCM sink.
// Silence guest sources and discard their queued samples. Do not call back into the engine.
void pinguin_native_set_audio_pause_sink(void (*sink)(int paused));

// Transparent binfmt_misc-style interpreter for x86-64 and i386 ELFs executed from ARM64 (e.g. Steam launching a
// "native" Linux x86-64 game). Pass a guest path such as "/opt/pinguin/steam-bin/x86-exec", or NULL to disable.
void pinguin_native_set_x86_interp(const char *guest_path);
// Generic execve suffix redirect: executing a resolved guest path ending with `suffix` invokes `replacement` with
// [replacement, resolved_path, orig_argv[1..]]. Pass NULL to clear all redirects.
void pinguin_native_add_exec_redirect(const char *suffix, const char *replacement);
void pinguin_native_clear_exec_redirects(void);
