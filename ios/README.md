# Pinguin for iOS

- `Engine/` is what any iOS app embedding Pinguin compiles. It unpacks the guest root, installs Steam's Linux client and starts the sessions (`PinguinEngine.h`). It shows the X server's screen with Metal, with MetalFX or FSR 1.0 scaling, frame generation and frame pacing (`Screen.h`, `FrameGen.h`, `KeepUp.h`, `GPUPasses.h`). It also carries sound (`AudioOut.h`), the controller (`Gamepad.h`), the RFB client (`RFB.h`) and the performance HUD (`PerformanceHUD.h`).
- `tools/` provides the rest of the app's bundle (`package.py`: the guest root, ANGLE and KosmicKrisp) and the device scripts.

Pinguin has no app of its own and makes no IPA. The app that embeds it (Pinguin) shows the screen and the menus. Through `PinguinEngine` it can run the self-test, Valve's ARM64 Linux Steam client, Minecraft: Java Edition, and several X11 and graphics sessions:

- **Steam:** Valve's ARM64 Linux Steam client. Pressing Play runs x86 games through `steam/x86-exec` and unwraps `FEX-Emu`, `SteamLinuxRuntime` (1 to 4 and sniper), and `pressure-vessel-wrap` through `steam/compat-exec`. While a game runs, `steam/renice` moves `steamwebhelper` and `steam` onto efficiency cores.
- **Mines:** `Xtigervnc` with `xdemineur`.
- **GL gears:** `es2_info` and `es2gears_x11` drawing through ANGLE on Metal.

**Vulkan** checks the guest's Vulkan 1.4 on KosmicKrisp without a window: it lists the GPU and has it fill a buffer.
**Java** runs Mojang's x86 Java 8 under FEX, started by a position-independent copy of its launcher (`selftest/java_launcher.c`) (packed into `java-test.tar` and copied with `device.py --java`; the app unpacks it): its version, then a small program, interpreted and then compiled, that computes, fills the heap from four threads and starts another program.
**Minecraft** runs Minecraft 1.7.10 on that Java as a Linux PC does: Mojang's own jars, x86 natives and assets, packed into `minecraft.tar` with a `launch.json` naming the classpath, OpenGL through FEX's thunk to zink, offline under a placeholder name. Outside the bench, a `mc1710/launch-play.json` put on the phone beside it (the same fields) is run instead, for a player's own setup such as a jar mod; the bench always runs `launch.json`.
**FEX**: x86-64 and 32-bit `i386` programs run under the app's own build of FEX and FEXServer (`/opt/pinguin/fex`, built by `tools/fex/build-fex.sh` from the `pinguin` branch of github.com/raph559/FEX), with its 64-bit and 32-bit OpenGL, Vulkan, and vDSO thunks and `< 4 GiB` pointer translation. Java and Minecraft load their x86 libraries from Pinguin's own x86 root (`/opt/pinguin/x86root`, Debian's glibc, X11 client libraries, ALSA and FreeType, built by `tools/x86root/build-x86root.sh` with each package's copyright notice), so they need nothing from Steam; Steam's games use `/home/deck/.fexroot` assembled from Steam Linux Runtime 4. FEX's license and those of the libraries built into it are in `FEX-Emu-LICENSE`.
**Godot game** runs an installed Godot 4.7 game. With Pinguin's `< 4 GiB` backing region, unmodified non-PIE x86-64 games also launch straight from Steam without relinking. A session's log is `NativeSession.log`, and the three before it are kept (`.1.log` to `.3.log`). When the screen has not changed for 10 s after drawing for a while, every thread's state is written to the log.

Every session has ALSA sound (`selftest/asound.conf`, up to 16 streams mixed into `/dev/pinguin-audio`) and a controller: one paired with the iPhone drives a virtual Xbox 360 pad at `/dev/input/event0`.

**Cube** is a fourth session: Khronos's `vkcube` drawing in a window through the same library. **x86 cube** runs the PC's `vkcube` from Steam's runtime under FEX, its Vulkan calls passed to the same library by FEX's thunk; **Vulkan** also checks the PC's `vulkaninfo` that way, and that a PC program that crashes says where (`selftest/x86crash.c`, preloaded into x86 programs).

**OpenGL** runs `glxinfo` and `glxgears` on Mesa's zink, which draws OpenGL with the guest's Vulkan: as ARM64 programs, then as PC programs under FEX, whose `libGL` is FEX's thunk to the same Mesa. With KosmicKrisp's `VK_EXT_transform_feedback` (`tools/kosmickrisp/patches/0014-kk-transform-feedback.patch`), zink exposes OpenGL 3.3 Core on Apple9 (iPhone 16 Pro) and 4.6 Core on Apple11+. It first runs `gldepth`, which reads back whether the depth test works, then ARM64 gears for 10 s, then the PC gears until Stop. The log says which driver each one got, and `NativeHost.log` holds the driver's own errors. The PC check of this path covers the ARM64 half on lavapipe (`tests/test_native_vk.py`).

The X server's screen is shown through its RFB socket, so touches and typed text reach the session.

An app built on Pinguin carries:

- the engine (`core/`, `host/host_darwin.c`, `gl/host_gl.c`, `vk/host_vk.c`, `ios/Engine/`);
- a guest root (`NativeRoot.tar` and, unpacked over it, what Pinguin builds in `NativeExtras.tar`; both once per build). It is taken from the host tests' Ubuntu root, except for Python: Ubuntu's `python3` is a fixed-address program linked at 0x400000, which iOS keeps unmapped. The root instead carries a position-independent CPython 3.14 from [python-build-standalone](https://github.com/astral-sh/python-build-standalone) in `/opt/python`, with `/usr/bin/python3` pointing to it;
- ANGLE's `EGL` and `GLESv2` frameworks (from UTM's release) and Mesa's `vulkan_kosmickrisp` framework (built from source by `tools/kosmickrisp/build-kosmickrisp.sh`);
- `vkcube` from Ubuntu's arm64 `vulkan-tools` (Apache-2.0, its copyright file beside it);
- `glxinfo` and `glxgears` from Ubuntu's `mesa-utils-bin`, arm64 and amd64 (their copyright file beside them).

The licences of ANGLE (BSD) and FEX are in `licenses/` and go into the app.

## Build

`ios/tools/package.py` runs on Linux or WSL. It needs:

- an iPhoneOS SDK installed as a Swift SDK (or `IPHONEOS_SDK` set to its directory);
- swiftly's clang on `PATH`;
- the guest root and cross toolchain from `tools/host-toolchain.sh`.

An app's packager imports it for `guest_root()`, `embed_graphics()` and the iOS compiler. On its own it only checks that `ios/Engine` and the engine compile for iOS:

```sh
export PATH="$HOME/.local/share/swiftly/bin:$PATH"
python3 ios/tools/package.py --check
```

## Run

Pinguin needs JIT, which iOS grants only while a debugger is attached. The app that embeds it is installed into LiveContainer and started with **Launch with JIT**, using StikDebug, which also answers the engine's `brk #0x69` requests to make JIT pages executable. The app unpacks its guest root again whenever its build number changes.

Logs go to `Application Support/Pinguin/` in the app's data container:

- `NativeSelfTest.log` for the self-test;
- `NativeSession.log` for the X sessions.

Each log starts with the version and build that wrote it.

Guest paths still use `/opt/pinguin`, the layout the host tests' root shares.
