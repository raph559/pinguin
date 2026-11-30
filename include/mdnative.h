#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *root;               // host directory holding the guest root filesystem
    const char *const *argv;        // guest argv; argv[0] is the guest path to run
    const char *const *envp;
    const char *cwd;                // guest working directory, "/" when NULL
    int stdio[3];                   // host fds for guest fds 0, 1 and 2
    int log_fd;                     // host fd for "MD NATIVE" diagnostics
    size_t jit_bytes;               // translation cache size; 0 selects 256 MiB
    int x18_raw;                    // leave guest x18 in the host register (probe of the host's behaviour)
} md_native_config;

// Runs the guest program and every process it starts; returns the first process's wait status.
int md_native_run(const md_native_config *cfg);

// Connects to the guest AF_UNIX stream socket bound at guest_path (absolute, no symlinks).
// Returns a host socket fd, or -1 with errno set while nothing listens there.
int md_native_connect_unix(const char *guest_path);

// Logs every guest process and thread, with the syscall each one is in.
void md_native_dump(void);
// Logs, per guest process, its threads that used the most processor time since the last call (by name and tid).
void md_native_thread_report(void);
// Logs what the app's memory is made of: written and compressed pages (what the iOS memory limit counts) of the
// translation cache, of each guest program, and of the rest of the app (where the host can tell).
void md_native_memory_report(void);

// Sends SIGKILL to every guest process. Each md_native_run then returns as its process ends, so a host can end a
// session and start another in the same process.
void md_native_kill_all(void);
// Sends a Linux signal (its Linux number) to every guest process.
void md_native_signal_all(int sig);

// While paused, guest Vulkan programs wait at their next queue submission. A host app pauses when it stops being in
// front: iOS refuses graphics work from the background, which loses the program its Vulkan device for good.
void md_native_set_gpu_paused(int paused);

// A host function guest code can call; `sig` is described in core/hostcall.h.
typedef struct { const void *fn; const char *sig; } md_native_hostcall;
// Guest code reaches calls[i] with `mov x16, #i; mov x8, #0x4d44; svc #0`. The table must stay valid.
void md_native_set_hostcalls(const md_native_hostcall *calls, size_t count);

// The state of the virtual Xbox 360 controller at /dev/input/event0. Sticks point as Linux's do (down and right are
// positive), triggers are 0 to 255, the d-pad is -1, 0 or 1 in each direction.
enum { MD_PAD_A = 1 << 0, MD_PAD_B = 1 << 1, MD_PAD_X = 1 << 2, MD_PAD_Y = 1 << 3, MD_PAD_LB = 1 << 4,
       MD_PAD_RB = 1 << 5, MD_PAD_BACK = 1 << 6, MD_PAD_START = 1 << 7, MD_PAD_GUIDE = 1 << 8, MD_PAD_LS = 1 << 9,
       MD_PAD_RS = 1 << 10 };
typedef struct {
    uint32_t buttons;  // MD_PAD_ bits
    int16_t lx, ly, rx, ry;
    uint8_t lt, rt;
    int8_t hat_x, hat_y;
} md_native_gamepad;
void md_native_set_gamepad(const md_native_gamepad *state);

// What guest programs write to /dev/pinguin-audio (signed 16-bit little-endian stereo at 48 kHz, as Pinguin's ALSA
// configuration sends it) can be read from the socket `sink` receives at each open; the receiver closes it. Writes
// wait while nothing reads, so reading at playback speed paces the program. Without a sink the device does not open.
void md_native_set_audio_sink(void (*sink)(int fd, void *context), void *context);
