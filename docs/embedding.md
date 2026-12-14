# Embedding Pinguin

An app embeds Pinguin through `include/pinguin.h`. On a Linux machine, the `pinguin-linux` runner does the same from the command line.

## Source files

Compile `core/*.c` and, for Darwin (iOS), `core/entry_darwin.S`, `core/hostcall_darwin.S` and `host/host_darwin.c`; for Linux, `core/entry_linux.S`, `core/hostcall_linux.S` and `host/host_linux.c`.

The graphics bridges are optional. For OpenGL ES and EGL, add `gl/host_gl.c` and install the guest libraries `libEGL.so.1` and `libGLESv2.so.2` in the guest root. For Vulkan 1.4, add `vk/host_vk.c` and install the guest `libvulkan.so.1`, which forwards to KosmicKrisp on iOS or to the system Vulkan loader on Linux.

## Running a guest program

```c
#include "pinguin.h"

const char *argv[] = {"/usr/bin/bash", "/opt/app/start.sh", NULL};
const char *envp[] = {
    "PATH=/usr/local/bin:/usr/bin:/bin",
    "HOME=/home/deck",
    "LANG=C.UTF-8",
    NULL,
};

pinguin_native_config cfg = {
    .root      = "/var/mobile/Containers/.../rootfs",
    .argv      = argv,
    .envp      = envp,
    .cwd       = "/home/deck",
    .stdio     = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO},
    .log_fd    = STDERR_FILENO,
    .jit_bytes = 0, // 0 selects 256 MiB
    .x18_raw   = 0, // keep 0 on Darwin/iOS so x18 is virtualized
};

int status = pinguin_native_run(&cfg);
```

`pinguin_native_run` blocks until the first guest process and every process it started have finished, and returns the first one's POSIX wait status. To run several programs side by side (an X server and its clients, say), call `pinguin_native_run` from separate threads of the same host process.

## Connecting to a guest Unix socket

Guest `AF_UNIX` sockets live in Pinguin's own namespace, so host file permissions and path-length limits don't apply to them. Host code connects to one a guest program listens on, such as `Xtigervnc`'s RFB socket at `/tmp/screen`, with:

```c
int fd = pinguin_native_connect_unix("/tmp/screen");
```

The path has to be absolute, with no symlinks. It returns a connected host socket, or `-1` with `errno` set while nothing listens there yet.

The other way round, the host can serve a guest path itself:

```c
static void accepted(int fd, void *arg) { /* hand fd to a thread; close it when done */ }

pinguin_native_serve_unix("/tmp/service.sock", accepted, NULL);
/* ... */
pinguin_native_stop_unix("/tmp/service.sock");
```

Each guest `connect()` to the path gets a connected stream socket, and `accepted` receives the host end on the guest's thread before `connect()` returns. No file appears at the path, and descriptors sent over these connections are not passed.

## Hostcalls

Guest libraries call host functions through a table the host registers. For OpenGL ES and EGL, `host_gl.h` builds it from the host's libraries:

```c
#include "pinguin.h"
#include "host_gl.h"
#include <dlfcn.h>

void *egl  = dlopen("libEGL.dylib", RTLD_NOW | RTLD_LOCAL);
void *gles = dlopen("libGLESv2.dylib", RTLD_NOW | RTLD_LOCAL);

size_t count = 0;
const pinguin_native_hostcall *table = pinguin_gl_host_table(egl, gles, &count);
pinguin_native_set_hostcalls(table, count);
```

For Vulkan, install `build/linux/vk/libvulkan.so.1` in the guest root, put it first on the program's `LD_LIBRARY_PATH`, and register `pinguin_vk_host_table(vulkan, table, count, &count)` (`host_vk.h`), which keeps the GLES table beside it; pass `NULL, 0` without one.

Guest code reaches entry `i` of the table with `mov x16, #i; mov x8, #0x4d44; svc #0`. A custom hostcall's signature is a string, described in `core/hostcall.h`: the return type, then one letter per argument. `v` is void, `c`/`b` int8/uint8, `h`/`H` int16/uint16, `i`/`u` int32/uint32, `l`/`p` a 64-bit integer or pointer, `f` float and `d` double.

## Other calls

