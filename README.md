# Pinguin

[![CI](https://github.com/raph559/pinguin/actions/workflows/ci.yml/badge.svg)](https://github.com/raph559/pinguin/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

Pinguin is an engine that runs Linux programs inside an iOS app, without a VM. Guest and host are both ARM64, so ARM64 Linux code runs straight on the CPU: Pinguin only rewrites the few instructions Darwin won't run as they are (syscalls, the TLS register, x18, PC-relative code) and implements the Linux syscalls itself on top of Darwin. x86 programs go through [FEX](https://github.com/FEX-Emu/FEX). Vulkan reaches Metal through Mesa's KosmicKrisp driver, and desktop OpenGL goes through zink on top of it.

There's no app in this repo. The app being built on it, Pinguin, isn't released yet.

iOS only allows JIT while a debugger is attached, so anything built on Pinguin has to be sideloaded (into LiveContainer, launched with JIT through StikDebug) and can't go on the App Store.

## Status

Tested on an iPhone 16 Pro running iOS 27.2.1:

- Valve's ARM64 Linux Steam client runs natively. It logs in, downloads games and launches them.
- People Playground (Unity, x86-64, Vulkan), launched from Steam: 60 fps.
- Minecraft: Java Edition 1.7.10 with OptiFine, on Mojang's x86 Java 8, OpenGL through zink: 60 fps.
- Upload Labs (Godot 4, x86-64): playable, not tried from Steam yet.
- Sound goes through an ALSA card mixed in software, and a paired controller (tested with a DualShock 4) shows up as an Xbox 360 pad.

Not working yet, or not tried:

- Windows games through Proton. What Wine needs from the kernel (`futex_waitv`, `esync`'s eventfd passing, `process_vm_readv`) passes on the Linux test host, but no Proton game has run on a phone.
- Games that need OpenGL 3.2 or later. zink reports 3.3 core, but nothing that needs it has been tried on the phone.
- Steam's own UI is drawn by Chromium on the CPU, so the store is slow and heats the phone up.
- Metal compiles each shader the first time a game uses it, which can cause a short stutter.

[docs/architecture.md](docs/architecture.md) explains how it works, and [docs/syscalls.md](docs/syscalls.md) lists the syscalls.

## Building

The engine builds and tests on any Linux machine (x86-64 or ARM64, WSL2 works). It's cross-compiled for `aarch64-linux-gnu` and the tests run under `qemu-aarch64-static`, the same way CI runs them. You need `clang`, `make` and a Debian or Ubuntu package archive; `tools/host-toolchain.sh` puts the sysroot, `lld` and qemu in `~/.cache/pinguin-native`, without root.

```sh
bash tools/host-toolchain.sh
make build/linux/mdlinux build/linux/unit guests
make check                              # 4 KiB pages
MD_NATIVE_PAGE_SIZE=16384 make check    # iOS's 16 KiB pages
```

The last step of `host-toolchain.sh` builds an AArch64 Ubuntu root filesystem from Pinguin's runtime image, which isn't published, so it fails for now. Only the Python integration tests need that root; until the image is out, point `MD_ROOT` at a root you extracted yourself:

```sh
. ~/.cache/pinguin-native/env.sh
make all
cd tests && python3 -m unittest discover -p 'test_*.py'
```

The iOS pieces (FEX, the x86 libraries, Mesa, KosmicKrisp) build on Linux too, in Docker. For those you also need an iPhoneOS SDK installed as a Swift SDK (or `IPHONEOS_SDK` set to it) and swiftly's `clang` on `PATH`:

```sh
bash tools/fex/build-fex.sh
bash tools/x86root/build-x86root.sh
bash tools/mesa/build-mesa.sh --release
bash tools/kosmickrisp/build-kosmickrisp.sh
python3 tools/bench-world/bench_world.py ~/.cache/pinguin-native/pinguin-port-v1.tar

export PATH="$HOME/.local/share/swiftly/bin:$PATH"
python3 ios/tools/package.py --check    # compiles ios/Engine and the engine for iOS
```

## Using it in an app

Everything goes through one header, [`include/mdnative.h`](include/mdnative.h):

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

`md_native_connect_unix()` opens a socket inside the guest (an X server's, say), and `md_native_set_hostcalls()` lets guest libraries call host functions; the GL and Vulkan bridges use it. [docs/embedding.md](docs/embedding.md) has the rest, including the `mdlinux` runner and the debug variables.

An iOS app also compiles [`ios/Engine/`](ios/Engine): guest root setup, the Steam installer, the sessions, and the Metal presenter with MetalFX or FSR scaling, frame generation and frame pacing, plus sound and the controller. Its packager calls [`ios/tools/package.py`](ios/tools/package.py) for the guest root and the graphics frameworks. [ios/README.md](ios/README.md) has the details.

Guest code runs with all of the app's permissions; Pinguin is not a sandbox. Read [SECURITY.md](SECURITY.md) before running binaries you don't trust.

## Contributing

Issues and pull requests are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) covers the setup and the tests to run.

## Credits

- [FEX-Emu](https://github.com/FEX-Emu/FEX) for x86, built from [a fork](https://github.com/raph559/FEX) with a few fixes (branch `pinguin`)
- [Mesa](https://mesa3d.org) for KosmicKrisp and zink
- [ANGLE](https://chromium.googlesource.com/angle/angle) for OpenGL ES, taken from [UTM](https://github.com/utmapp/UTM)'s release
- [python-build-standalone](https://github.com/astral-sh/python-build-standalone) for the guest's Python
- [LiveContainer](https://github.com/LiveContainer/LiveContainer) and [StikDebug](https://github.com/StephenDev0/StikDebug), without which none of this would run on iOS

## License

Apache 2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE). Third-party parts keep their own licenses.
