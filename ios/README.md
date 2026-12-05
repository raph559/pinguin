# Pinguin for iOS

A small test app for running Pinguin on an iPhone or iPad. It runs the engine's self-test and two X11 sessions:

- **Mines:** `Xtigervnc` with `xdemineur`.
- **GL gears:** `es2_info` and `es2gears_x11` drawing through ANGLE on Metal.

**Vulkan** checks the guest's Vulkan on KosmicKrisp without a window: it lists the GPU and has it fill a buffer.
**Java** runs Mojang's x86 Java 8 under FEX, started by a position-independent copy of its launcher (`selftest/java_launcher.c`) (packed into `java-test.tar` and copied with `device.py --java`; the app unpacks it): its version, then a small program, interpreted and then compiled, that computes, fills the heap from four threads and starts another program.
**Minecraft** runs Minecraft 1.7.10 on that Java as a Linux PC does: Mojang's own jars, x86 natives and assets, packed into `minecraft.tar` with a `launch.json` naming the classpath, OpenGL through FEX's thunk to zink, offline under a placeholder name. Outside the bench, a `mc1710/launch-play.json` put on the phone beside it (the same fields) is run instead, for a player's own setup such as a jar mod; the bench always runs `launch.json`.
**FEX**: the sessions run x86 programs under the app's own build of FEX and FEXServer (`/opt/pinguin/fex`, built by `tools/fex/build-fex.sh` from the `pinguin` branch of github.com/raph559/FEX: Steam's version with three fixes for code that rewrites itself), from `~/.pinguin-fex`, with its OpenGL and Vulkan thunks, built from the same source as Steam's. Java and Minecraft load their x86 libraries from Pinguin's own x86 root (`/opt/pinguin/x86root`, Debian's glibc, X11 client libraries, ALSA and FreeType, built by `tools/x86root/build-x86root.sh` with each package's copyright notice), so they need nothing from Steam; Steam's games keep the root made from its Linux runtime. FEX's license and those of the libraries built into it are in `FEX-Emu-LICENSE`.
**Godot game** runs the first installed Godot 4.7 game: its own data on a position-independent build of the official engine (`tools/build-godot.sh`, copied with `device.py --engine`), since the game's program is that engine at a fixed address iOS keeps unmapped. A session's log is `NativeSession.log`, and the three before it are kept (`.1.log` to `.3.log`). When the screen has not changed for 10 s after drawing for a while, every thread's state is written to the log.

Every session has sound (ALSA's default device, `selftest/asound.conf`, through `/dev/pinguin-audio`) and a controller: one paired with the iPhone drives a virtual Xbox 360 pad at `/dev/input/event0`.

**Cube** is a fourth session: Khronos's `vkcube` drawing in a window through the same library. **x86 cube** runs the PC's `vkcube` from Steam's runtime under FEX, its Vulkan calls passed to the same library by FEX's thunk; **Vulkan** also checks the PC's `vulkaninfo` that way, and that a PC program that crashes says where (`selftest/x86crash.c`, preloaded into x86 programs).

**OpenGL** runs `glxinfo` and `glxgears` on Mesa's zink, which draws OpenGL with the guest's Vulkan: as ARM64 programs, then as PC programs under FEX, whose `libGL` is FEX's thunk to the same Mesa. It first runs `gldepth`, which reads back whether the depth test works, then ARM64 gears for 10 s, then the PC gears until Stop. zink is offered neither the driver's geometry shaders, which do not compile for it (`MD_VK_GEOMETRY=1` offers them), nor host image copies, which leave it without a depth buffer. zink is not offered the driver's geometry shaders, which do not compile for it (`MD_VK_GEOMETRY=1` offers them). The log says which driver each one got, and `NativeHost.log` holds the driver's own errors. The PC check of this path covers the ARM64 half on lavapipe (`tests/test_native_vk.py`).

The X server's screen is shown through its RFB socket, so touches and typed text reach the session.

The app contains:

- the engine (`core/`, `host/host_darwin.c`, `gl/host_gl.c`, `vk/host_vk.c`);
- a guest root (`NativeRoot.tar` and, unpacked over it, what Pinguin builds in `NativeExtras.tar`; both once per build). It is taken from the host tests' Ubuntu root, except for Python: Ubuntu's `python3` is a fixed-address program linked at 0x400000, which iOS keeps unmapped. The root instead carries a position-independent CPython 3.14 from [python-build-standalone](https://github.com/astral-sh/python-build-standalone) in `/opt/python`, with `/usr/bin/python3` pointing to it;
- ANGLE's `EGL` and `GLESv2` frameworks (from UTM's release) and Mesa's `vulkan_kosmickrisp` framework (built from source by `tools/kosmickrisp/build-kosmickrisp.sh`);
- `vkcube` from Ubuntu's arm64 `vulkan-tools` (Apache-2.0, its copyright file beside it);
- `glxinfo` and `glxgears` from Ubuntu's `mesa-utils-bin`, arm64 and amd64 (their copyright file beside them).

The licence of ANGLE (BSD) is in `licenses/` and goes into the app.

## Build

The app builds on Linux or WSL. You need:

- an iPhoneOS SDK installed as a Swift SDK (or `IPHONEOS_SDK` set to its directory);
- swiftly's clang on `PATH`;
- the guest root and cross toolchain from `tools/host-toolchain.sh`.

```sh
export PATH="$HOME/.local/share/swiftly/bin:$PATH"
python3 ios/tools/package.py --version 0.1.0 --build 1
```

This writes `ios/build/Pinguin-<version>.ipa`. Raise `--build` with every install: the app unpacks its guest root only when the build number changes.

## Run

Pinguin needs JIT, which iOS grants only while a debugger is attached.

1. Install the unsigned IPA into LiveContainer.
2. Start it with **Launch with JIT**, using StikDebug, which also answers the engine's `brk #0x69` requests to make JIT pages executable.

Logs go to `Application Support/Pinguin/` in the app's data container:

- `NativeSelfTest.log` for the self-test;
- `NativeSession.log` for the X sessions.

Each log starts with the version and build that wrote it.

Guest paths still use `/opt/pinguin`, the layout the host tests' root shares.
