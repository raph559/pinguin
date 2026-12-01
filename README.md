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
    elf["Linux ELF<br/>AArch64 PIE, static or dynamic"] --> load["Loader and VMAs<br/>4 KiB maps on 16 KiB pages"]
    load --> jit["A64 block JIT<br/>copy, rewrite, chain"]
    jit --> sys["Linux syscalls<br/>180 over Darwin and POSIX, VFS"]
    jit --> gl["Hostcalls<br/>945 EGL and GLES calls"]
    gl --> host["ANGLE on Metal (iOS)<br/>Mesa (Linux)"]
```

- **Rewrites only what Darwin rejects.** `svc`, `tpidr_el0` accesses, EL1 ID register reads, the reserved `x18` register, PC-relative addressing and branches. Everything else runs as the guest wrote it, with blocks chained together and a lock-free lookup for indirect jumps.
- **A dual-mapped translation cache.** `mach_vm_remap` gives a writable view for the emitter and an executable one for the CPU. On iOS 26 and later, `brk #0x69` asks the attached debugger to approve the executable mapping under the Trusted Execution Monitor.
- **4 KiB guest pages on 16 KiB hosts.** Linux binaries assume 4 KiB alignment, so guest mappings are tracked at 4 KiB. Setting `MD_NATIVE_PAGE_SIZE=16384` simulates iOS pages on a Linux machine, so the unit tests run both ways.
- **Processes inside one app.** iOS has no `fork()` for apps, so guest processes share the host process. A forking parent waits until its child calls `execve` or exits, and a hardware fault in guest code becomes a Linux signal for that guest instead of crashing the app.
- **x86-64 programs through FEX, at native speed for FEX's output.** FEX translates x86-64 to AArch64; Pinguin runs what FEX generates as it is, in memory the debugger authorised, and translates only FEX's own C++. Calls, returns, faults, signals and `fork` cross between the two exactly.
- **Frames straight from the GPU.** A Vulkan window that fills the X screen goes to the display as a Metal texture the GPU copies, at the screen's refresh rate (120 Hz with ProMotion) and full resolution.
- **A real Linux userspace on top.** Threads, futexes, signals, `epoll`, `AF_UNIX` sockets, SysV IPC, timers, a virtual filesystem with synthesized `/proc` and `/dev`, and an EGL/GLES bridge to the host's GPU driver.

The core (`core/`, `host/`, `include/`) is about 8,300 lines of C11 and AArch64 assembly, with no dependencies beyond `libpthread` and `libdl`. [docs/architecture.md](docs/architecture.md) goes through each part in detail.

## Status

| Workload | Where | Result |
| --- | --- | --- |
| M1 self-test: `bash`, coreutils, Python, pipelines, `fork`, signals, files | iPhone 16 Pro, iOS 27.2.1 | 14 of 14 checks pass |
| Python 3.14 (position-independent build, as the iOS app ships it) | iPhone 16 Pro, iOS 27.2.1 | Working |
| X11: `Xtigervnc` and `xdemineur`, played by touch over RFB | iPhone 16 Pro, iOS 27.2.1 | Working |
| OpenGL ES and EGL: `es2gears_x11` on ANGLE (Metal, Apple A18 Pro GPU) | iPhone 16 Pro, iOS 27.2.1 | Working, about 60 screen updates per second |
| Vulkan without a window: list the GPU and fill a buffer on it, on MoltenVK | iPhone 16 Pro, iOS 27.2.1 | Working |
| Vulkan in an X window: `vkcube` on MoltenVK | iPhone 16 Pro, iOS 27.2.1 | Working, about 53 frames a second |
| x86-64 Vulkan: Steam runtime's `vkcube` under FEX, through FEX's Vulkan thunk | iPhone 16 Pro, iOS 27.2.1 | Working, about 53 frames a second |
| A Steam game (Upload Labs, Godot) on a position-independent build of its engine, x86-64 under FEX with Vulkan | iPhone 16 Pro, iOS 27.2.1 | Starts and runs; one later session froze (FEX crashed, cause unknown) |
| Minecraft: Java Edition 1.7.10: Mojang's x86 Java 8 under FEX, OpenGL through zink on MoltenVK, sound, controller | iPhone 16 Pro, iOS 27.2.1 | Playable: 60 frames a second presented with FEX's code run as it is (build 157, before 120 Hz), rare freezes while FEX compiles |
| X11: `Xtigervnc`, `xdemineur`, `matchbox-window-manager` in one `mdlinux` | Linux test host | Working |
| OpenGL ES 2.0 to 3.2 and EGL, 945 forwarded calls | Linux test host (Mesa) | Working |
| OpenGL through Mesa's zink on the forwarded Vulkan: `glxgears` | Linux test host (lavapipe) | Working here; on the iPhone ARM64 and x86 `glxgears` draw at about 60 frames a second (OpenGL 3.1 at most), with a working depth test |
| Sound (ALSA) and a virtual Xbox 360 controller, as devices the engine serves | Linux test host | Working here; on the iPhone sound works, the controller is not yet tried |
| Steam ARM64 client: self-update and `steamwebhelper` start | Linux test host | Partial |

Ubuntu's own `python3` is a fixed-address (`ET_EXEC`) program that iOS cannot load: its addresses fall inside the 4 GiB the host keeps unmapped. [ios/](ios/README.md) ships a position-independent CPython instead. Valve's ARM64 Steam client runs on the iPhone signed in, with problems listed in [the roadmap](docs/roadmap.md).

## Build and test

Everything builds on an ordinary Linux machine (x86_64 or ARM64, WSL2 included). The code is cross-compiled for `aarch64-linux-gnu` and runs under `qemu-aarch64-static`, the same way CI does it.

You need `clang`, `make` and a Debian or Ubuntu package archive. `tools/host-toolchain.sh` downloads the AArch64 sysroot, `lld` and `qemu-user-static` into `~/.cache/pinguin-native` without root. That is all the unit tests need; the script then stops with an error about a missing runtime image, which only the integration tests use (see below).

```sh
bash tools/host-toolchain.sh

make build/linux/mdlinux build/linux/unit guests
make check                              # 27 unit tests on 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # the same tests on simulated iOS 16 KiB pages
```

The 62 Python integration tests also need an AArch64 Ubuntu root filesystem in `$MD_ROOT`. The script builds one from Pinguin's runtime image, which isn't published yet; until then, point `MD_ROOT` at your own extracted root:

```sh
. ~/.cache/pinguin-native/env.sh
make all
cd tests && python3 -m unittest discover -p 'test_native_*.py'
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
| [`tests/`](tests) | C unit tests, freestanding guest programs, Python integration tests |
| [`selftest/`](selftest) | The on-device M1 self-test and its expected output |
| [`docs/`](docs) | [Architecture](docs/architecture.md), [syscall reference](docs/syscalls.md), [embedding guide](docs/embedding.md) |

## Security

Guest code runs inside the host app with JIT enabled. Pinguin is a compatibility layer, not a sandbox: a guest program can do anything the app can. Read [SECURITY.md](SECURITY.md) before running untrusted binaries or reporting a vulnerability.

## Contributing

Syscall implementations, iPhone test logs, bug reports and doc fixes are all welcome. [CONTRIBUTING.md](CONTRIBUTING.md) explains the setup, the conventions and which tests to run.

## License

[Apache License 2.0](LICENSE). See [NOTICE](NOTICE).
