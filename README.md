# Pinguin

[![CI](https://github.com/raph559/pinguin/actions/workflows/ci.yml/badge.svg)](https://github.com/raph559/pinguin/actions/workflows/ci.yml)
[![Version 1.0.0](https://img.shields.io/badge/version-1.0.0-informational.svg)](CHANGELOG.md)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

Pinguin runs Linux programs on iPhone and iPad, inside an ordinary app, with no virtual machine and no jailbreak. ARM64 Linux code runs on the phone's CPU almost exactly as it was compiled. x86 programs run through FEX, and their Vulkan and OpenGL calls reach the GPU through Mesa and Metal.

On an iPhone 16 Pro it runs Valve's ARM64 Linux Steam client, signed in, and starts games from its Play button. People Playground, an unmodified x86-64 Unity game, runs there at 60 frames a second. Minecraft: Java Edition 1.7.10 runs on Mojang's x86 Java 8, with OptiFine and shaders.

> [!NOTE]
> Pinguin needs JIT. iOS lets an app create executable code only while a debugger is attached to it, so an app built on Pinguin is sideloaded (into LiveContainer, started with StikDebug) and can't be distributed through the App Store.

## What runs

Measured on an iPhone 16 Pro (A18 Pro, 8 GB) running iOS 27.2.1:

| Program | How it runs | Result |
| --- | --- | --- |
| Valve's ARM64 Linux Steam client | Natively | Signs in, downloads and installs games, starts them from Play |
| People Playground (Unity 2020.3, x86-64) | Started from Steam, under FEX, Vulkan on KosmicKrisp | 60 frames a second; 120 shown with frame generation and FSR 1.0 |
| Minecraft: Java Edition 1.7.10 with OptiFine | Mojang's x86 Java 8 under FEX, OpenGL through zink | 60 frames a second; with Sildur's Vibrant shaders, 30 drawn and 60 shown with frame generation |
| Upload Labs (Godot 4.7, x86-64) | Pinguin's Godot session, under FEX, Vulkan on KosmicKrisp | Playable; not yet confirmed when started from Steam |
| `bash`, coreutils, Python, pipelines, `fork`, signals, files | Natively | The on-device self-test passes 14 of 14 checks |

Games get sound through ALSA, and a controller paired with the iPhone (tested with a DualShock 4) shows up as an Xbox 360 pad. Minecraft also runs on an iPad.

Known limits on the phone:

- Windows games through Proton. The kernel features Wine relies on (`futex_waitv`, `eventfd` passing for `esync`, `process_vm_readv`) are in place and pass on the Linux test host, but no Proton game has run on an iPhone.
- Games that need OpenGL 3.2 or later. zink reports OpenGL 3.3 Core since 1.0.0, but no game that needs it has been tried on the device.
- Steam's own interface is drawn by Chromium on the CPU, so browsing the store is slow and warms the phone.
- The first time a game uses a shader, Metal compiles it, and the game can pause for a few hundred milliseconds.

## How it works

The guest and the host are both AArch64, so Pinguin doesn't emulate a CPU. It copies Linux code into JIT memory nearly unchanged and lets the CPU run it. Only the instructions Darwin won't run as they are get rewritten, and a Linux kernel interface written in userspace, on Darwin and POSIX, answers the syscalls.

```diff
  ldr  x0, [x1]                  // copied as is
- mrs  x2, tpidr_el0             // Darwin owns TPIDR_EL0
+ mrs  x16, tpidrro_el0          // find this thread's md_ctx
+ and  x16, x16, #~7
+ ldr  x16, [x16, #ctx_slot]
+ ldr  x2,  [x16, #OFF_TPIDR]    // the guest's own TLS pointer
  mov  x8, #64                   // copied as is
- svc  #0                        // a Linux syscall would reach XNU
+ stp  x16, x17, [sp, #-16]!
+ adr  x16, rec_svc
+ ldr  x17, [x16]
+ br   x17                       // leave the block for md_syscall()
```

<sup>A simplified guest block (`-`) and what the translator emits for it (`+`).</sup>

```mermaid
flowchart LR
    elf["Linux ELF<br/>AArch64, x86-64 or i386"] --> load["Loader and VMAs<br/>4 KiB maps on 16 KiB pages"]
    load --> jit["A64 block JIT + FEX<br/>copy, rewrite, chain"]
    jit --> sys["Linux syscalls<br/>209 over Darwin and POSIX, VFS"]
    jit --> gl["Hostcalls<br/>Vulkan 1.4, EGL and GLES"]
    gl --> host["KosmicKrisp + ANGLE (iOS)<br/>Mesa / lavapipe (Linux)"]
```

### The translator

Pinguin rewrites `svc`, accesses to `tpidr_el0`, reads of EL1 ID registers, uses of `x18` (which Darwin reserves), and PC-relative addressing and branches. Everything else runs as the guest wrote it. Translated blocks are chained to each other, and indirect jumps go through a lock-free lookup.

The translation cache is mapped twice with `mach_vm_remap`: a writable view for the emitter and an executable one for the CPU. On iOS 26 and later, the engine asks the attached debugger to approve each executable mapping under Apple's Trusted Execution Monitor, with `brk #0x69`.

### Memory

Linux programs assume 4 KiB pages, and iOS uses 16 KiB. Pinguin tracks guest mappings at 4 KiB. Setting `MD_NATIVE_PAGE_SIZE=16384` reproduces iOS's page size on a Linux machine, so the unit tests run both ways.

iOS keeps the first 4 GiB of the address space unmapped, but non-PIE x86-64 games, Mono's JIT, 32-bit programs and Wine all want addresses there. When a program asks for one, Pinguin reserves a 4 GiB-aligned region elsewhere and translates pointers in syscalls, signals and FEX.

### Processes

iOS gives apps no `fork()`, so every guest process lives inside the app's own process. A parent that forks waits until its child calls `execve` or exits. A hardware fault in guest code becomes a Linux signal for that guest, not a crash of the app. `setpriority` maps to Apple's QoS classes, which is how Steam's web helper moves to the efficiency cores while a game runs.

### x86 programs

x86-64 and 32-bit x86 programs run under FEX, which translates them to AArch64. Pinguin runs the code FEX generates as it is, in memory the debugger approved, and translates only FEX itself. Calls, returns, faults, signals and `fork` pass between the two directly. FEX's thunks forward OpenGL and Vulkan calls from 64-bit and 32-bit programs to Pinguin's ARM64 libraries.

Steam starts games through container tools (`fex-compat-tool`, Steam Linux Runtime, `pressure-vessel`) that need Linux namespaces. Pinguin redirects them to [`steam/compat-exec`](steam/compat-exec) and hands x86 binaries to FEX through a `binfmt_misc`-style rule, without changing Steam's files.

### Graphics

Vulkan goes to Metal through KosmicKrisp, Mesa's Vulkan driver for Apple GPUs, built with Pinguin's patches in [`tools/kosmickrisp`](tools/kosmickrisp). Desktop OpenGL runs on top of it through Mesa's zink, up to OpenGL 3.3 Core on the iPhone 16 Pro's GPU (Apple9) and 4.6 Core on Apple11 and later. OpenGL ES goes through ANGLE.

A Vulkan window that fills the X screen reaches the display as a Metal texture that the GPU copies, at up to 120 Hz. On iOS, [`ios/Engine`](ios/Engine) can upscale it with FSR 1.0 or MetalFX and add generated frames between the game's own (x2 to x4).

### The Linux side

209 Linux syscalls, covering threads, futexes, signals, `epoll`, `AF_UNIX` sockets with descriptor passing, SysV IPC, timers, and synthesized `/proc` and `/dev`. A software-mixed ALSA sound card plays up to 16 streams through the phone's audio, and the controller appears at `/dev/input/event0`. [docs/syscalls.md](docs/syscalls.md) lists every syscall.

The core (`core/`, `host/`, `include/`) is about 18,000 lines of C11 and AArch64 assembly, and depends only on `libpthread` and `libdl`. [docs/architecture.md](docs/architecture.md) goes through each part in detail.

## Running it on a device

Pinguin has no app of its own and makes no IPA: an iOS app embeds it (see [Embedding](#embedding)). Pinguin is the app being built on it. An app built on Pinguin runs on a device this way:

1. Sideload LiveContainer, with SideStore for example.
2. Install the app's IPA into LiveContainer.
3. Start it with **Launch with JIT**, using StikDebug. StikDebug also answers the engine's requests to approve executable pages.

Steam is downloaded from Valve on the device; Pinguin doesn't ship it. The engine logs to `Application Support/Pinguin/` in the app's data container: `NativeSelfTest.log` for the self-test and `NativeSession.log` for sessions. [ios/README.md](ios/README.md) describes the sessions the engine offers.

## Building

### The engine, on Linux

Everything builds on an ordinary Linux machine (x86-64 or ARM64, WSL2 included). The code is cross-compiled for `aarch64-linux-gnu` and runs under `qemu-aarch64-static`, the same way CI does it.

You need `clang`, `make` and a Debian or Ubuntu package archive. `tools/host-toolchain.sh` downloads the AArch64 sysroot, `lld` and `qemu-user-static` into `~/.cache/pinguin-native` without root. That is all the unit tests need. The script then stops with an error about a missing runtime image, which only the integration tests use (see below).

```sh
bash tools/host-toolchain.sh

make build/linux/mdlinux build/linux/unit guests
make check                              # 42 unit tests on 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # the same tests on simulated iOS 16 KiB pages
```

The 138 Python integration tests also need an AArch64 Ubuntu root filesystem in `$MD_ROOT`. The script builds one from Pinguin's runtime image, which isn't published yet. Until it is, point `MD_ROOT` at your own extracted root:

```sh
. ~/.cache/pinguin-native/env.sh
make all
cd tests && python3 -m unittest discover -p 'test_*.py'
```

[docs/embedding.md](docs/embedding.md) covers the `mdlinux` runner, X11 session capture and the debugging variables (`MD_NATIVE_TRACE`, `MD_NATIVE_STATS`, `MD_NATIVE_LOG_EXITS`, and more).

### The iOS parts

An app's packager takes the rest of Pinguin from [`ios/tools/package.py`](ios/tools/package.py): the Linux root, FEX, the Mesa overlay, ANGLE and KosmicKrisp. They build on Linux or WSL. Besides the toolchain above, you need an iPhoneOS SDK installed as a Swift SDK (or `IPHONEOS_SDK` set to its directory), swiftly's `clang` on `PATH`, and Docker, which the scripts below build in. Each script puts its output in `~/.cache/pinguin-native`, where `package.py` looks for it:

```sh
bash tools/fex/build-fex.sh                     # FEX, FEXServer and their OpenGL and Vulkan thunks
bash tools/x86root/build-x86root.sh             # x86 libraries for Java and Minecraft
bash tools/mesa/build-mesa.sh --release       # Mesa with zink, for OpenGL
bash tools/kosmickrisp/build-kosmickrisp.sh     # KosmicKrisp, as a framework for iOS
python3 tools/bench-world/bench_world.py ~/.cache/pinguin-native/pinguin-port-v1.tar   # the benchmark map

export PATH="$HOME/.local/share/swiftly/bin:$PATH"
python3 ios/tools/package.py --check            # compiles ios/Engine and the engine for iOS
```

## Embedding

Pinguin is a library first. An app embeds it through one header, [`include/mdnative.h`](include/mdnative.h):

```c
#include "mdnative.h"

const char *argv[] = {"/usr/bin/bash", "-c", "echo hello from linux", NULL};
const char *envp[] = {"PATH=/usr/bin:/bin", "HOME=/home/deck", NULL};

md_native_config cfg = {
    .root      = "/path/to/guest/rootfs",
    .argv      = argv,
    .envp      = envp,
    .cwd       = "/",
    .stdio     = {0, 1, 2},
    .log_fd    = 2,
    .jit_bytes = 0, // 0 selects the default 256 MiB translation cache
};

int wait_status = md_native_run(&cfg);
```

From another thread, `md_native_connect_unix()` opens a guest `AF_UNIX` socket (an X server's, for example) and `md_native_dump()` logs every guest thread and the syscall it's in. `md_native_set_hostcalls()` exposes host C functions to guest libraries; the GL and Vulkan bridges are built on it.

On iOS, an app also compiles [`ios/Engine/`](ios/Engine). It unpacks the guest root, installs Steam's Linux client and starts the sessions (`PinguinEngine.h`, `SteamInstaller.h`, `RuntimeRoot.h`), and it shows the X server's screen with Metal: scaling with MetalFX or FSR 1.0, frame generation and frame pacing (`Screen.h`, `FrameGen.h`, `KeepUp.h`). It also carries sound (`AudioOut.h`) and the controller (`Gamepad.h`). `ScreenInstall()` makes a `Screen` the engine's presenter. The app's packager compiles these files with the engine and calls [`ios/tools/package.py`](ios/tools/package.py) for the guest root and the graphics frameworks.

## Repository layout

| Path | Contents |
| --- | --- |
| [`core/`](core) | A64 decoder, block JIT, dispatcher, ELF loader, VFS, processes, threads, signals, futexes, hostcall ABI, syscalls (`sys_*.c`) |
| [`host/`](host) | Darwin backend (JIT mapping, TXM, `TPIDRRO_EL0`, Mach exceptions) and the Linux test backend |
| [`include/`](include) | `mdnative.h`, the embedding API |
| [`gl/`](gl) | Generator for the guest `libEGL` / `libGLESv2` stubs and the host dispatch table |
| [`vk/`](vk) | Guest `libvulkan`, its window system integration and frame pacing, and the host dispatch table |
| [`frontend/`](frontend) | `mdlinux`, the standalone Linux runner |
| [`steam/`](steam) | Launch shims for Steam (`compat-exec`, `x86-exec`, `renice.c`, `taskset`) |
| [`ios/`](ios) | `Engine/`, what an iOS app embedding Pinguin compiles, and `tools/`, the rest of the app bundle that Pinguin provides ([`ios/README.md`](ios/README.md)) |
| [`tools/`](tools) | Toolchain setup, FEX build, KosmicKrisp patches, Mesa build, x86 root |
| [`tests/`](tests) | C unit tests, freestanding guest programs, Python integration tests |
| [`selftest/`](selftest) | On-device self-tests, x86, Vulkan and OpenGL probes, ALSA config |
| [`docs/`](docs) | [Architecture](docs/architecture.md), [syscall reference](docs/syscalls.md), [embedding guide](docs/embedding.md), [roadmap](docs/roadmap.md) |
| [`site/`](site) | Documentation site |

## Where it's going

Pinguin started as the engine of Pinguin, an app meant to bring a Steam Deck style library to the iPhone, and became its own project so any app can embed it. The aim for the engine is everything a Steam Deck game needs: Linux games now, Windows games through Proton next, and then Pinguin on top of it as the app people use. [docs/roadmap.md](docs/roadmap.md) has the details, and [CHANGELOG.md](CHANGELOG.md) records every build with its measurements on the phone.

## Security

Guest code runs inside the host app with JIT enabled. Pinguin is a compatibility layer, not a sandbox: a guest program can do anything the app can. Read [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting a vulnerability.

## Contributing

Syscall implementations, logs from your device, bug reports and doc fixes are all welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains the setup, the conventions and which tests to run.

## Acknowledgements

Pinguin is built on these projects:

- [FEX-Emu](https://github.com/FEX-Emu/FEX) runs the x86 programs. Pinguin builds it from a fork with its own fixes ([raph559/FEX](https://github.com/raph559/FEX), branch `pinguin`).
- [Mesa](https://mesa3d.org) provides KosmicKrisp, the Vulkan driver for Apple GPUs, and zink, OpenGL on Vulkan.
- [ANGLE](https://chromium.googlesource.com/angle/angle) provides OpenGL ES, taken from [UTM](https://github.com/utmapp/UTM)'s release.
- [python-build-standalone](https://github.com/astral-sh/python-build-standalone) provides the guest's Python.
- [LiveContainer](https://github.com/LiveContainer/LiveContainer) and [StikDebug](https://github.com/StephenDev0/StikDebug) make running it on iOS possible.

## License

[Apache License 2.0](LICENSE). See [NOTICE](NOTICE). Third-party components keep their own licenses, which the app bundles.
