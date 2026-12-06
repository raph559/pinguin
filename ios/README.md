# Pinguin for iOS

`ios/` has what an iOS app needs besides the engine itself (`core/`, `host/host_darwin.c`, `gl/host_gl.c`, `vk/host_vk.c`).

`Engine/` is compiled by the app. `PinguinEngine.h` unpacks the guest root, installs Valve's ARM64 Linux Steam client and starts the sessions. The X server's screen is shown with Metal, with MetalFX or FSR 1.0 scaling, frame generation and frame pacing (`Screen.h`, `FrameGen.h`, `KeepUp.h`, `GPUPasses.h`). The picture comes over the X server's RFB socket (`RFB.h`), and touches and typed text go back to the session the same way. `Engine/` also has sound (`AudioOut.h`), the controller (`Gamepad.h`) and the performance HUD (`PerformanceHUD.h`).

`tools/package.py` provides the rest of the app's bundle: the guest root, ANGLE and KosmicKrisp. `tools/` also has the device scripts (`device.py`, `check_root.sh`).

## Sessions

Each `PinguinEngine` method starts one:

- `runSelfTestWithLine:done:` runs the M1 self-test and the host register probes.
- `startMinesWithLine:attach:` runs `Xtigervnc` with `xdemineur`. `startDesktopWithLine:attach:` adds `matchbox-window-manager`, GL gears and `xmessage` beside it.
- `startGearsWithLine:attach:` runs `es2_info` and `es2gears_x11`, drawing through ANGLE on Metal.
- `startCubeWithLine:attach:` runs Khronos's `vkcube` on KosmicKrisp. `startX86CubeWithLine:attach:` runs the PC's `vkcube` under FEX, whose Vulkan thunk passes its calls to the same library.
- `runVulkanTestWithLine:done:` checks the guest's Vulkan 1.4 on KosmicKrisp without a window: it lists the GPU and has it fill a buffer. It then runs the PC's `vulkaninfo` through FEX's Vulkan thunk and checks that a PC program that crashes says where (`selftest/x86crash.c`, preloaded into x86 programs).
- `startOpenGLWithLine:attach:` runs `gldepth`, which reads back whether the depth test works, then `glxinfo` and `glxgears` on Mesa's zink, which draws OpenGL with the guest's Vulkan: as ARM64 programs for 10 s, then as PC programs under FEX, whose `libGL` is FEX's thunk to the same Mesa, until stopped. The log says which driver each one got. On a PC, `tests/test_native_vk.py` covers the ARM64 half on lavapipe.
- `runFEXTestWithLine:done:` runs x86-64 programs through FEX: one without libraries, then the PC's `uname`, `bash`, `openssl` and `python3` and Pinguin's own test programs, then a stock Unity game in batch mode when one is installed.
- `startJavaWithLine:attach:` runs Mojang's x86 Java 8 under FEX, started by a position-independent copy of its launcher (`selftest/java_launcher.c`): its version, then a small program, interpreted and then compiled, that computes, fills the heap from four threads and starts another program. Java comes in `java-test.tar`, which `device.py --java` copies to the phone and the engine unpacks.
- `startMinecraftWithLine:attach:` runs Minecraft 1.7.10 on that Java the way a Linux PC does: Mojang's own jars, x86 natives and assets from `minecraft.tar`, with a `launch.json` naming the classpath, OpenGL through FEX's thunk to zink, offline under a placeholder name. When `mc1710/launch-play.json` (same fields) is there, it runs instead, for a player's own setup such as a jar mod. A bench run (`benchMinecraft`) always uses `launch.json`.
- `startGodotGameWithLine:attach:` runs the first installed Godot game with a position-independent build of its engine (`tools/build-godot.sh`) under FEX.
- `installSteamWithLine:done:` downloads Valve's ARM64 Linux Steam client into the guest's home, and `startSteamWithLine:attach:` runs it. When a game starts, x86 games go through `steam/x86-exec`, and `steam/compat-exec` takes the place of the `FEX-Emu`, Steam Linux Runtime and `pressure-vessel-wrap` wrappers. While the game runs, `compat-exec` also lowers the priority of `steamwebhelper` and `steam` with `steam/renice`.

The x86 tests (the x86 cube, the x86 halves of the Vulkan and OpenGL tests, and the FEX test) use the x86 root made from Steam's Linux runtime once Steam has installed it with its first game. Until then they use Pinguin's own x86 root (`tools/x86root`), which has those programs in `/opt/tests`.

A session's log is `NativeSession.log`, and the three before it are kept (`.1.log` to `.3.log`).