- `pinguin_native_prepare(jit_bytes)` reserves the translation cache (and the native FEX JIT pool) and has it authorized. Call it at launch, while the debugger is still attached.
- `pinguin_native_dump()` (or `SIGUSR2` to `pinguin-linux`) logs every guest process and thread and the syscall each one is in, to `log_fd`. `pinguin_native_thread_report()` logs CPU time per thread and `pinguin_native_memory_report()` what the app's memory is made of.
- `pinguin_native_set_paused()` stops guest CPU threads and Vulkan queue submissions while an iOS app is in the background. `pinguin_native_kill_all()` ends every guest process so another session can start.
- `pinguin_native_set_presenter()` hands the host fullscreen Vulkan swapchain frames as `MTLTexture` handles (`vkGetMemoryMetalHandleEXT`). `pinguin_native_set_pace()` and `pinguin_native_delay_pace()` adjust how those frames are paced.
- `pinguin_native_set_gamepad()` updates the virtual Xbox 360 controller at `/dev/input/event0`.
- `pinguin_native_set_audio_sink()` hands the host the mixed 48 kHz S16_LE stereo PCM that guest programs play through `/dev/snd/pcmC0D0p` and `/dev/pinguin-audio`.
- The `pinguin_native_x11_*` calls send XTEST keyboard and mouse input, tell whether a program has captured the pointer, read the cursor's shape and resize the screen through RANDR.
- `pinguin_native_set_x86_interp()` runs `x86-64` and `i386` ELFs through an interpreter such as `steam/x86-exec`, and `pinguin_native_add_exec_redirect()` sends matching exec paths (Steam's container wrappers, for one) through `steam/compat-exec`.

## The `pinguin-linux` runner

`pinguin-linux` (`frontend/main_linux.c`) runs guest programs on a Linux host:

```sh
pinguin-linux --root DIR [--env K=V]... [--cwd DIR] \
        [--wait-unix PATH] [--export-unix GUEST=HOST]... [--serve-unix GUEST=HOST]... \
        -- PROGRAM ARGS... [::: PROGRAM ARGS...]...
```

- `--root DIR`: the host directory used as the guest's `/`.
- `--cwd DIR`: the guest's starting directory, `/` by default.
- `--env K=V`: adds or overrides a guest environment variable.
- `:::` starts another guest program alongside the first, in the same Pinguin instance.
- `--wait-unix PATH`: the programs after the first wait until it binds the guest Unix socket `PATH`, so `Xtigervnc` is up before its X11 clients start.
- `--export-unix GUEST=HOST`: relays the host Unix socket at `HOST` to a guest Unix socket at `GUEST`.
- `--serve-unix GUEST=HOST`: serves the guest path `GUEST` (`pinguin_native_serve_unix`) and relays each connection to the host Unix socket at `HOST`.

## Recording an X11 session

`tools/session.py` brings up a graphical program on a Linux machine, without a phone:

```sh
python3 tools/session.py --seconds 300 --every 30 --gl --out /tmp/session \
    -- /opt/pinguin/glxgears
```

It starts `Xtigervnc` and the program inside `pinguin-linux`, saves a PNG of the screen (`screen-NNN.png`) every `--every` seconds over RFB, and writes the whole log to `log.txt`.

## Environment variables

| Variable | Effect |
| --- | --- |
| `PINGUIN_NATIVE_PAGE_SIZE` | Overrides the host page size on Linux. Set it to `16384` to get iOS's 16 KiB pages. |
| `PINGUIN_NATIVE_TRACE` | A non-zero integer logs every syscall to `log_fd`. |
| `PINGUIN_NATIVE_TRACE_ONLY` | Comma-separated syscall numbers: only those are traced. Setting it turns tracing on. |
| `PINGUIN_NATIVE_LOG_EXITS` | `1` logs non-zero exits and signals, `all` logs every process exit. |
| `PINGUIN_NATIVE_STATS` | Prints translation cache, block chaining, reset and memory mapping statistics on exit. |
| `PINGUIN_NATIVE_LAZY_FORK` | `1` makes fork take copy-on-write snapshots instead of freezing the parent. |
| `PINGUIN_NATIVE_FEX_JIT` | `native` lets FEX run the AArch64 code it generates directly, in Pinguin's authorized JIT pool (`0x4d46`). |
| `PINGUIN_NATIVE_FEX_JIT_GIVEBACK` | `0` on iOS keeps the pages of free chunks of the FEX JIT pool instead of giving them back to the system (`MADV_FREE_REUSABLE`, after a trial on one page once the debugger has left). Linux always gives them back. |
| `PINGUIN_NATIVE_JIT_DUAL` | `1` on Linux uses the dual-mapped RW/RX views of the FEX JIT pool that iOS needs. |
| `PINGUIN_NATIVE_EMULATE_LOW4G` | `1` on Linux refuses host mappings below 4 GiB, to exercise iOS's virtual `< 4 GiB` aperture. |
| `PINGUIN_NATIVE_X86_INTERP` | Guest path of the interpreter for `x86-64` and `i386` ELFs (`pinguin_native_set_x86_interp`). |
| `PINGUIN_NATIVE_EXEC_REDIRECT` | Comma-separated `suffix=replacement` exec redirects (`pinguin_native_add_exec_redirect`). |
| `PINGUIN_NATIVE_DEBUG_WAIT` | Logs the deadlock detector's counts of waiting, running and frozen threads. |
| `PINGUIN_NATIVE_X18` | `raw` makes `pinguin-linux` leave the guest's `x18` unvirtualized, to probe the host. |
| `PINGUIN_EMULATE_SEQPACKET` | Emulates `SOCK_SEQPACKET` over datagram sockets on Linux, as Darwin always does. |
| `PINGUIN_TEST_GL` | Directory with the host's `libEGL.so.1` and `libGLESv2.so.2`, for GL forwarding in `pinguin-linux`. |
| `PINGUIN_TEST_HOSTCALLS` | Registers test hostcalls in `pinguin-linux`, for `tests/guest/hostcall.c`. |
