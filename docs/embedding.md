# Embedding and CLI Guide

Pinguin can be embedded directly in an iOS/Darwin or Linux application via `include/mdnative.h`, or invoked from the command line on a Linux test host using `mdlinux`.

## C Embedding API (`include/mdnative.h`)

### Source files to compile

- **Common core:** `core/*.c`
- **Darwin / iOS:** `core/entry_darwin.S`, `core/hostcall_darwin.S`, `host/host_darwin.c`
- **Linux host:** `core/entry_linux.S`, `core/hostcall_linux.S`, `host/host_linux.c`
- **Optional OpenGL ES / EGL bridge:** `gl/host_gl.c` (plus guest libraries `libEGL.so.1` and `libGLESv2.so.2` installed inside the guest rootfs)
- **Optional Vulkan 1.4 bridge:** `vk/host_vk.c` (plus guest library `libvulkan.so.1` installed inside the guest rootfs, forwarding to KosmicKrisp on iOS or the system Vulkan loader on Linux)

### Running a guest program

```c
#include "mdnative.h"

const char *argv[] = {"/usr/bin/bash", "/opt/app/start.sh", NULL};
const char *envp[] = {
    "PATH=/usr/local/bin:/usr/bin:/bin",
    "HOME=/home/deck",
    "LANG=C.UTF-8",
    NULL,
};

md_native_config cfg = {
    .root      = "/var/mobile/Containers/.../rootfs",
    .argv      = argv,
    .envp      = envp,
    .cwd       = "/home/deck",
    .stdio     = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO},
    .log_fd    = STDERR_FILENO,
    .jit_bytes = 0, // 0 selects 256 MiB
    .x18_raw   = 0, // keep 0 on Darwin/iOS so x18 is virtualized
};

int status = md_native_run(&cfg);
```

`md_native_run` blocks until the initial guest process and its children finish, returning the initial process's POSIX wait status. Multiple guest entrypoints (for example, an X11 server and an X11 client) can run concurrently by calling `md_native_run` from separate host `pthread`s in the same host process.

### Connecting to a guest Unix socket

Guest `AF_UNIX` sockets are kept isolated inside Pinguin's virtual namespace so they do not depend on host filesystem permissions or path-length limits. Host code connects to a listening guest socket (such as `Xtigervnc`'s `/tmp/screen` RFB socket) with:

```c
int fd = md_native_connect_unix("/tmp/screen");
```

The path must be absolute and contain no symlinks. Returns a connected host socket descriptor, or `-1` with `errno` set if nothing is listening yet.

### Registering hostcalls (OpenGL ES / EGL or custom functions)

To expose host C functions to guest libraries:

```c
#include "mdnative.h"
#include "host_gl.h"
#include <dlfcn.h>

void *egl  = dlopen("libEGL.dylib", RTLD_NOW | RTLD_LOCAL);
void *gles = dlopen("libGLESv2.dylib", RTLD_NOW | RTLD_LOCAL);

size_t count = 0;
const md_native_hostcall *table = md_gl_host_table(egl, gles, &count);
md_native_set_hostcalls(table, count);
```

For Vulkan, install `build/linux/vk/libvulkan.so.1` in the guest root, put it first on the program's `LD_LIBRARY_PATH`, and register `md_vk_host_table(vulkan, table, count, &count)` (`host_vk.h`), which keeps the GLES table beside it; pass `NULL, 0` without one.

Custom hostcall signatures use the compact encoding documented in `core/hostcall.h`: the first character is the return type, followed by one character per argument (`v` void, `c`/`b` int8/uint8, `h`/`H` int16/uint16, `i`/`u` int32/uint32, `l`/`p` 64-bit integer/pointer, `f` float, `d` double).

### Dumping live guest state, lifecycle, devices, and x86 launch hooks

