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
    elf["Linux ELF<br/>AArch64, x86-64 or i386"] --> load["Loader and VMAs<br/>4 KiB maps on 16 KiB pages"]
    load --> jit["A64 block JIT + FEX<br/>copy, rewrite, chain"]
    jit --> sys["Linux syscalls<br/>209 over Darwin and POSIX, VFS"]
    jit --> gl["Hostcalls<br/>Vulkan 1.4, EGL and GLES"]
    gl --> host["KosmicKrisp + ANGLE (iOS)<br/>Mesa / lavapipe (Linux)"]
```

- **Rewrites only what Darwin rejects.** `svc`, `tpidr_el0` accesses, EL1 ID register reads, the reserved `x18` register, PC-relative addressing and branches. Everything else runs as the guest wrote it, with blocks chained together and a lock-free lookup for indirect jumps.
- **A dual-mapped translation cache.** `mach_vm_remap` gives a writable view for the emitter and an executable one for the CPU. On iOS 26 and later, `brk #0x69` asks the attached debugger to approve the executable mapping under the Trusted Execution Monitor.
- **4 KiB guest pages on 16 KiB hosts, and memory below 4 GiB.** Linux binaries assume 4 KiB alignment, so guest mappings are tracked at 4 KiB. Setting `MD_NATIVE_PAGE_SIZE=16384` simulates iOS pages on a Linux machine, so the unit tests run both ways. When a program asks for addresses inside iOS's reserved low 4 GiB (non-PIE x86-64 games, Mono JIT, 32-bit `i386`, or Wine), Pinguin reserves a 4 GiB-aligned backing region elsewhere and translates pointers in syscalls, signals, and FEX.
- **Processes inside one app.** iOS has no `fork()` for apps, so guest processes share the host process. A forking parent waits until its child calls `execve` or exits, and a hardware fault in guest code becomes a Linux signal for that guest instead of crashing the app. `setpriority` maps to Apple Silicon QoS classes, so Steam's web helper can run on efficiency cores while a game is running.
- **x86-64 and i386 programs through FEX, at native speed for FEX's output.** FEX translates x86 to AArch64; Pinguin runs what FEX generates as it is, in memory the debugger authorised, and translates only FEX's own C++. Calls, returns, faults, signals and `fork` cross between the two directly, and both 64-bit and 32-bit thunks forward OpenGL and Vulkan to Pinguin's ARM64 libraries.
- **Frames straight from the GPU.** Vulkan goes through KosmicKrisp (Mesa's Vulkan-on-Metal driver) and desktop OpenGL runs on top of it through Mesa's zink, up to OpenGL 3.3 Core on Apple9 (4.6 Core on Apple11+) with `VK_EXT_transform_feedback`. A Vulkan window that fills the X screen goes to the display as a Metal texture the GPU copies, at up to 120 Hz, with optional FSR 1.0 or MetalFX scaling and frame generation.
- **A real Linux userspace on top.** 209 Linux syscalls including threads, futexes (`futex_waitv` and shared-file keys for Wine `fsync`), signals, `epoll`, `AF_UNIX` sockets (with `SCM_RIGHTS` `eventfd` passing for `esync`), SysV IPC, timers, synthesized `/proc` and `/dev`, a 16-stream software-mixed ALSA sound card, and a virtual Xbox 360 controller.

The core (`core/`, `host/`, `include/`) is about 18,000 lines of C11 and AArch64 assembly, with no dependencies beyond `libpthread` and `libdl`. [docs/architecture.md](docs/architecture.md) goes through each part in detail.

## Status

| Workload | Where | Result |
| --- | --- | --- |
| M1 self-test: `bash`, coreutils, Python, pipelines, `fork`, signals, files | iPhone 16 Pro, iOS 27.2.1 | 14 of 14 checks pass |
| Valve ARM64 Steam client: sign-in, downloads, library, Play launch | iPhone 16 Pro, iOS 27.2.1 | Working; unwraps Steam Linux Runtime and FEX without modifying Steam's files |
| People Playground (unmodified non-PIE Unity x86-64, Mono JIT below 2 GiB, Vulkan sRGB on KosmicKrisp) | iPhone 16 Pro, iOS 27.2.1 | 60 frames a second (120 shown with frame generation and FSR 1.0) |
| Upload Labs (Godot 4 x86-64, Vulkan on KosmicKrisp) | iPhone 16 Pro, iOS 27.2.1 | Working |
| Minecraft: Java Edition 1.7.10 (Mojang x86 Java 8, zink on KosmicKrisp, sound, DualShock 4) | iPhone 16 Pro, iOS 27.2.1 | Playable at 60/120 frames a second, including OptiFine and shaders |
| OpenGL 3.3+ Core through zink (`VK_EXT_transform_feedback` on KosmicKrisp) | iPhone 16 Pro (Apple9) | Built and packaged in 1.0.0; not yet tested with a 3.2+ game on device |
| 32-bit `i386` FEX and Proton/Wine primitives (`futex_waitv`, `SCM_RIGHTS` `eventfd`, `process_vm_readv/writev`, sniper unwrap) | Linux test host (`16 KiB`, `LOW4G`, native FEX) | Passing on the test host; full Proton game run on iPhone not yet tested |
| Multi-stream ALSA sound (16 streams) and virtual Xbox 360 controller | Linux test host and iPhone 16 Pro | Working |
| C unit tests (`make check`, 4 KiB and 16 KiB) and Python tests (`tests/test_*.py`) | Linux test host (`qemu-aarch64-static`) | 42 of 42 unit tests and 138 of 138 Python tests pass |

## Build and test

Everything builds on an ordinary Linux machine (x86_64 or ARM64, WSL2 included). The code is cross-compiled for `aarch64-linux-gnu` and runs under `qemu-aarch64-static`, the same way CI does it.

You need `clang`, `make` and a Debian or Ubuntu package archive. `tools/host-toolchain.sh` downloads the AArch64 sysroot, `lld` and `qemu-user-static` into `~/.cache/pinguin-native` without root. That is all the unit tests need; the script then stops with an error about a missing runtime image, which only the integration tests use (see below).

```sh
bash tools/host-toolchain.sh

make build/linux/mdlinux build/linux/unit guests
make check                              # 42 unit tests on 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # the same tests on simulated iOS 16 KiB pages
```

The 138 Python tests also need an AArch64 Ubuntu root filesystem in `$MD_ROOT`. The script builds one from Pinguin's runtime image, which isn't published yet; until then, point `MD_ROOT` at your own extracted root:

```sh
. ~/.cache/pinguin-native/env.sh
make all
cd tests && python3 -m unittest discover -p 'test_*.py'
```

[docs/embedding.md](docs/embedding.md) covers the `mdlinux` runner, X11 session capture and the debugging variables (`MD_NATIVE_TRACE`, `MD_NATIVE_STATS`, `MD_NATIVE_LOG_EXITS`, ...).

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

From another thread, `md_native_connect_unix()` opens a guest `AF_UNIX` socket (an X server's, for example) and `md_native_dump()` logs every guest thread and the syscall it's in. `md_native_set_hostcalls()` exposes host C functions to guest libraries; the GL and Vulkan bridges are built on it.

## Repository layout

| Path | Contents |
| --- | --- |
| [`core/`](core) | A64 decoder, block JIT, dispatcher, ELF loader, VFS, processes, threads, signals, futexes, hostcall ABI, syscalls (`sys_*.c`) |
| [`host/`](host) | Darwin backend (JIT mapping, TXM, `TPIDRRO_EL0`, Mach exceptions) and the Linux test backend |
| [`include/`](include) | `mdnative.h`, the embedding API |
| [`gl/`](gl) | Generator for the guest `libEGL` / `libGLESv2` stubs and the host dispatch table |
| [`vk/`](vk) | Generator for the guest `libvulkan` and the host dispatch table |
| [`frontend/`](frontend) | `mdlinux`, the standalone Linux runner |
| [`steam/`](steam) | Launch shims for Steam (`compat-exec`, `x86-exec`, `renice.c`, `taskset`) |
| [`ios/`](ios) | iOS app and IPA packager ([`ios/README.md`](ios/README.md)) |
| [`tools/`](tools) | Toolchain setup, KosmicKrisp patches, FEX build, Mesa GLX build, x86 rootfs |
| [`tests/`](tests) | C unit tests, freestanding guest programs, Python integration tests |
| [`selftest/`](selftest) | On-device self-tests, x86/Vulkan/OpenGL probes, ALSA config |
| [`docs/`](docs) | [Architecture](docs/architecture.md), [syscall reference](docs/syscalls.md), [embedding guide](docs/embedding.md), [roadmap](docs/roadmap.md) |
| [`site/`](site) | Documentation site |

## Security

Guest code runs inside the host app with JIT enabled. Pinguin is a compatibility layer, not a sandbox: a guest program can do anything the app can. Read [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting a vulnerability.

## Contributing

Syscall implementations, iPhone test logs, bug reports and doc fixes are all welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains the setup, the conventions and which tests to run.

## License

[Apache License 2.0](LICENSE). See [NOTICE](NOTICE).