Every session has ALSA sound through Pinguin's sound card (`selftest/asound.conf`, `core/sound.c`, up to 16 streams mixed) and a controller: one paired with the iPhone drives a virtual Xbox 360 pad at `/dev/input/event0`.

## x86 programs

x86-64 and 32-bit `i386` programs run under the app's own build of FEX and FEXServer (`/opt/pinguin/fex`), built by `tools/fex/build-fex.sh` from the `pinguin` branch of github.com/raph559/FEX, with its 64-bit and 32-bit OpenGL, Vulkan and vDSO thunks and `< 4 GiB` pointer translation. Java and Minecraft load their x86 libraries from Pinguin's own x86 root (`/opt/pinguin/x86root`: Debian's glibc, X11 client libraries, ALSA and FreeType, built by `tools/x86root/build-x86root.sh` with each package's copyright notice), so they need nothing from Steam. Steam's games use `/home/deck/.fexroot`, assembled from Steam Linux Runtime 4. FEX's license and those of the libraries built into it are in `ios/licenses/FEX-Emu-LICENSE`.

## What goes in the app

- the engine (`core/`, `host/host_darwin.c`, `gl/host_gl.c`, `vk/host_vk.c`, `ios/Engine/`)
- the guest root, from `guest_root()`: `NativeRoot.tar` and, unpacked over it, what Pinguin builds in `NativeExtras.tar`. It's the host tests' Ubuntu root, except for Python: Ubuntu's `python3` is a fixed-address program linked at 0x400000, which iOS keeps unmapped, so the root carries a position-independent CPython 3.14 from [python-build-standalone](https://github.com/astral-sh/python-build-standalone) in `/opt/python`, with `/usr/bin/python3` pointing to it
- from `embed_graphics()`, ANGLE's `EGL` and `GLESv2` frameworks (from UTM's release) and Mesa's `vulkan_kosmickrisp` framework (built from source by `tools/kosmickrisp/build-kosmickrisp.sh`)
- `vkcube` from Ubuntu's arm64 `vulkan-tools` (Apache-2.0, with its copyright file)
- `glxinfo` and `glxgears` from Ubuntu's `mesa-utils-bin`, arm64 and amd64 (with their copyright file)
- Pinguin's x86 root (`tools/x86root`): Debian trixie's x86-64 libraries for Java and Minecraft, and for the x86 tests `bash`, `coreutils`' `uname`, `openssl`, `python3.13` and `vulkan-tools`' `vkcube` and `vulkaninfo`, each package's copyright file in its `usr/share/doc`
- `Pinguin.version`, the Pinguin commit the app was built with, which the engine's logs name
- `NativeRoot.digest`, the SHA-256 of `NativeRoot.tar` and `NativeExtras.tar`. The engine unpacks the root again only when one of them changed, and only `NativeExtras.tar` when that alone did, so the app's build number does not matter
- the licenses in `ios/licenses/`: ANGLE's (BSD) in `ANGLE-LICENSE` and FEX's in `FEX-Emu-LICENSE`

## Build

`ios/tools/package.py` runs on Linux or WSL. It needs:

- an iPhoneOS SDK installed as a Swift SDK (or `IPHONEOS_SDK` set to its directory)
- swiftly's clang on `PATH`
- the guest root and cross toolchain from `tools/host-toolchain.sh`

`guest_root()` also needs `x86_64-linux-gnu-gcc` for the x86 test programs and the outputs of `tools/fex/build-fex.sh`, `tools/x86root/build-x86root.sh` and `tools/bench-world/bench_world.py`; it says which one is missing.

An app's packager imports `package.py` for `guest_root()`, `embed_graphics()` and the iOS compiler. On its own, it only checks that `ios/Engine` and the engine compile for iOS:

```sh
export PATH="$HOME/.local/share/swiftly/bin:$PATH"
python3 ios/tools/package.py --check
```

## Run

iOS grants JIT only while a debugger is attached. The app is installed into LiveContainer and started with Launch with JIT, using StikDebug, which also answers the engine's `brk #0x69` requests to make JIT pages executable. The engine unpacks the guest root again whenever the app's build number changes; `/home/deck`, where Steam is installed, is kept.

Logs go to `Application Support/Pinguin/` in the app's data container: `NativeSelfTest.log`, `NativeSession.log`, `NativeFEXTest.log`, `NativeVulkanTest.log` and `SteamInstall.log`. Each one starts with the version and build that wrote it.

Guest paths use `/opt/pinguin`, the same layout as the host tests' root.