- **Early JIT authorization:** Call `md_native_prepare(jit_bytes)` at launch while StikDebug is still attached so the dual-mapped translation cache and native FEX JIT pool are authorized once up front.
- **Diagnostics:** Call `md_native_dump()` (or send `SIGUSR2` to `mdlinux`) to log every active guest process, thread, and in-progress syscall; `md_native_thread_report()` and `md_native_memory_report()` log CPU hot threads and memory breakdown.
- **Backgrounding & shutdown:** `md_native_set_paused()` pauses both guest CPU threads and Vulkan queue submissions cleanly when an iOS app moves to the background; `md_native_kill_all()` ends every guest process so another session can start cleanly.
- **Direct GPU presentation:** `md_native_set_presenter()` receives fullscreen Vulkan swapchain frames as zero-copy `MTLTexture` handles (`vkGetMemoryMetalHandleEXT`), with `md_native_set_pace()` / `md_native_delay_pace()` for frame-pacing and frame generation.
- **Input and audio:** `md_native_set_gamepad()` drives the virtual Xbox 360 controller at `/dev/input/event0`, `md_native_set_audio_sink()` receives mixed 48 kHz S16_LE stereo PCM from the 16-stream ALSA sound card (`/dev/snd/pcmC0D0p` / `/dev/pinguin-audio`), and `md_native_x11_*` injects XTEST keyboard/mouse input and queries pointer capture, cursor image, and RANDR resizes.
- **Transparent x86 & Steam compat redirects:** `md_native_set_x86_interp()` routes `x86-64` and `i386` ELFs through `steam/x86-exec` (like Linux `binfmt_misc`), and `md_native_add_exec_redirect()` redirects container wrappers (`fex-compat-tool`, `SteamLinuxRuntime_*/_v2-entry-point`, `pressure-vessel-wrap`) through `steam/compat-exec`.

## `mdlinux` CLI Runner (`frontend/main_linux.c`)

```sh
mdlinux --root DIR [--env K=V]... [--cwd DIR] \
        [--wait-unix PATH] [--export-unix GUEST=HOST]... \
        -- PROGRAM ARGS... [::: PROGRAM ARGS...]...
```

- `--root DIR`: Host directory serving as guest `/`.
- `--cwd DIR`: Initial guest working directory (defaults to `/`).
- `--env K=V`: Add or override a guest environment variable.
- `:::`: Launches an additional guest program concurrently inside the same Pinguin instance.
- `--wait-unix PATH`: Waits for the first program to bind guest Unix socket `PATH` before starting subsequent programs (used to start `Xtigervnc` before X11 clients).
- `--export-unix GUEST=HOST`: Relays a host Unix socket at `HOST` to a guest Unix socket at `GUEST`.

## X11 Session Recorder (`tools/session.py`)

For bringing up graphical applications on a Linux host without an iPhone:

```sh
python3 tools/session.py --seconds 300 --every 30 --gl --out /tmp/session \
    -- /opt/pinguin/glxgears
```

Starts `Xtigervnc` and the target program inside `mdlinux`, captures periodic PNG screenshots (`screen-NNN.png`) over RFB, and writes the full diagnostic log to `log.txt`.

## Environment Variables

| Variable | Effect |
| --- | --- |
| `MD_NATIVE_PAGE_SIZE` | Overrides the reported host page size on Linux (set to `16384` to reproduce iOS 16 KiB pages). |
| `MD_NATIVE_TRACE` | Non-zero integer enables per-syscall tracing to `log_fd`. |
| `MD_NATIVE_TRACE_ONLY` | Comma-separated syscall names or process filter limiting `MD_NATIVE_TRACE` output. |
| `MD_NATIVE_LOG_EXITS` | Set to `1` to log non-zero exits and signals, or `all` to log every process exit. |
| `MD_NATIVE_STATS` | Prints translation cache, block chaining, reset, and memory mapping statistics on exit. |
| `MD_NATIVE_LAZY_FORK` | Set to `1` to enable opt-in copy-on-write fork snapshots instead of freezing the parent. |
| `MD_NATIVE_FEX_JIT` | Set to `native` to let FEX execute its generated AArch64 code directly inside Pinguin's authorized JIT pool (`0x4d46`). |
| `MD_NATIVE_JIT_DUAL` | Set to `1` on Linux to exercise iOS's dual-mapped RW/RX FEX JIT pool views. |
| `MD_NATIVE_EMULATE_LOW4G` | Set to `1` on Linux to refuse host mappings below 4 GiB and exercise iOS's virtual `< 4 GiB` aperture. |
| `MD_NATIVE_X86_INTERP` | Guest interpreter path for transparent `x86-64`/`i386` ELF execution (`md_native_set_x86_interp`). |
| `MD_NATIVE_EXEC_REDIRECT` | Comma-separated `suffix=replacement` exec redirects (`md_native_add_exec_redirect`). |
| `MD_NATIVE_DEBUG_WAIT` | Logs deadlock-detector thread wait/running/frozen counts. |
| `MD_NATIVE_X18` | Set to `raw` in `mdlinux` to leave guest `x18` unvirtualized (host probing only). |
| `MD_EMULATE_SEQPACKET` | Forces `SOCK_SEQPACKET` emulation over datagram sockets on Linux (always active on Darwin). |
| `MD_TEST_GL` | Directory containing host `libEGL.so.1` and `libGLESv2.so.2` for `mdlinux` GL forwarding. |
| `MD_TEST_HOSTCALLS` | Registers synthetic test hostcalls in `mdlinux` for `tests/guest/hostcall.c`. |
