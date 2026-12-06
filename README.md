# Pinguin

[![CI](https://github.com/raph559/pinguin/actions/workflows/ci.yml/badge.svg)](https://github.com/raph559/pinguin/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

**Run ARM64 Linux binaries natively on iPhone and iPad, without a virtual machine.**

The guest and the host are both AArch64, so Pinguin doesn't emulate a CPU. It copies Linux code into JIT memory nearly unchanged and lets Apple Silicon run it directly. Only the instructions Darwin can't execute as they are get rewritten, and a userspace Linux kernel interface, built on Darwin and POSIX, answers the syscalls.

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

> [!NOTE]
> Pinguin needs JIT. iOS only grants executable JIT memory to development-signed apps while a debugger is attached (StikDebug, for example), so Pinguin ships in sideloaded apps, not through the App Store. It started as the native engine of Pinguin, to run Steam's ARM64 Linux client on iPhone.

## How it works

```mermaid
flowchart LR
    elf["Linux ELF<br/>AArch64 / x86-64 / i386"] --> load["Loader and VMAs<br/>4 KiB maps on 16 KiB pages + <4 GiB aperture"]
    load --> jit["A64 block JIT + FEX<br/>copy, rewrite, chain, native FEX pool"]
    jit --> sys["Linux syscalls<br/>209 over Darwin and POSIX, VFS, fsync/esync"]
    jit --> gl["Hostcalls<br/>EGL/GLES + Vulkan 1.4 (WSI, sRGB, XFB)"]
    gl --> host["KosmicKrisp (Metal 4) + ANGLE (iOS)<br/>Mesa / lavapipe (Linux)"]
```

- **Rewrites only what Darwin rejects.** `svc`, `tpidr_el0` accesses, EL1 ID register reads, the reserved `x18` register, PC-relative addressing and branches. Everything else runs as the guest wrote it, with blocks chained together and a lock-free lookup for indirect jumps.
- **A dual-mapped translation cache.** `mach_vm_remap` gives a writable view for the emitter and an executable one for the CPU (288 MiB translation cache + 272 MiB native FEX JIT pool on >= 6 GiB devices). On iOS 26 and later, `brk #0x69` asks the attached debugger to approve executable mappings under the Trusted Execution Monitor.
- **4 KiB guest pages on 16 KiB hosts + virtual `< 4 GiB` aperture.** Guest mappings are tracked at 4 KiB granularity on 16 KiB Apple Silicon hosts. Programs needing addresses below 4 GiB (non-PIE x86-64 games, Mono JIT `MAP_32BIT`, 32-bit `i386` binaries, and Wine/Proton PE images) run inside a lazily reserved 4 GiB-aligned backing aperture translated across syscalls, signals, FEX JIT, and host thunks.
- **Processes inside one app.** iOS has no `fork()` for apps, so guest processes share the host process. POSIX `setpriority`/`renice` maps to Apple Silicon QoS classes so background processes (`steamwebhelper`, `steam`) move to efficiency cores while games run on performance cores.
- **x86-64 and i386 programs through FEX, at native speed.** FEX (`github.com/raph559/FEX`, branch `pinguin`) translates x86-64/i386 to AArch64 directly into Pinguin's authorized JIT pool (`0x4d46`). Both 64-bit and 32-bit OpenGL/Vulkan/vDSO thunks forward graphics straight to Pinguin's ARM64 libraries without re-translating the driver.
- **Vulkan 1.4 & OpenGL 3.3+ Core on Metal 4.** KosmicKrisp (Mesa's Vulkan-on-Metal driver, patched with `VK_EXT_transform_feedback`, persistent `MTLLibrary`/archive shader caching, and sRGB swapchains) powers native Vulkan games, DXVK/vkd3d-proton, and Mesa Zink (OpenGL 3.3 Core on Apple9 / 4.6 Core on Apple11+). Fullscreen swapchains present directly on the GPU at up to 120 Hz with optional FSR 1.0 / MetalFX upscaling and frame generation.
- **Full Steam, Linux, and Proton/Wine userspace.** 209 Linux AArch64 syscalls including `futex_waitv` + cross-process shared futex keys (Proton `fsync`), `SCM_RIGHTS` `eventfd` passing (`esync`), `process_vm_readv`/`writev`, `epoll`, `AF_UNIX`, SysV IPC, timers, synthesized `/proc` & `/dev`, 16-stream software-mixed ALSA audio, a virtual Xbox 360 evdev controller, and transparent `binfmt_misc` + `compat-exec` launch unwrapping for `Steam -> Play` (Linux native, Steam Linux Runtime 1/2/3/4, and Proton).

The core (`core/`, `host/`, `include/`) is ~18,000 lines of C11 and AArch64 assembly, with no dependencies beyond `libpthread` and `libdl`. [docs/architecture.md](docs/architecture.md) goes through each part in detail.

## Status (v1.0.0)

| Workload | Where | Result |
| --- | --- | --- |
| Valve ARM64 Steam client (`Steam -> Play`, downloads, library, background E-core QoS) | iPhone 16 Pro, iOS 27.2.1 | Working |
| Stock unmodified Unity x86-64 game (`People Playground`, non-PIE `0x200000`, Mono JIT `< 2 GiB`, 26+ threads, Vulkan sRGB on KosmicKrisp) | iPhone 16 Pro, iOS 27.2.1 | Locked 60 fps (120 fps shown with x2 frame gen + FSR 1.0, ~25% GPU) |
| Godot 4 x86-64 game (`Upload Labs`, Vulkan on KosmicKrisp) | iPhone 16 Pro, iOS 27.2.1 | Working |
| Minecraft: Java Edition 1.7.10 (x86 Java 8 + OptiFine/Sildur's, Zink on KosmicKrisp, DualShock 4, audio) | iPhone 16 Pro, iOS 27.2.1 | Locked 60/120 fps shown, nominal heat |
| OpenGL Core 3.2+ via Zink (`VK_EXT_transform_feedback` on KosmicKrisp) | iPhone 16 Pro (Apple9: GL 3.3 Core; Apple11+: GL 4.6 Core) | Implemented and packaged |
| 32-bit `i386` & 64-bit `x86-64` FEX + Proton primitives (`futex_waitv` fsync, `SCM_RIGHTS` eventfd esync, `process_vm_readv/writev`, `< 4 GiB` hints, `SteamLinuxRuntime_sniper` unwrap) | Linux test host (`16 KiB` + `LOW4G` + native FEX) | Verified |
| Multi-stream ALSA audio (16 concurrent mixed streams) & virtual Xbox 360 controller (`/dev/input/event0`) | Linux test host & iPhone 16 Pro | Working |
| Full C unit tests (`make check`, 4 KiB & 16 KiB) and Python integration suites | Linux test host (`qemu-aarch64-static`) | 42/42 C unit tests + 138/138 Python tests pass |

## Build and test

Everything builds on an ordinary Linux machine (x86_64 or ARM64, WSL2 included). The code is cross-compiled for `aarch64-linux-gnu` and runs under `qemu-aarch64-static`, the same way CI does it.

You need `clang`, `make` and a Debian or Ubuntu package archive. `tools/host-toolchain.sh` downloads the AArch64 sysroot, `lld` and `qemu-user-static` into `~/.cache/pinguin-native` without root. That is all the unit tests need; the script then stops with an error about a missing runtime image, which only the integration tests use (see below).

```sh
bash tools/host-toolchain.sh

make build/linux/mdlinux build/linux/unit guests
make check                              # 42 unit tests on 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # the same tests on simulated iOS 16 KiB pages
```

The 138 Python tests (`tests/test_*.py`) also need an AArch64 Ubuntu root filesystem in `$MD_ROOT`. The script builds one from Pinguin's runtime image, which isn't published yet; until then, point `MD_ROOT` at your own extracted root:

```sh
. ~/.cache/pinguin-native/env.sh
make all
cd tests && python3 -m unittest discover -p 'test_*.py'
```

[docs/embedding.md](docs/embedding.md) covers the `mdlinux` runner, X11 session capture and the debugging variables (`MD_NATIVE_TRACE`, `MD_NATIVE_STATS`, `MD_NATIVE_LOG_EXITS`, …).

## Embedding

An app embeds Pinguin through one header, [`include/mdnative.h`](include/mdnative.h):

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

From another thread, `md_native_connect_unix()` opens a guest `AF_UNIX` socket (an X server's, for example) and `md_native_dump()` logs every guest thread and the syscall it's in. `md_native_set_hostcalls()` exposes host C functions to guest libraries; the GL bridge is built on it.

## Repository layout

| Path | Contents |
| --- | --- |
| [`core/`](core) | A64 decoder, block JIT, dispatcher, ELF loader, VFS, processes, threads, signals, futexes, hostcall ABI, syscalls (`sys_*.c`) |
| [`host/`](host) | Darwin backend (JIT mapping, TXM, `TPIDRRO_EL0`, Mach exceptions) and the Linux test backend |
| [`include/`](include) | `mdnative.h`, the embedding API |
| [`gl/`](gl) | Generator for the guest `libEGL` / `libGLESv2` stubs and the host dispatch table |
| [`vk/`](vk) | Generator for the guest `libvulkan` and the host dispatch table |
| [`frontend/`](frontend) | `mdlinux`, the standalone Linux runner |
| [`steam/`](steam) | Steam `Play` wrappers (`compat-exec`, `x86-exec`, `renice.c`, `taskset`) |
| [`ios/`](ios) | iOS app shell (`PinguinEngine.m`, Metal presenter, HUD) and unsigned IPA packager ([`ios/README.md`](ios/README.md)) |
| [`tools/`](tools) | Cross-toolchain setup, KosmicKrisp patches, FEX 64/32-bit build, Mesa GLX build, x86 rootfs |
| [`tests/`](tests) | C unit tests, freestanding guest programs, Python integration tests |
| [`selftest/`](selftest) | On-device self-tests, x86/Vulkan/OpenGL probes, ALSA config |
| [`docs/`](docs) | [Architecture](docs/architecture.md), [syscall reference](docs/syscalls.md), [embedding guide](docs/embedding.md), [roadmap](docs/roadmap.md) |
| [`site/`](site) | GitHub Pages documentation site |

## Security

Guest code runs inside the host app with JIT enabled. Pinguin is a compatibility layer, not a sandbox: a guest program can do anything the app can. Read [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting a vulnerability.

## Contributing

Syscall implementations, iPhone test logs, bug reports and doc fixes are all welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains the setup, the conventions and which tests to run.

## License

[Apache License 2.0](LICENSE). See [NOTICE](NOTICE).
