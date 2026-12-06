# Changelog

All notable changes to Pinguin are documented in this file.

## 1.0.0, later builds

### No app after build 269

- Pinguin no longer has an app of its own or makes an IPA. Pinguin is the app that embeds the engine. The test app (`ios/App`: the home screen, its menus and the bench) is removed. Its code, the bench included (`ios/App/Bench.m`), is at commit e9611e1.
- `ios/tools/package.py` keeps what an app's packager calls: `apple_sdk()`, `ios_compiler()`, `guest_root()`, `embed_graphics()` and `mesa_digest()`. `--check` compiles `ios/Engine` and the engine for iOS and writes nothing. `--version`, `--build`, `--mesa` and `--stock-mesa` are gone with the IPA.

### Build 269

- The iOS code that any app embedding Pinguin needs moved out of the test app into `ios/Engine/`: `PinguinEngine`, `RuntimeRoot`, `SteamInstaller`, `SteamPackages`, `Probe`, `RFB`, `AudioOut`, `Gamepad`, `FrameGen`, `GPUPasses`, `KeepUp`, `PerformanceHUD`, and `Screen`. `Screen` was taken out of `ios/App/main.m` and now has its own header, `Screen.h`. `ScreenInstall()` makes a `Screen` the engine's Vulkan presenter and sets the controller's touch hooks. `ios/App/` keeps the home screen, its menus and the bench. The packager compiles both folders (`ios/tools/package.py`). No behaviour change.
- `tools/session.py` built the RFB client from a path outside the repository, left over from before Pinguin was split out of Pinguin. It now builds `ios/Engine/RFB.c`.

## 1.0.0 (Build 268)

- Proton and Wine kernel primitives (`core/futex.c`, `core/sys_thread.c`, `core/sys_mm.c`, `core/sys_net.c`, `core/sys_poll.c`, `core/sys_fs.c`, `core/sys_signal.c`, `core/sys_misc.c`, `host/`, `steam/compat-exec`, `steam/x86-exec`, `ios/App/PinguinEngine.m`, `tests/test_native_proton.py`):
  - Added Linux 5.16+ `futex_waitv` (syscall 449) with sorted unique bucket locking and cross-process `(dev, ino, offset)` futex keys on file-backed `MAP_SHARED` mappings (`core/sys_mm.c`, `core/futex.c`), for Wine/Proton `fsync`.
  - Preserved ref-counted `md_eventfd` handles across `AF_UNIX` `sendmsg`/`recvmsg` `SCM_RIGHTS` (both `socketpair` and bound/accepted sockets) on Darwin and Linux, for Wine `esync`.
  - Added `process_vm_readv` (270), `process_vm_writev` (271), `preadv` (69), `pwritev` (70), `preadv2` (286), `pwritev2` (287), `rt_sigqueueinfo` (138), `rt_tgsigqueueinfo` (240), `kcmp` (272, `KCMP_FILE`), and `prctl` (`PR_SET_TIMERSLACK`, `PR_GET_TIMERSLACK`, `PR_SET_VMA`), for 209 registered Linux AArch64 syscalls.
  - Honored non-fixed `< 4 GiB` `mmap` hints inside `p->low_base` once the low backing region is active, and raised `MD_MAX_FDS` / guest `RLIMIT_NOFILE` to `4096` and host `RLIMIT_NOFILE` up to `10240` in `md_host_raise_limits()`.
  - Updated `steam/compat-exec` and `PinguinEngine.m` to unwrap `SteamLinuxRuntime_sniper/_v2-entry-point` and `pressure-vessel-wrap` (preserving `--env=KEY=VAL` flags before `--`), and fixed a parallel symlink race on `$STEAM_COMPAT_DATA_PATH/fex-emu/Server` in `steam/x86-exec`.
- 32-bit `i386` FEX thunks (`tools/fex/Dockerfile`, `tools/fex/build-fex.sh`):
  - Built and packaged `HostThunks_32/libGL-host.so`, `GuestThunks_32/libGL-guest.so`, and `GuestThunks_32/libVDSO-guest.so` alongside the 64-bit thunks. Verified on the Linux test host with `i386` and `x86-64` binaries under `MD_NATIVE_EMULATE_LOW4G=1`, 16 KiB pages, and `MD_NATIVE_FEX_JIT=native`.
- Multi-stream ALSA mixing (`core/sound.c`, `selftest/asound.conf`, `tests/guest/devices.c`):
  - Replaced single-stream `/dev/snd/pcmC0D0p` exclusivity (`EBUSY` on a second open) with a 16-stream software mixer resampling concurrent streams into the shared 48 kHz stereo host sink, and added `ctl.hw`, `pcm.hw`, and `pcm.plughw` to `selftest/asound.conf`.
- `VK_EXT_transform_feedback` in KosmicKrisp (`tools/kosmickrisp/patches/0014-kk-transform-feedback.patch`):
  - Implemented the 6 command buffer entrypoints, `VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT`, `libkk` OpenCL prefix-sum/counter/indirect-byte-count kernels, and synthesized passthrough GS lowering via `src/poly`, lifting zink from OpenGL 2.1 to OpenGL 3.3 Core on Apple9 (iPhone 16 Pro) and 4.6 Core on Apple11+, and covering D3D10/11 Stream Output in DXVK.
- Steam cache size, background QoS, and KosmicKrisp shader cache (`ios/App/PinguinEngine.m`, `host/`, `core/`, `steam/renice.c`, `steam/compat-exec`, `tools/kosmickrisp/patches/0013-kk-mtllib-cache-and-more-archives.patch`):
  - Raised the ARM64 translation cache under `MD_NATIVE_FEX_JIT=native` from 112 MiB to 288 MiB on >= 6 GiB devices so Steam and `steamwebhelper` stop thrashing the cache, and added lower-overhead Chromium flags for `steamwebhelper`.
  - Implemented POSIX `setpriority`/`getpriority` mapped to Apple Silicon QoS classes (`QOS_CLASS_BACKGROUND` on efficiency cores for nice >= 10, `QOS_CLASS_UTILITY` for nice >= 1, `QOS_CLASS_USER_INTERACTIVE` for nice <= 0), `/proc/<pid>/comm`, nice in `/proc/<pid>/stat`, synthesized `/proc/stat`, and a small ARM64 `renice` binary used by `steam/compat-exec` to demote `steamwebhelper` (nice 19) and `steam` (nice 5) while a game runs and restore them on exit.
  - Added a 256-entry LRU `MTLLibrary` cache, 64 incremental shader archive slots (up from 12), and a 7.5 to 8 s quiet flush debounce in KosmicKrisp.

## 0.3.0, later builds

### Build 265

- **Generic Vulkan sRGB swapchain WSI & direct Metal presentation (`vk/guest_wsi.c`, `ios/App/main.m`)**:
  - `vkGetPhysicalDeviceSurfaceFormatsKHR` now advertises both `VK_FORMAT_B8G8R8A8_UNORM` and `VK_FORMAT_B8G8R8A8_SRGB` (`VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`), fixing linear-color-space Vulkan engines (Unity, Godot, DXVK, vkd3d-proton) that look for an sRGB backbuffer format.
  - `make_image` sets `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` on `VK_FORMAT_B8G8R8A8_SRGB` and `VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR` swapchains so KosmicKrisp enables `MTLTextureUsagePixelFormatView` while keeping Apple GPU lossless compression.
  - Added NULL-handle guards to `vkGetSwapchainImagesKHR`, `vkAcquireNextImageKHR`, and `vkQueuePresentKHR`, plus swapchain failure logging in `vkCreateSwapchainKHR`.
  - `Screen.presentTexture:width:height:` in `ios/App/main.m` wraps `MTLPixelFormatBGRA8Unorm_sRGB` swapchain textures in a zero-copy `MTLPixelFormatBGRA8Unorm` texture view so direct GPU presentation, FSR 1.0/MetalFX upscaling, and optical-flow frame generation work natively on sRGB swapchains.
  - Verified on iPhone 16 Pro: clicking **Play** in Valve's ARM64 Steam client launches stock unmodified `People Playground.x86_64` (non-PIE Unity 2020.3 + Mono JIT, 26+ threads, native Vulkan sRGB -> KosmicKrisp Metal 4) at a locked **60 fps** (`120 fps` shown with x2 frame generation and FSR 1.0 upscaling, ~25% game GPU time, clean `2554/2554` Vulkan object reclamation on exit).

### Build 264

- **KosmicKrisp unsupported `VkFormat` guard (`tools/kosmickrisp/patches/0012-kk-guard-unsupported-format.patch`)**:
  - Guarded `kk_get_va_format(p_format) == NULL` in `kk_image_init`, `kk_image_view_init`, `kk_CreateBufferView`, and `kk_attachment_do_renderpass_resolve` so unsupported or undefined `VkFormat` calls log diagnostics and return `VK_ERROR_FORMAT_NOT_SUPPORTED` instead of crashing the host app.

### Build 263

- **FEX per-thread VA reduction and `< 4 GiB` host thunk pointer translation (`steam/x86-exec`, `ios/App/PinguinEngine.m`, `tools/fex/build-fex.sh`, FEX fork `acc1e329c`..`f2deab11e`)**:
  - Enabled `FEX_DISABLEL2CACHE=1` alongside FEX fork `acc1e329c` (skipping the 256 MiB L2 lookup tables -> 16 MiB/thread, plus compact 16 MiB `rpmalloc` spans with trimmed alignment padding -> 16 MiB retained instead of 512 MiB), allowing 26+ thread x86-64 workloads to run alongside Steam/CEF inside iOS's 64 GiB VA ceiling.
  - FEX fork `f2deab11e` translates guest `< 4 GiB` pointers across `libvulkan-host.so` (auto-generated `vk_low4g_repack.inl` covering 1,055 Vulkan structs / 358 commands with writable `pNext` restoration) and `libGL-host.so` (VBO/EBO/PBO-aware pointer translation), keeping opaque Vulkan/X11 handles and GL buffer offsets intact.

### Build 262

- **Steam `STEAM_COMPAT_DATA_PATH` FEXServer socket & env cleanup (`steam/x86-exec`, `steam/compat-exec`, `tests/test_native_run.py`)**:
  - FEX built with `BUILD_STEAM_SUPPORT=ON` looks for its `FEXServer` socket and `Config.json` under `$STEAM_COMPAT_DATA_PATH/fex-emu/` before `FEX_PORTABLE`, causing Build 261's Steam Play launch of `People Playground` to reach Pinguin's `FEX` and fail connecting to `compatdata/1118200/fex-emu/Server//1000.FEXServer.Socket`.
  - `steam/x86-exec` now removes any stale Valve `Config.json` under `$STEAM_COMPAT_DATA_PATH/fex-emu/` and symlinks `Server/` to Pinguin's shared persistent `FEXServer` directory (canonically resolved by `core/sys_net.c`), while keeping `STEAM_COMPAT_DATA_PATH` intact for games/tools, and unsets Steam's `LIBGL_KOPPER_DISABLE` and `VK_INSTANCE_LAYERS` before launching FEX. `steam/compat-exec` also strips `gameoverlayrenderer.so` from `LD_PRELOAD`.

### Build 261

- **Generic `Steam -> Play` launch chain (`include/mdnative.h`, `core/loader.c`, `steam/compat-exec`, `steam/x86-exec`, `ios/tools/package.py`, `ios/App/PinguinEngine.m`, `tests/test_native_run.py`)**:
  - Added Linux `binfmt_misc`-style x86-64/i386 ELF interpreter dispatch (`md_native_set_x86_interp`, `MD_NATIVE_X86_INTERP`) and generic `execve` suffix redirects (`md_native_add_exec_redirect`, `md_native_clear_exec_redirects`, `MD_NATIVE_EXEC_REDIRECT`) in `core/loader.c`.
  - Added `steam/compat-exec` (unwraps Valve's `FEX-Emu/fex-compat-tool`, `SteamLinuxRuntime_*/_v2-entry-point`, `scout-on-soldier-entry-point-v2`, and `FEX-Emu/usr/bin/FEX` without modifying Steam's files on disk or needing user/mount namespaces) and `steam/x86-exec` (strips `gameoverlayrenderer.so` from `LD_PRELOAD` and `steamrtarm64` from `LD_LIBRARY_PATH`, configures Pinguin's patched FEX, `FEX_ROOTFS`, Vulkan + OpenGL/Zink thunks, KosmicKrisp/Mesa, ALSA, and virtual Xbox 360 pad).
  - Updated `startSteamWithLine:` to enable host graphics (`gl:YES` — ANGLE + KosmicKrisp), install Pinguin's FEX, assemble `SteamLinuxRuntime_4` into `/home/deck/.fexroot` when present (falling back cleanly to bundled `/opt/pinguin/x86root`), start `FEXServer` with `-p 86400` (24 h idle timeout instead of 60 s), and enable the x86 `binfmt_misc` + compat-tool redirects for the Steam session (cleared on `stopWithDone:`).
  - Verified in WSL (`make check` 42/42, `test_x86_binfmt_and_steam_compat_exec`, and E2E launch of non-PIE `x86nonpie` at `0x400000` under `MD_NATIVE_EMULATE_LOW4G=1`, 16 KiB pages, and `MD_NATIVE_FEX_JIT=native` through both the `fex-compat-tool` + `SteamLinuxRuntime_4/_v2-entry-point` chain and direct `"native"` `binfmt_misc` exec).

### Build 260

- **Virtual `< 4 GiB` low-address backing across Pinguin and FEX (`core/sys_mm.c`, `core/mm.h`, `core/proc.h`, `core/procs.c`, `core/jitpool.c`, `core/native.c`, `core/profile.c`, `core/syscall.c`, `core/sys_fs.c`, `core/sys_net.c`, `core/sys_thread.c`, `core/sys_misc.c`, `core/loader.c`, `host/host_linux.c`, and FEX fork `6ca5e2af8`)**:
  - On hosts that forbid user mappings below 4 GiB (iOS, or Linux with `MD_NATIVE_EMULATE_LOW4G=1`), Pinguin lazily reserves a 4 GiB-aligned backing aperture (`p->low_base`) on the first `< 4 GiB` `MAP_FIXED` / `MAP_32BIT` request or FEX query (`0x4d46(5, &low_base)`), keeping `[low_base, low_base + 64 KiB)` `PROT_NONE` for null-guard faults, translating `< 4 GiB` pointers in syscalls/signals/futex/proc maps, and inheriting/reclaiming the aperture across `fork` / `execve`.
  - FEX translates guest addresses in `[64 KiB, 4 GiB)` to `LowBase + addr` across ARM64 JIT loads/stores/atomics/vectors/string/cache ops (zero extra instructions when `LowBase == 0`; 3 NZCV-safe instructions in 64-bit mode; 2 branchless instructions in 32-bit mode), frontend code fetch, SMC write-fault un-translation, signal frames, `ELFCodeLoader`, vDSO, and x64/x32 syscall/thread handlers.
  - Added unit/E2E coverage (`tests/guest/low4g.c`, `tests/test_native_mm.py` `test_low_4g_aperture`, `selftest/x86map32.c` JIT+SMC test, `selftest/x86nonpie.c` `ET_EXEC` at `0x400000` with pthreads/futex/signals/`fork`+`execv`, bundled via `ios/tools/package.py`).
  - Verified on iPhone 16 Pro (iOS 27.2.1, Build 260, `NativeFEXTest.log`):
    - Tests 1–6 (existing FEX suite): all PASS (`LowBase == 0`).
    - Test 7 (`x86map32`, `MAP_32BIT` JIT + SMC at `0x7ffef000`): PASS in `0.1 s`.
    - Test 7b (`x86nonpie`, `ET_EXEC` at `0x400000`, 4 pthreads + futex + `SIGUSR1` + `fork`/`execv`): PASS in `0.3 s`.
    - Test 7c (Steam Linux Runtime non-PIE `python3 3.13.5`): PASS in `0.6 s`.
    - Test 8 (stock unmodified `People Playground.x86_64` with no `unity-launcher` and no `no_map32.so`): loaded at `0x200000`, Mono JIT ran in `< 2 GiB` (`0x7ffde000..0x7ffe0000`) with all SMC write-faults handled, Unity `2020.3.1f1` preloaded `libsteam_api.so`, completed `MonoManager ReloadAssembly` in `1.063 s`, and reached `Current version: 1.28.59` / `Initialising control scheme menu` (`192 MiB` FEX code memory, `16 649` fast resumes / `0` trap, `0` code buffers discarded, `4 881 MB` memory left; only stopped at `-nographics` `NullGfxDevice` `UI/Default` null-shader deref at `0x50`).
- **iOS ALSA audio thread deadlock fix (`core/sound.c`, `core/sound.h`, `core/sys_fs.c`, `core/devices.c`, `core/sys_poll.c`, `core/sys_timerfd.c`)**:
  - Build 260's `People Playground` log caught a pre-existing iOS deadlock where `set_ready()` filled the ALSA poll readiness `AF_UNIX` socketpair with `send(..., MSG_DONTWAIT)` without `O_NONBLOCK` set on the socket; on XNU, `send(..., MSG_DONTWAIT)` blocked permanently in `__sendto` while holding `s->lock`, deadlocking `clock_main` and preventing the process from exiting.
  - Both ends of the sound, gamepad, eventfd, and timerfd internal socketpairs now keep `O_NONBLOCK` set (and `sys_fcntl`/`FIONBIO` preserve host `O_NONBLOCK` on ALSA device fds while tracking guest flags in `f->status_flags`). `md_sound_pcm_ioctl()` also translates `< 4 GiB` `snd_xferi.buf` pointers via `md_mm_low_to_host()`.

### Build 258

- **Jetsam-aware Minecraft RAM picker (`ios/App/PinguinEngine.h`, `ios/App/PinguinEngine.m`, `ios/App/main.m`)**: replaced the `physicalMemory / 2` ceiling with the app's actual iOS Jetsam limit (`os_proc_available_memory() + phys_footprint`, `6 143 MiB` on iPhone 16 Pro), unlocking **4 GB**, **5 GB**, and **6 GB** in the HUD menu's `Minecraft RAM` picker (noting choices within 1.5 GB of the Jetsam cap).

### Build 257

- **120 Hz-safe short screen queue floor (`ios/App/main.m`, `watchQueue:`)**: a frame now only counts as backed up when `waited >= 3` **and** its excess wait beyond the made frames (`late - ahead * hold`) is at least `50 ms`. Across build 256's 60 Hz and 120 Hz sessions, healthy Metal + CoreAnimation latency was `31–39 ms` beyond the made frames; at 120 Hz (`8.33 ms` hold), `3` holds was only `25 ms`, causing 3–4 unnecessary pace delays per 5 s even while holding 119.6 fps.
- **Scalable and configurable Minecraft JVM heap (`ios/App/PinguinEngine.h`, `ios/App/PinguinEngine.m`, `ios/App/main.m`)**:
  - Raised automatic maximum heap to **2048 MiB** (`2 GB`) on ≥ 8 GB devices (`physicalMemory >= 7 GiB`), **1536 MiB** on 6 GB devices, and **768 MiB** otherwise (`-Xms` up to `512m`), logged at startup (`Minecraft: JVM heap ... MiB (G1GC)`). Bench stays fixed at `1024 MiB` for comparability.
  - Added a **Minecraft RAM** picker in the HUD menu (`Auto`, `768 MB`, `1 GB`, `1.5 GB`, `2 GB`, `3 GB`, `4 GB`, disabling choices above half of physical RAM; saved in `NSUserDefaults` `minecraftMemoryMB` for the next launch).
  - `launch-play.json` / `launch.json` can now also provide per-version `memoryMB` (used when `Minecraft RAM` is `Auto`) and optional `jvmArgs`.

### Build 256

- Four mid-game stutter fixes from the build 255 play log:
  - **FEX 192 MiB code buffer unblocked (`core/jitpool.c`)**: resume trampoline chunks were spaced every 128 MiB + 1 chunk inside the 272 MiB JIT pool, capping the largest contiguous span at 128 MiB and making FEX's 192 MiB code buffer fail at startup (`no room for 196608 KiB (0 MiB in use)`). FEX fell back to 96 MiB, filled it every few minutes, discarded the buffer, and recompiled 22 949–62 227 blocks (209–423 ms freezes). Spacing trampolines by 256 MiB − 2 chunks uses both signs of ARM64 direct branch reach (±128 MiB, > 64 KiB overlap between neighbouring trampolines), opening a 255.8 MiB contiguous span with no extra memory.
  - **Short screen queue threshold and cooldown (`ios/App/main.m`, `watchQueue:`)**: raised the drain trigger from 2 to 3 shown frames ahead and added a 1.5 s cooldown between drains. Normal steady-state latency (presenter GPU time plus VSync phase) routinely crossed 2 holds (33.4 ms at native 60, 50.1 ms with x2), causing 221 unnecessary 16.6 ms pace delays in 4 minutes (up to 14 in 5 s) that directly produced 33–67 ms frame gaps without reducing latency.
  - **Play-mode frame-gen PNG dumps opt-in (`ios/App/main.m`)**: `Play-fg-*.png` frame dumps during normal play are now gated behind `NSUserDefaults` `dumpPlayFrames` (default off; bench dumps unchanged). In build 255, 37 dumps (111 full-resolution PNG encodes and disk writes) fired during play and raised presenter time to 14.4–18.7 ms vs 8.7–12.9 ms once dumps stopped.
  - **Minecraft JVM G1GC and adaptive heap (`ios/App/PinguinEngine.m`)**: switched Minecraft's JVM from default `ParallelGC` with `-Xmx768m` (which caused 245–376 ms stop-the-world pauses in build 255) to G1GC (`-XX:+UseG1GC`, `-XX:MaxGCPauseMillis=15`, `-XX:G1NewSizePercent=20`, `-XX:G1ReservePercent=15`, `-XX:InitiatingHeapOccupancyPercent=45`) with `-Xms512m -Xmx1024m` on devices with at least 6 GiB RAM (`-Xms256m -Xmx768m` otherwise).
- iPhone 16 Pro play session (`build/bench/runs/20261206_0325_b256_stutter_fixes`; Minecraft 1.7.10 + OptiFine at 1748×804 across 30→60 x2, 60 native, 30→120 x4, and 60→120 x2, DualShock 4, `nominal` heat throughout):
  - FEX allocated its full `192 MiB` code buffer at startup (`peak 192 of 272`, `0 refused`, `0` full buffers thrown away, `221 456` fast resumes / `0` trap); `0` play-mode `Play-fg-*.png` dumps; `0` JVM GC stalls (only 4 brief 195–341 ms first-time shader disk-cache misses at `t=118–131 s`).
  - At 60 Hz (`30→60` x2 and `60` native), steady-state windows ran locked at `30.0+30.0` and `60.0` fps with `0` later starts asked, `0` frames `> 25 ms`, and `17–21 ms` longest gap.
  - At 120 Hz (`30→120` x4 and `60→120` x2), the phone held `119.2–120.0` shown fps (`30.0+90.0` and `59.6–59.8 + 59.6–59.8`, `lat=34.3–41.7 ms`, `0` frames `> 25 ms` in steady windows). Note: at 120 Hz (`hold = 8.33 ms`), normal 34–42 ms latency still exceeds `3` holds so `watchQueue:` still ticks every 1.5 s (capped to 3–4 per 5 s).

### Build 255

- Turning made frames off in the HUD menu (Made frames → Off) now paces the game to the rate shown, as in a session started without frame generation. Before, the game kept the rate frame generation gave it (30 for 60 shown with x2), and each of its frames was shown twice. That Off was meant for comparing at the same game rate, and players read it as frame generation stuck at half rate.
  - Choosing a preset again paces the game back to the rate shown divided by the multiplier. Off leaves the multiplier as it was.
  - The session log gives each change, with the rate the game is paced to and why.
  - While made frames are off, each game frame goes to the screen as without frame generation, and KeepUp takes the rate shown as the pace to keep.
  - The bench's Off (each preset and none in turn) still keeps the game at half the screen's rate.
- Input lag, two changes with a switch each in the HUD menu (Performance HUD). Both are on unless switched off, and both are saved for the next sessions.
  - **Low input lag** (`ZINK_DEBUG=rp,flushsync`, read when a game starts): zink flushes and presents on the game's own thread, so the guest's pacing wait (`vk/guest_wsi.c`, `pace`) ends the game's swap, before the game reads input for its next frame.
    - Until now zink presented on its flush thread. The wait there held back the next frame's submission, though the game had already drawn that frame from input read before the wait.
    - Reading the code, the game read input about two game frames before its frame reached the app, against about one game frame of its own CPU time plus the GPU time now. This build measures it; the saving is not measured yet.
  - **Short screen queue**: when 2 or more shown frames wait ahead of the game's frames for 6 of the last 8 game frames, the app asks the game to start one shown frame later (`md_native_delay_pace`, carried in bits 8–23 of the present's answer). The screen shows a waiting frame while the game sleeps longer, and every frame after waits one refresh less.
    - In build 254 a game frame took 51–68 ms from the presenter to the screen with x2 (60 shown, the game at 30). The presenter spent 17–33 ms of each game frame waiting for a drawable.
    - The game's frames come at the screen's pace, so a frame that a late one left waiting never leaves the queue. With the layer's 3 drawables, the queue filled to 2 waiting.
    - A game frame's shown frames ahead are counted from its time to the screen: that time over a shown frame's hold, less the frames shown before it for the same game frame. An arrival just after a refresh counts one more, so the queue settles at 1 or none.
- Measurements for both:
  - The guest's 5 s line (`vulkan: presented`) says which thread is paced and how long it sleeps. It also gives the later starts asked for, and, for each frame, the time from that thread's wake to its next present call, rendering and the app taking it after that call, the app's presenter, and the time from acquiring the image to the app.
  - The app's 5 s report gives the screen queue: game frames by the shown frames ahead of them (0, 1, 2, 3 or more), the later starts asked for, the time from a game frame's arrival to the screen (mean, shortest, longest), and the game frames' interval with its standard deviation.
- iPhone 16 Pro play session (`build/bench/runs/20261206_0305_b255_low_lag_stutters`; Minecraft 1.7.10 + OptiFine + Sildur's Vibrant 2.02 Lite at 1310×602 x2, then shaders off + Made frames → Off at 1748×804 native 60, DualShock 4):
  - Low input lag (`paced on the program's thread`) cut `game frame to screen` to 43.9–54.6 ms in x2 (down from 51–68 ms in build 254) and 24.8–31.4 ms in native 60, in addition to moving pacing ahead of input read.
  - Made frames → Off immediately paced Minecraft to 60.0 native frames/s at 1748×804 (`nominal` heat, 52–69 % GPU busy), and KeepUp lifted AGX from 1961 to 836 µs within 2 s under Sildur's to hold 28.8–30.0 game frames/s (57.8–59.8 shown).
  - DualShock 4 connected cleanly (`init rt=0 lt=0`) with zero stuck clicks across `free <-> captured` layout transitions.
  - Four stutter sources showed up in the log and are fixed in build 256: `FEX code memory: no room for 196608 KiB` forcing two 96 MiB cache flushes (423 ms and 209 ms stalls), 221 false-positive `short screen queue` delays on `waited == 2` frames, 37 play-mode `Play-fg-*.png` dumps (111 PNG encodes), and two Java `ParallelGC` stalls (376 ms and 245 ms).

### Build 254

- KeepUp (`ios/App/KeepUp.h`, `ios/App/KeepUp.m`) holds the clock instead of letting it bounce. In build 253 it took a middle clock level (probe about 834 µs) for the highest and stopped filling there, so the clock fell back within about a second.
  - It no longer sorts the clock into lowest, middle and highest. It learns the levels from its probes (a probe within 7 % of a level joins it) and decides from the probe times and the game's own share of the GPU's time.
  - Pushing: while the game misses its pace (over the last 2 s and over the last second) and its own work keeps the GPU at least 75 % busy, KeepUp fills all it can, at any clock. A faster clock is a probe at least 10 % faster. After 7 s of narrow pieces without one, it uses wide pieces; after 7 s more, it holds instead for 30 s.
  - Holding: while the game keeps its pace, it fills enough to keep the GPU about 92 % busy, as long as the game's own work is at least 74 % of the time and the clock is not at the slowest level seen. The rate follows the gap between that aim and the game's own share, with a slow correction. If the clock falls while holding, the aim goes up 2 points (up to 97 %); if it rises, the aim goes down half a point (down to 86 %).
  - Otherwise it does not fill.
  - `on` is the default; `ab` (60 s filling, 20 s pausing) stays for measurements.
- Session log: each clock level change that shows on two ticks in a row, with what KeepUp was doing (the first 20 in each span). A summary each minute, at each A/B switch and at each stop gives the time spent pushing, holding and not filling. For each clock level it also gives the time spent there, the game frames a second, and the GPU's busy time with and without the fill.
- iPhone 16 Pro play sessions (`build/bench/runs/20261206_play254_keepup`, phone power in `power-play254.csv`; Sildur's Vibrant 2.02 Lite at 1310×602 with FSR 1.0). The player reported about 60 frames/s shown, mostly steady, with x2.
  - Frame generation x2 (60 shown, the game paced to 30): once the world was loaded, the guest presented 27.3–30.0 frames/s, and 29.6–30.0 in most 5 s windows. Phone power was 4.9–5.9 W in most 20 s readings (4.0–8.0 W in all).
    - A game frame took 51–68 ms from the presenter to the screen (one 5 s window at 23 ms). The presenter spent 17–33 ms of each game frame, mostly waiting for a drawable.
    - With made frames off (the game still at 30 in this build): 45–83 ms to the screen.
  - Without frame generation (the game paced to 60): 50–55 frames/s at first, with a clock probe of about 450 µs. When the heat reached `serious`, the clock fell to probes of 714, 834 and 1073 µs within about 3 s, and the game made 34–42 frames/s. KeepUp pushed there without getting a faster clock.
    - Phone power was 10.2–10.6 W in the readings of that minute, and the battery went from 33.9 to 40.2 °C.

### Build 253

- KeepUp (`ios/App/KeepUp.h`, `ios/App/KeepUp.m`) no longer waits for the phone to be warm. Build 252's session fell to the lowest clock at `nominal` heat, so KeepUp never started.
  - It starts when all of these hold for 1 s: the game misses the rate it is paced to by more than 1.5 frames/s, the clock probe shows the lowest or a middle clock, and the GPU is at least 80 % busy. It never starts at `critical` heat.
  - While the game misses its pace below the highest clock, it fills all it can (up to 250 ms a second). If the clock does not rise after 7 s of that, it moves from narrow pieces to wide ones. At a middle clock with the game at its pace, it fills just enough to keep the GPU about 90 % busy. At the highest clock it does not fill.
  - Filling alongside the game's work is now only in the `force` test mode.
  - It no longer stops after 10 s without warmth. It still stops when the game's frames stop for 2 s, at `critical` heat, or after 5 s with the game and app under 50 % of the GPU's time.
  - `ab` (default) fills for 60 s, then pauses for 20 s, in turn. `off` no longer sends clock probes, so it puts nothing on the GPU.
  - Each clock change is logged with the time into the fill or pause, the GPU's busy time with and without the fill, the game frames a second and the heat state.
- The 5 s report says what KeepUp is doing. While it does not fill, it says what it waits for: the game keeping its pace, the clock at its highest, the GPU under 80 % busy, no clock probe yet, the game not paced, `critical` heat, or turned off.
- iPhone 16 Pro play session (`build/bench/runs/20261206_play253_keepup`, about 4 min of play, with phone power in `power-play253.csv`; Sildur's Vibrant 2.02 Lite, the game paced to 30). During it the player changed the render size (1748×804, 1310×602, 874×402) and frame generation (balanced, off, performance).
  - About 20 s into play, at `nominal` heat, the clock fell when the scene got heavier. KeepUp started 1 s later (24 game frames/s, the GPU 89 % busy, probe 1347 µs), and the clock rose within 0.8–1.8 s.
  - A/B, from KeepUp's own summaries:
    - With the fill, over three 60 s periods: 28.1, 28.9 and 28.3 game frames/s. The GPU was 89–92 % busy (82–88 % without the fill), the fill took 1.5–2.7 ms a game frame, and the probe mean was 960–1054 µs.
    - In the pauses: 19.7, 20.2 and 16.0 game frames/s, with the GPU 75–92 % busy and a probe mean of 1318–1885 µs.
  - The clock did not settle. It changed 141 times, a median of 1.0 s apart (59, 28 and 41 times in the three fill periods), mostly between two levels (probe about 834 µs and about 1074 µs).
    - KeepUp counted 834 µs as the highest clock and stopped filling there, but this phone's highest reads 450–520 µs.
    - Without the fill, the GPU was 88–91 % busy and the clock fell back within about 1 s. At 1074 µs the game missed its pace, so KeepUp filled again.
  - Over the 141 changes, the clock rose at a median of 93 % busy (10th to 90th percentile: 90–98 %) and fell at a median of 89 % (84–91 %), at `nominal` and `fair` alike.
  - Changing the render size did not raise the frame rate. At 1748×804, 1310×602 and 874×402 alike, the GPU stayed about 90 % busy. The game made 28–30 frames/s with the fill and about 20 without it (no pause fell in the 874×402 period).
  - Phone power, from every reading (about one every 20 s, each the mean of the 20 s before it):
    - 8.3 W in the 20 s before the drop. That reading mixes the end of the world load with play at the highest clock (30 game frames/s, the GPU 36–61 % busy, `nominal`), so the highest clock's own cost is not known.
    - 6.0–6.5 W in the first fill period (1748×804, frame generation balanced).
    - 4.4–4.8 W in the later fill periods (1310×602 and 874×402), against 3.9 W in the second pause (1310×602).
  - The battery went from 31.1 °C to 35.5 °C during the world load and the 20 s at the highest clock, then from 35.2 °C to 37.5 °C over the fill periods and pauses. The heat state turned `fair` about 38 s after the first fill began and never reached `serious`.
  - There were three short stops during play (0.2–0.4 s) and no freeze of several seconds.

### Build 252

- KeepUp (`ios/App/KeepUp.h`, `ios/App/KeepUp.m`, `ios/App/main.m`, `ios/App/GPUPasses.h`, `ios/App/GPUPasses.m`) keeps the GPU's clock up when the phone is warm.
  - It starts when all of these hold for 1 s: the heat state is `fair` or worse, the game misses the rate it is paced to by more than 1.5 frames/s, the clock probe shows the lowest clock, and the GPU is at least 80 % busy.
  - While running, a thread of its own fills the GPU's idle gaps with small pieces of spin work on a queue of its own. Each piece takes about 250 µs, and at most two are queued.
  - It sends a piece only while none of the app's Metal 3 command buffers and none of the game's Metal 4 commits are in flight. The game's commits are KosmicKrisp's, counted through a hook on `-[MTL4CommandQueue commit:count:options:]`.
  - How much it fills depends on the clock. At the lowest clock it fills every gap. At a middle clock it fills just enough to keep the GPU about 90 % busy. At the highest clock it does not fill.
  - If the clock is still at its lowest after 10 s of filling, it moves to the next way of filling: narrow pieces (one SIMD group) in the gaps, then wide pieces (64 SIMD groups) in the gaps, then narrow pieces alongside the game's work.
  - It never fills if it sees KosmicKrisp's work without seeing its commits, or if a piece fails on the GPU.
  - It stops when the game's frames stop for 2 s, at `critical` heat, after 10 s no longer warm, or after 5 s with the game and app under 50 % of the GPU's time.
- NSUserDefaults `keepGPUUp` sets the mode:
  - `ab` (default): 40 s filling, then 30 s not, in turn from the moment KeepUp starts. Each switch is logged with a summary of the period before: game frames/s, GPU busy with and without the fill, the game's and the fill's GPU ms a game frame, how the clock was spread over lowest, middle and highest, and when it changed.
  - `on` and `off`.
  - `force`: a test mode that fills whenever frames come, 10 s on and 10 s off, using each way of filling in turn.
- The 5 s screen report gains KeepUp's part:
  - the time with nothing in flight per game frame as the CPU sees it, and how often that began;
  - the fewest commands in flight at once, and the Metal 4 commits a second;
  - KeepUp's clock probes: 8192 steps, times 4 on frame generation's scale, with one in eight at the full 32768 steps to check the scale;
  - the fill per game frame;
  - why it did not fill when its thread woke: the game's or the app's work in flight, no budget left, or two pieces already queued.
- GPU busy by part gains `keep`.
- The Zink eager flush is off by default (`ios/App/PinguinEngine.m`): `MD_ZINK_EAGER_FLUSH` is no longer set. Patch 0010 stays in Mesa but does nothing.
- iPhone 16 Pro play session (`build/bench/runs/20261206_play252_keepup`, about 200 s; Sildur's Vibrant 2.02 Lite, Render 50 % at 1310×602, frame generation x2 balanced, the game paced to 30). The heat state stayed `nominal` the whole session, so KeepUp never started.
  - At about 94 s and again at about 145 s, the clock went from its highest to its lowest. Before each drop the scene got heavier: the GPU went from about 53 % to 60–67 % busy at the highest clock (probe 720–760 µs). Within 5 s the probe read 1960–2100 µs, the lowest clock, with the GPU 90–91 % busy and 22–25 game frames/s.
  - After the second drop the game stayed at 20 game frames/s (40 shown) at the lowest clock and 91 % busy, with 41–46 ms of GPU work a game frame (27–30 ms of it the game's).
  - Raising the render size to 1520×698, then 1748×804, moved the probe to a middle clock (1340–1650 µs). The GPU then had more work per frame and stayed 91–92 % busy, so the game stayed at 17–19 frames/s.
  - A few seconds after the first drop, the game itself stopped for about 4 s (Minecraft: "Can't keep up! … Running 4038ms behind"). The cause is not known yet. After that pause the clock was at its highest again (probe 520 µs).
  - KeepUp's counting worked: 59–120 Metal 4 commits a second. While stuck at the lowest clock, nothing was in flight about once a game frame, for 3.0–3.4 ms, against 3.7–4.5 ms of GPU idle time a game frame. Its probes matched frame generation's: about 1950 µs at the lowest clock, 1340 µs at a middle one.

### Build 251

- Removed the GPU clock recovery of builds 247–250 (`ios/App/main.m`): the compute bursts and the 200 ms idle reset, which froze the picture each time it ran.
- GPU idle gaps in the 5 s screen report (`ios/App/main.m`): per game frame, the time the GPU had none of our work to run, split by whose work came after the gap (the game's or the app's own), and the gaps' number and time by length (under 0.5 ms, 0.5–2 ms, 2–20 ms, 20 ms or more). A gap is counted when the span before it leaves the 1 s window.
- Zink eager flush (`tools/mesa/patches/0010-zink-eager-flush-when-idle.patch`, `ios/App/PinguinEngine.m`): at a framebuffer change, once everything the context submitted has finished on the GPU, Zink submits the work recorded so far instead of holding it to the end of the frame. It flushes where Zink's out-of-memory flush does, so no render pass is split. `MD_ZINK_EAGER_FLUSH=ab` turns it on and off every 30 s so one session compares both; each 30 s is logged.
- iPhone 16 Pro results:
  - Vanilla bench (`build/bench/runs/20261205_222822_b251_b251_kk_eager_ab`): no crash. With the eager flush on, 3027–3349 eager flushes per 30 s (about 110 more submits a second); 118–120 fps in both arms, the 120 Hz cap.
  - Sildur's Vibrant 2.02 Lite play session (`build/bench/runs/20261205_2236_b251_sildur_eager_ab`, about 40 s of play; Render 50 %, FSR 1.0, frame generation x2 balanced, 60 Hz). At `nominal` heat, eager flush on: 30 game frames/s, GPU 54–61 % busy, clock probe 720–850 µs. Within 5 s of the heat state turning `fair`, with the eager flush still on, the probe went to 2050–2105 µs, the lowest clock: 23–25 frames/s, GPU 89–91 % busy, 39.2 ms of GPU per game frame (game 24.7, frame generation 6.8, FSR 3.2 + 4.0, copy 0.4). The GPU was idle 4.1 ms per frame, mostly in one gap of about 3.7 ms before the game's work.
  - Earlier sessions at 60 shown frames/s (b242, b244, b249) fell to the lowest clock 5–20 s after `fair` in the same way. Build 243's session (x4, 120 shown frames/s) kept 1070–1300 µs for 4 minutes at `serious`.
  - The eager flush did not keep the clock up and did not remove the gap: with it on, the GPU was still idle about 4 ms a game frame at the lowest clock, and only 1459 of 14751 framebuffer changes found the GPU done. The 30 s A/B did not finish: the drop came in the "on" arm and the session ended 3 s into the next "off" arm, so this session has no "off" measurement at the lowest clock.
  - Clock against GPU busy time in every warm (`fair` or `serious`) 5 s report of the sessions at 60 shown frames/s (b242, b244, b251): at 88–91 % busy the probe showed the lowest clock in 29 of 30 reports; at 92–93 % it showed a middle clock (about 1420 µs) in 3 of 4. Build 243 (x4, 120 shown frames/s) ran at 92–94 % busy and kept a middle clock (1010–1370 µs), with 30 game frames/s from 87 s to 157 s (`fair`, then `serious`); once up, it held that clock even at 79–80 % busy. Build 249's bursts raised the busy time to 91–93 %: the clock rose and fell back, and the bursts themselves took 3–7.5 ms a game frame. When warm, the governor seems to raise the clock only above about 92 % busy, so the gap of about 4 ms a frame keeps it at the lowest clock.

### Builds 247–250

- GPU clock recovery attempts (`ios/App/main.m`):
  - 247–249 sent short compute bursts on a separate queue to push the GPU off its lowest clock. The clock rose for about half a second, then fell back.
  - 250 replaced the bursts with an idle reset: when a game missed its rate while the clock probe showed the lowest clock, the presenter stopped submitting for about 200 ms so the governor would restart. This freezes the picture for 0.2 s each time and is removed in build 251.
- Input (`core/xinput.c`, `include/mdnative.h`, `ios/App/Gamepad.h`, `ios/App/Gamepad.m`, `ios/App/PinguinEngine.m`, `ios/App/main.m`):
  - The pointer-capture probe sends `GrabPointer` and `UngrabPointer` in one write under the connection lock, so the probe's own grab never lasts a round trip.
  - Added `md_native_x11_pointer_buttons` (X11 `QueryPointer` button mask), a stuck-button watchdog, trigger rest calibration (`L2`/`R2`), and touch hooks so the controller never probes while the screen is touched and can release stuck screen buttons.
  - Controller state is released when a session stops and reset when a new X11 session connects.

### Build 246

- Gamepad menu↔game pointer-capture debounce (`ios/App/Gamepad.m`):
  - Lowered `probe_pointer` throttle from `250 ms` to `80 ms` and added a `90 ms` follow-up probe after menu clicks/key releases so games grabbing the pointer on their next frame switch into captured mode before the player jumps (`A`).
  - Required two consecutive ungrabbed probes before leaving captured mode (unless `Esc`/`E`/`Tab` was pressed within `600 ms`), preventing a 1-frame resize/focus flicker from turning jump (`A`) into left-click mid-game.

### Build 245

- Frame Generation pipeline rewrite (`ios/App/FrameGen.h`, `ios/App/FrameGen.m`, `ios/App/main.m`):
  - Replaced the `R16Float` pyramid + 9 separate detail/spread dispatches with a single 5-level `RGBA8Unorm` `(Y, Co, Cg, detail)` FP16 pyramid, adding OOB-masked patch matching, border extrapolation, edge-preserving `compose`, and a full 3×3 `held` check (`still = 0.00` across all presets).
  - Rewrote the 5-parameter perspective camera flow model (`fitCamera`) to a single 32-thread SIMD-group (`8×8 = 64` interior samples in 640 B SRAM, 32 seeds, 3 joint 2D IRLS passes, hardware `simd_sum`/`simd_max`/`simd_min`/`simd_broadcast`, zero `threadgroup_barrier`s).
  - Switched `coarse` to a 13-tap 5×5 checkerboard inside the 9×9 SRAM loop, skipped `wider` when the coarse search stays within reach, trimmed `gflow` taps `11 → 7`, and cut `propagate` to 13-tap (`coarse32`) + 9-tap (`coarse16`).
  - Added decoupled `copyFrame:width:height:in:` (blit only) with lazy pyramid building at the start of `encode:at:in:`, enabled a live GPU `clock probe` every 60 made frames (`< 0.05 %` overhead), and persisted `frameGenerationCheckProbeUs` for the 5 s reports.
- Mesa Zink readback sync fix (`tools/mesa/patches/0009-zink-no-self-sync-before-image-readback.patch`):
  - Fixed `zink_image_map` (`zink_resource.c`) flushing and blocking on `vkWaitSemaphores` before `vkCmdCopyImageToBuffer` even when the unflushed write belonged to the same context's current batch (`!zink_batch_usage_matches(res->obj->bo->writes.u, ctx->bs)`).
- Spatial upscaling, pacing, and input fixes (`ios/App/main.m`, `ios/App/Gamepad.h`, `ios/App/Gamepad.m`, `ios/App/Info.plist`):
  - Optimized `fsrFused` (`Scale: FSR 1.0`) with precomputed EASU directional basis vectors (bit-exact, ~90 fewer FP16 ALU ops/px) and `2×2` pixels/thread (`30×30` output tiles in `32×32` SRAM instead of `14×14`, cutting RCAS halo waste from `30.6 %` to `13.8 %` and threadgroups/barriers 4×).
  - Converted `Scale: Sharp` (`sharpenFragment`) from FP32 to FP16 (`half3`).
  - Added `wait_first` and sub-refresh pacing in `present:` / `presentGenerating:` so targets dividing the panel refresh (e.g. `60` on `120 Hz`) space every frame evenly (`16.7 / 16.7 ms` instead of `8.3 / 25.0 ms`).
  - Fixed stuck mouse buttons on menu↔game transitions and focus loss: skipped `GrabPointer` polling while a mouse button is held in the free layout (X11 implicit button grabs reported `AlreadyGrabbed`), probed immediately on click/menu key release, latched held action buttons across layout switches, cleared `touch_click`/X11 buttons on disconnect and `sceneWillResignActive`, and added `Screen.releaseTouch`.
  - Added `LSSupportsGameMode = true` to `ios/App/Info.plist`.
- iPhone 16 Pro verification (`Minecraft 1.7.10 + OptiFine + Sildur's Vibrant 2.02 Lite`):
  - `FrameGen-check.txt` (`1310×602`, `b241`, `447 µs` clock): **PASSED** all presets; `coarse` dropped **`1.97 ms` (b238) → `0.71 ms` (b241, `-64 %`)**; total back-to-back **`balanced = 1.35 ms`**, **`quality = 1.54 ms`** (`still = 0.00`, `motion -200,8 = 0.10–0.16`, `patch edges = 0.75–0.84` on `b242`). At `1520×698` (`b244`, `708 µs` clock): **PASSED**, `performance = 1.50 ms`, `balanced = 2.01 ms`, `quality = 2.47 ms`.
  - Live `1310×602` gameplay (`b241`): FrameGen `balanced` `1.36–1.60 ms` (`3.56–3.81 ms` e2e, ~2× faster than `b238`'s `6.8 ms`); `copyFrame` `0.18–0.30 ms` (`-65 %`); Zink patch `0009` halved `vkWaitSemaphores` (`2.20 → 1.14–1.24 / frame`) and cut `submits/frame` `7.0 → 6.0`.
  - `FSR 1.0` (`2×2` `30×30`, `b244`): `app's copy` (2× `1966×904` passes) dropped `5.8–7.5 ms → 3.14–3.71 ms` at mid-clock (`-45 %`) and `11.06 ms → 9.22–9.74 ms` at P0 `315 MHz` (`-14 %`).
  - `Scale: Sharp` FP16 (`b244`): `1.40–1.57 ms` at mid-clock and `2.01–2.69 ms` at P0 `315 MHz` (vs `6.09 ms` FP32 on `b236`, **~2.5× faster**), lifting `50 %` at P0 to `55.8–56.8 fps`.

### Build 237

- Live X11/RANDR resize over RFB (`ios/App/RFB.c`, `tests/test_rfb_resize.py`):
  - `handshake` now advertises the RFB `DesktopSize` pseudo-encoding (`-223` / `0xffffff21`) alongside `Raw`, and `rectangles`/`md_rfb_run` reallocate the pixel buffers and request a fresh non-incremental frame on resize (raising the max framebuffer cap to 8 MP to cover native iPad Pro resolutions). Fixes `VNCSConnST: Closing /tmp/screen: Client does not support desktop size changes` when changing Render scale mid-session, which previously dropped touch/click input and exited landscape fullscreen.
- Spatial upscaling (`ios/App/main.m`):
  - Added AMD FidelityFX **FSR 1.0** (`EASU` 12-tap edge-adaptive directional Lanczos2 + `RCAS` 5-tap contrast-adaptive sharpening, FP16) fused into a single compute dispatch (`fsrFused`, 16×16 threadgroup SRAM → 14×14 output tiles: zero intermediate texture and zero DRAM round-trip between EASU and RCAS), selectable live in `Scale` and compatible with Frame Generation.
  - Capped both `MetalFX` and `FSR 1.0` spatial output at **75 %** of display pixels (`1966×904` on iPhone 16 Pro, -44 % pixels written vs native `2622×1206`; the display stretches the remaining 1.33× in hardware).
- iPhone 16 Pro verification (`Minecraft 1.7.10 + OptiFine + Sildur's Vibrant 2.02 Lite`):
  - KosmicKrisp (`b235`, `1310×602` 50 %, FrameGen Off) vs MoltenVK (`b216`, same setup): **47.4–58.0 fps** (`10.5–12.7 ms` GPU/frame, `50–63 %` busy) in `nominal → fair` and **27.2–48.6 fps** (`13.5–18.8 ms` GPU/frame) in `serious`, vs MoltenVK's **16.0–19.6 fps** (`13–51 ms` GPU/frame, `85 %` busy) — **2–3× faster** with clean visuals and `1 515/1 515` objects reclaimed on exit.
  - Live Render scale resize (`874×402 ↔ 1310×602`) verified in landscape without dropping `/tmp/screen` or touch input; `tests/test_rfb_resize.py` passes (2/2).
  - Fused 1-pass compute FSR 1.0 (`b237`) cut `app's copy` (2× upscaled frames per game frame under FrameGen ×2 at `1310×602 → 1966×904`) by **-54 %** vs the initial 2-pass fragment version (`b236`): `15.3–17.2 ms` → **`7.96–8.05 ms`** (`2.0 ms/frame` cool, `4.0 ms/frame` under sustained thermal GPU clock); stayed `heat nominal` (`34.6 °C`, `4.86 W`) for 3+ minutes.

### Build 235

- Single Vulkan driver — MoltenVK removed (`ios/tools/package.py`, `ios/App/PinguinEngine.{h,m}`, `ios/App/main.m`, `vk/host_vk.{h,c}`, `vk/guest_vulkan.c`, `ios/README.md`, removed `ios/licenses/MoltenVK-LICENSE`):
  - KosmicKrisp is now the sole embedded Vulkan driver (`EGL`, `GLESv2`, `vulkan_kosmickrisp`), removing the driver switcher menu, `vulkanDriver` preference, `moltenvk` bench option, `vkGetMTLTextureMVK` fallback, and MoltenVK framework (`Pinguin-0.3.0.ipa` 139.38 MB → 137.83 MB, -1.55 MB).
- KosmicKrisp hot-path optimizations (`tools/kosmickrisp/patches/0011-kk-hotpath-opts.patch`) and log cleanup (`0010-kk-heap-and-disk-cache.patch`):
  - Stripped `@autoreleasepool` from non-allocating Metal 4 hot setters, barriers, copies, draws, and event calls (`bridge/mtl_{bridge,argument_table,encoder,render_state,command_queue}.m`), eliminating 300k–500k `objc_autoreleasePoolPush`/`Pop` pairs/s.
  - Added device-level `MTLDepthStencilState` cache (`kk_device.{h,c}`, `kk_shader.c`) with redundant-bind elision in `kk_cmd_draw.c`.
  - Added redundant-bind / dirty-flag guards in `kk_cmd_bind_root_to_argument_table`, `kk_bind_descriptor_sets`, and `kk_CmdBindVertexBuffers3KHR`.
  - Added clean-state fast paths in `kk_flush_gfx_state`, `kk_CmdDrawIndexed`, and `kk_CmdDrawMultiIndexedEXT` for standard indexed `TRIANGLE_LIST` draws.
  - Batched consecutive non-drawable, non-rerecorded command buffers per `vkQueueSubmit` in `kk_queue_commit_batch` (`kk_queue.c`) with fresh per-commit `MTL4CommitOptions` feedback handlers, cutting Metal 4 commits 3× on Zink (719 → 240 commits/s at 120 fps).
  - Removed temporary `CreateDevice` / `vkAllocMem` diagnostic prints from `0010`.
- Unified Metal 4 + Metal 3 GPU busy accounting (`kk_queue.c`, `vk/host_vk.{h,c}`, `ios/App/main.m`):
  - Exported `kk_pinguin_set_gpu_hook` from KosmicKrisp and wired it via `md_vk_set_gpu_span_callback` into `gpu_record_span` in `ios/App/main.m`.
  - Replaced `gpu_record_span`'s scalar `gpu_last_end` watermark with an exact 64-entry sorted disjoint interval union so overlapping or out-of-order completion callbacks between Metal 3 (`timed_commit`) and Metal 4 (`MTL4CommitFeedback`) never clip spans to zero in the HUD, `screen:`, `Bench.log`, or `report.md`.
- iPhone 16 Pro verification:
  - `vktest` (234): PASS 100 % (1.1 s, native + x86 `vkprobe`, `vulkaninfo`, x86 crash report; Apple A18 Pro GPU, Vulkan 1.4.368, zero MoltenVK).
  - Native Vulkan Godot 4.7.2 (`Upload Labs`, Forward+, 234): steady 30.0 game + 30.0 FrameGen = 60.0 fps, 0 drops > 25 ms, 0 not shown, 1.56–1.84 W steady, unified GPU busy 4.5 ms/frame (2.27 ms game + 1.58 ms FG), driver host CPU 45 ms / 10 s (0.45 % of a core; `vkCmdDrawIndexed` 0.77 µs/draw — 3.4× lighter than MoltenVK).
  - Minecraft 120 Hz profiled (`default+repeat-world+120`, 233/234/235): `vkCmdDrawMultiIndexedEXT` 288–312 ms / 10 s for ~1.03M draws (-15 % vs 232's 331–349 ms), `vkCmdBeginRendering` 52–67 ms (-15 %), Metal 4 commits 240/s (vs 719/s in 232 and 773/s on MoltenVK), total driver host CPU ~360 ms / 10 s (3.6 % of a core — 2.6× lighter than MoltenVK's ~940 ms), steady 120.0 fps (still 0.99 cores), clean exit (170/170 objects reclaimed in 26.9 ms, `tag[100] = 1 MB`); Build 235 span union confirmed 5.3–6.3 ms/frame GPU busy without out-of-order clipping.
  - Minecraft 720p unpaced (`Pinguin Port v1`, `default+reference720+no-pc-sampler`, Build 235, `heat nominal -> fair`): `quay walk` 289.1 fps (2.1 ms GPU), `lookout panorama` 708.6 fps (1.4 ms GPU, peak 708.9 fps at 2 342 submits/s, 3 513 command buffers/s, 220 742 draws/s, `vkCmdDrawMultiIndexedEXT` 0.23 µs/draw), `district flyover` 439.3 fps (1.5 ms GPU), 1 924 MiB RAM, clean exit (195/195 objects reclaimed in 29.0 ms, `tag[100] = 1 MB`).

### Build 232

- KosmicKrisp shader/pipeline caching, memory reduction, and live telemetry (`tools/kosmickrisp/patches/0008-kk-stats-mem-compile-union.patch`, `0009-kk-pipeline-cache.patch`, `0010-kk-heap-and-disk-cache.patch`, `tools/kosmickrisp/build-kosmickrisp.sh`, `vk/host_vk.c`, `ios/App/PinguinEngine.m`):
  - Persistent Metal 4 binary archive cache (`0009`, `src/kosmickrisp/bridge/mtl_compiler.m`): wires `MTL4PipelineDataSetSerializer` (`MTL4PipelineDataSetSerializerConfigurationCaptureBinaries`) and loads persisted `MTL4Archive` chunks from `<NSCachesDirectory>/kosmickrisp-archives/v1-<gpu>-<os>/` (up to 12 chunks). Lock-free archive lookup before compiler invocation, `pthread_rwlock_t` for parallel compiles against debounced 4 s background flushes, sequential atomic chunk files (`.tmp` + `rename()`), and `atexit` flush (`MD_KK_NO_ARCHIVE=1` disables it).
  - Mesa disk shader cache enabled (`-Dshader-cache=enabled` in `build-kosmickrisp.sh`, `0010`): sets `MESA_SHADER_CACHE_DIR` to `<NSCachesDirectory>/kosmickrisp-mesa-cache` in `mtl_device.m` when unset and wires `pdev->vk.disk_cache = disk_cache_create(...)` in `kk_physical_device.c` so SPIR-V → NIR → MSL translation is skipped on warm runs.
  - Permanent scratch heap cut from 128 MiB to 8 MiB (`0010`, `kk_cmd_draw.c`, `KK_HEAP_SIZE_MB` overrides in `[2..256]`): removes ~120 MiB of permanently allocated GPU memory previously triggered by menu triangle-fan unrolls and left idle in gameplay.
  - Extended `kk_pinguin_stats` to 32 counters (`0008`, `vk/host_vk.c`, `ios/App/PinguinEngine.m` buffer 1024 → 1536 bytes): unioned overlapping `[gpu_start, gpu_end]` commit spans for `GPU busy`, live gauges for `MTLDevice.currentAllocatedSize`, BO bytes/counts by category (`dev`, `cmd`, `desc`, `heap`), live `MTL4CommandAllocator`s, and per-stage shader compile breakdown (`vkcache`, `archive`, `nir`, `mtllib`, `pso`).
  - Investigated the earlier "+400 MB `tag[100]`" discrepancy against MoltenVK: `kk_bo_map_placed` uses `mach_vm_remap(..., copy=false)` to alias pages, which `vm_region_recurse_64` counts twice in Pinguin's virtual breakdown; real Jetsam `phys_footprint` is within +6–8 MB of MoltenVK on both Godot and Minecraft.
- iPhone 16 Pro, native Vulkan Godot 4.7.2 (`Upload Labs`, Forward+), KosmicKrisp 232 warm (`b232_godot_kk_2`) vs KosmicKrisp 230 cold (`b230_godot_kk`) and MoltenVK 230 (`b230_godot_mvk`):
  - `vkCreateComputePipelines` (190×): 43 ms total (longest 1 ms) vs 110 621 ms cold on 230 and 375 ms (longest 13 ms) on MoltenVK — 8.7× faster than MoltenVK and 2 572× faster than cold 230.
  - Warm cache stats: 0 cold compiles in the first 10 s (206 Mesa `vkcache` hits, 213 Metal 4 `archive` hits, `nir 0 ms`, `mtllib 18 ms`, `pso 24 ms`, 0 disk writes); first frame at 6.9 s and first present batch at 11.9 s (MoltenVK: 6.7 s / 11.7 s; cold 230: 29.9 s / 34.9 s).
  - Real Jetsam RAM (`phys_footprint` peak / Jetsam free): 1 681 MB / 4 462 MB vs MoltenVK 1 675 MB / 4 468 MB (+6 MB). Power 1.84 W vs 1.66 W (0 % battery delta on both).
- iPhone 16 Pro, same-temperature Minecraft bench (`default+repeat-world+120`, profiled), KosmicKrisp 232 (30.29 °C) vs KosmicKrisp 230 (29.39 °C) and MoltenVK 230 (30.19 °C):
  - FPS avg 117.8 (Vulkan log 104.7, median 120.0) vs MoltenVK 118.1 (102.7, 120.0); 1 % low 42.28 fps (+36 % from 230's 30.99, vs MoltenVK 45.80); 0.1 % low 13.53 fps (230: 9.60, MoltenVK: 15.51).
  - Frametime p99 8.34 ms (down from 230's 16.67 ms, matching MoltenVK's 8.34 ms); frametime max 150.0 ms (MoltenVK 250.0 ms); menu → world 15.10 s (MoltenVK 16.70 s); second walk longest wait 17 ms (MoltenVK 26 ms), CPU 1.12 cores (MoltenVK 1.18).
  - Real Jetsam RAM (`phys_footprint` avg / peak / Jetsam free): 1 898.5 MB / 2 076 MB / 4 067 MB (-167 MB peak vs 230's 2 243 MB; within +8 MB of MoltenVK's 1 878.6 MB / 2 068 MB / 4 075 MB).
  - Unioned GPU busy at 120 fps: 641–703 ms/s (5.35–5.86 ms/frame, matching MoltenVK's 5.0–6.4 ms/frame). Power (first 232 Minecraft run, also writing 3 pipeline archives): in-game (30 s+) 6.59 W vs MoltenVK 6.43 W, steady pass 2 (110 s+) 5.39 W vs 5.33 W. Clean exit: 168/168 objects reclaimed in 23.5 ms, post-exit `tag[100] = 1 MB`.

### Build 230

- Zink on KosmicKrisp parity with MoltenVK (`vk/guest_vulkan.c`, `selftest/vkprobe.c`, `tools/mesa/patches/0008-zink-kosmickrisp-no-triangle-fans.patch`, `ios/App/PinguinEngine.m`):
  - Descriptor pools are now used by default on KosmicKrisp under Zink as on MoltenVK (`MD_ZINK_PUSH_DESCRIPTORS=1` overrides either driver), eliminating ~100 000 push descriptors/s and their per-draw `kk_upload_descriptor_root` traffic.
  - `robustBufferAccess2` is disabled for Zink on KosmicKrisp as on MoltenVK (removes unnecessary bounds-check lowering and `requires_unroll_robustness`).
  - `VK_EXT_host_image_copy` and `VK_EXT_attachment_feedback_loop_{layout,dynamic_state}` are hidden from Zink on KosmicKrisp so Zink stops setting `VK_IMAGE_USAGE_HOST_TRANSFER_BIT` and `VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT` on every color and depth attachment, restoring Apple GPU lossless framebuffer compression (`allowGPUOptimizedContents = YES` in `kk_image_layout_can_optimize`).
  - Zink patch `0008` sets `screen->have_triangle_fans = false` on `VK_DRIVER_ID_MESA_KOSMICKRISP`, letting `u_primconvert` convert `GL_TRIANGLE_FAN` on the CPU instead of breaking Metal render passes with compute unrolls.
  - Raised the Vulkan per-second log buffer in `ios/App/PinguinEngine.m` from 600 to 1024 bytes so the trailing `kosmickrisp: ... GPU busy X ms` counters are no longer silently truncated at high draw rates (`host_vk.c` requires `n + 300 < cap`).
  - Updated `selftest/vkprobe.c` for the new Zink/KosmicKrisp expectations; verified full `vktest-kk` pass on iPhone 16 Pro (native + x86 `vkprobe`, `vulkaninfo`, crash test).
- iPhone 16 Pro, same-temperature Minecraft bench (`default+repeat-world+120+{kosmickrisp,moltenvk}`, profiled), KosmicKrisp 230 (29.39 °C) against KosmicKrisp 229 (29.69 °C) and MoltenVK 230 (30.19 °C):
  - KosmicKrisp 230 vs 229: full-run hardware power 5.76 W vs 6.95 W (-17.1 %), 49.5 mJ/frame vs 59.5 mJ/frame, 20.2 vs 16.8 fps/W; in-game power (30 s–end) 6.41 W vs 7.41 W; steady-state pass 2 (110 s–end, locked 120 fps) 5.24 W vs 6.25 W; peak temp 34.69 °C vs 36.39 °C; first OS thermal throttle 141.9 s vs 86.2 s; steady-state walk CPU 1.06 vs 1.23 cores.
  - KosmicKrisp 230 vs MoltenVK 230 (matched temp): in-game power 6.41 W vs 6.43 W, steady-state pass 2 5.24 W vs 5.33 W (second walk 5.03 W vs 5.50 W, CPU 1.06 vs 1.18 cores), first OS throttle 141.9 s vs 106.1 s, peak temp 34.69 °C vs 35.50 °C (note: `bench_suite.py`'s full-run average reported 5.76 W vs 5.52 W only because MoltenVK's first 20 s hardware power bucket captured 19 s of pre-launch idle at 1.18 W).
  - Counters in gameplay: `push descriptors 0`, `unrolled fan/index/robust/restart/flat 0`, `vertex as compute 0`, `render pass breaks 0`, `render encoders 359` for `359 render passes` (1:1). Menu/loading still triggers 5–108 internal triangle-fan unrolls/s (which also triggers `kk_cmd_draw.c`'s permanent 128 MiB `dev->heap` allocation).
  - Remaining gaps vs MoltenVK 230: 1 % low 31.0 vs 45.8 fps (pass 1 stutters; pass 2 steady is 119.7/119.8 vs 120.0/119.7 fps), and RAM 2006 MB avg / 2243 MB peak (`tag[100]=671 MB`) vs 1879 MB avg / 2068 MB peak (`tag[100]=234 MB`).

### Build 229

- Zink (`tools/mesa/patches/0007-zink-kosmickrisp-first-provoking-vertex.patch`): on KosmicKrisp, draws use the first vertex as the provoking vertex, also when GL asks for the last one. Metal takes flat inputs from the first vertex only, and KosmicKrisp gave the last one by rewriting the indices in a compute pass that ended the render pass around the draw (228: 1 300-5 700 draws a second). MoltenVK behaves the same in effect: it applies the last vertex only when it converts triangle fans. Flat-shaded faces whose vertices carry different values can therefore take another vertex's value, as with MoltenVK. Exact handling for converted quads would need changes in Mesa's display lists, `u_vbuf`, `u_primconvert` and Zink: KosmicKrisp lacks `extendedDynamicState3PolygonMode`, so Zink bakes the provoking vertex into its pipelines.
- iPhone 16 Pro, Minecraft bench (`default+repeat-world+120+kosmickrisp`, profiled), against 228 and MoltenVK (225):
  - 116.8 fps (228: 41.4, MoltenVK: 118.0), median 120 as with MoltenVK. 1 % low 33.0 (MoltenVK 44.7), frametime p99 16.7 ms (MoltenVK 8.3 ms), 60 frames over 16.7 ms (MoltenVK 39, 228: 3 466).
  - No flat-shading unroll any more. About 120 triangle-fan draws a second are still unrolled, each ending the render pass (228: 1 300-5 700 a second).
  - 59.5 mJ a frame against 52.5 with MoltenVK (6.95 W against 6.20 W; the MoltenVK run started 2.2 °C warmer). Menu to world 16.8 s (MoltenVK 14.5 s).
  - The picture is right (screenshots during the run).

### Build 228

- Fixed the scrambled picture with our KosmicKrisp in 227. Pinguin wrapped the swapchain image's heap slice (`vkGetMemoryMetalHandleEXT`) in a new `MTLTexture` with a descriptor it guessed (`make_metal_heap_texture`, `ios/App/PinguinEngine.m`). KosmicKrisp chooses the GPU-optimized layout and the usage with its own rules (`kk_image_layout_can_optimize`), so the new texture read the pixels in the wrong layout. KosmicKrisp patch `0007` exports `kk_pinguin_image_texture`, the image's own texture, which `vk/host_vk.c` uses as it uses MoltenVK's `vkGetMTLTextureMVK`. The heap path stays for other drivers.
- iPhone 16 Pro, Minecraft bench (`default+repeat-world+120+kosmickrisp`, profiled): the picture is right (screenshots during the run). 41.4 fps (227: 42.0, UTM's KosmicKrisp in 225: 42.9, MoltenVK: 118), 1 % low 16.7. Flat shading with the last vertex provoking still unrolls 1 300-5 700 draws a second, each ending the render pass.

### Build 227

- Zink (`tools/mesa/patches/0006-zink-kosmickrisp-quads-without-geometry-shader.patch`): on KosmicKrisp (`VK_DRIVER_ID_MESA_KOSMICKRISP`), `GL_QUADS` is no longer drawn through Zink's quads geometry shader. `u_primconvert` turns quads into triangles on the CPU, as without geometry shaders (MoltenVK). KosmicKrisp runs geometry shaders as compute, which ended the Metal render pass around every quads draw (build 226: 9 600 of 12 100 draws a second).
- Our KosmicKrisp build (`tools/kosmickrisp/build-kosmickrisp.sh`) now uses `-Dplatforms=macos`. With no platform, `VK_USE_PLATFORM_METAL_EXT` was not defined, so `vkGetMemoryMetalHandleEXT` was not built. Pinguin then had no zero-copy Metal texture for the swapchain and presented through X11 readback (build 226: 4 frames a second shown, waits of up to 1.6 s). The Meson options are also written into the cross file, so changing them sets the build up again. Patch `0001` leaves out `CAMetalLayer.displaySyncEnabled` on iOS, which does not have it. The build runs 6 compile jobs by default (`JOBS`).
- iPhone 16 Pro, Minecraft bench (`default+repeat-world+120+kosmickrisp`, profiled), compared with UTM's KosmicKrisp in 225:
  - Presentation is zero-copy again ("to show"), presenter-to-screen latency 21 ms as in 225 (31 ms in 226). But the screen showed scrambled blocks: the texture Pinguin made on the image's heap slice did not match KosmicKrisp's own descriptor (fixed in 228).
  - No vertex stage runs as compute any more (226: up to 9 600 draws a second).
  - Same speed as 225: 42.0 fps against 42.9, 1 % low 13.5 against 18.5.
  - Render pass breaks moved to flat shading: 1 400-5 500 draws a second are now unrolled because the last vertex is provoking (GL's default) and the fragment shader has flat inputs (`requires_unroll_flatshade`, `kk_cmd_draw.c`). In 226 the quads geometry shader handled that. Each unroll still ends the render pass.

### Build 226

- Our own build of Mesa's KosmicKrisp instead of UTM's (`tools/kosmickrisp/`): Mesa main `14a8017` (2026-12-05), Linux precompile tools in Docker (Debian trixie, LLVM 19), the driver cross-compiled for arm64 iOS 26 with the iOS 27 SDK. `package.py` embeds it when `$MD_NATIVE_CACHE/kosmickrisp/vulkan_kosmickrisp.framework` exists (`PINGUIN_UTM_KOSMICKRISP=1` takes UTM's). No zstd dependency.
- Patches (`tools/kosmickrisp/patches/`):
  - `0001` iOS: the single GPU from `MTLCreateSystemDefaultDevice` (no `MTLCopyAllDevices`), `vm_remap`/`vm_map`/`vm_deallocate` for the missing `mach_vm.h`.
  - `0002` counters read by Pinguin (`kk_pinguin_stats`): draws, draws unrolled by reason, vertex stages run as compute, render passes broken for compute, render encoders, commits, GPU time of the commits, re-recorded command buffers. They end the `vulkan per second` line (`vk/host_vk.c`).
  - `0003` a command buffer keeps its `MTL4CommandAllocator` until it is reset or destroyed, then resets it (before, allocators went back to the pool at end of recording and were never reset).
  - `0004` the residency set is committed only after allocations were added or removed, not at every submit.
  - `0005` no heap allocation per `vkCmdDrawMulti*EXT` call for up to 16 draws.
  - `0006` a push descriptor set uploads its layout's size, not 2 KiB.
- iPhone 16 Pro, Minecraft bench (`default+repeat-world+120+kosmickrisp`, profiled): much slower than UTM's KosmicKrisp in 225 (11-28 fps drawn against 43, and about 1 frame a second displayed in the still scenes; the bench did not finish its frame record). The counters show why KosmicKrisp is slow for Minecraft:
  - Almost every draw runs its vertex stage as compute and breaks the render pass: about 8 500 of 8 800 draws a second in the world. Zink hands `GL_QUADS` to drivers with geometry shaders and triangle fans as quads with a generated geometry shader (`zink_screen.c`, `supported_prim_modes`). KosmicKrisp runs geometry shaders as compute, ending and restarting the Metal render pass around each draw. Without geometry shaders (MoltenVK) Zink turns quads into triangles on the CPU.
  - KosmicKrisp's GPU time is 0.7 s a second (64 ms a frame at 11 fps).
  - Unrolled draws are few: triangle fans 0-71 a second, flat shading with the last vertex provoking 43-160 a second.

### Build 225

- Fewer words added by the ARM64 translator (`core/translate.c`, `core/a64.c`, `core/entry_darwin.S`, `core/entry_linux.S`):
  - Every way into a block now holds the context in x16 (`md_enter`, the lookups, chains). The prologue is one `ldp x16, x17, [x16, #CTX_X16]` instead of two words.
  - Fast check entry: a register the block writes before reading it is free on entry (`a64_reads_writes`). The block's check entry then loads the exit request into it and branches to the body: 4 words instead of 16 with a spill and reload. Retiring a block and forwarding to its newer translation also patch the check entry. On 73 % of blocks in the Minecraft bench (110 000 of 150 000). `MD_NATIVE_FAST_CHECKS=0` turns it off.
  - Addresses within 4 GiB (ADR, ADRP, literal loads, the return address of BL and BLR) are made with `adrp` (and `add`, or the load's own offset) instead of up to four `movz`/`movk`. In the bench, 50 000 near and 22 000 far. `MD_NATIVE_FAR_ADDRESSES=1` turns it off.
  - Fixed: a literal load into xzr was translated to `ldr xzr, [sp]` (a read at the wrong address). It now loads through a scratch register.
- Profiler (`core/profile.c`, `core/syscall.c`): the words added by the translator are split by kind (check entries, prologues, exit stubs, returns, indirect jumps, calls, branches, x18, addresses, tpidr, syscalls). A thread is profiled from 5 % of a core instead of 25 %, so Mesa's own threads (5-15 % each) are seen.
- Bench option `moltenvk` (`ios/App/main.m`, `ios/App/PinguinEngine.{h,m}`) forces MoltenVK for one bench, as `kosmickrisp` forces KosmicKrisp. The `vulkanDriver` preference override did not reach the app.
- PC: unit tests in all modes (both optimizations on and off), Java under FEX 3 min right, native suite 47 of 47.
- iPhone 16 Pro, Minecraft bench (`default+repeat-world+120`, profiled), against 224:
  - KosmicKrisp: average 42.9 fps vs 41.9, 1 % low 18.5 vs 13.6, longest frame 192 ms vs 442 ms, guest CPU 134 % vs 143 % of a core, energy per frame 148 mJ vs 160 mJ. 225 started 1.6 °C cooler (30.3 °C vs 31.9 °C).
  - Added words stay 66-85 % of the samples in translated code. The largest kind is "prologues" (14-61 %), which also counts the word every chain lands on, so it is mostly the cost of entering a block. Then branches (3-39 %), check entries (3-20 %), x18 (1-15 %), returns (3-12 %).
- MoltenVK against KosmicKrisp, both on 225: 118 fps vs 42.9 (frames every 8.3 ms vs 25 ms), RAM 1.9 GB vs 2.8 GB, energy per frame 53 mJ vs 148 mJ. Under MoltenVK the game holds the 120 Hz cap with the GPU 42-74 % busy. Translated Linux libraries, mostly libgallium (Mesa/Zink), take about 0.1-0.25 of a core of 1.0-1.9. So Mesa is not worth porting to native Mach-O for now (the masterplan's 20 % threshold on a CPU-bound game is not reached).

### Build 224

- FEX no longer holds its code invalidation lock while it compiles (`tools/fex/build-fex.sh`, fork commit `4890e7d0e`). Before, a write to x86 code (a write fault on a protected code page) waited for every compile in flight. Decoding and ARM64 code generation now run without the lock. A block is committed only if no invalidation recorded since its entry page was protected overlaps its pages; otherwise it is compiled again, with the lock held after three tries. `fork()` waits for compiles in flight.
  - The patch did not compile as handed over: `HasOverlappingInvalidation` took a vector, but `CodePages` is a set. It also read the invalidation epoch again after protecting further pages. A write to the entry page in between was then missed and left that page unprotected, so the block could keep stale code. Both were fixed before the build.
  - PC: Java stress at 16 KiB pages under Pinguin with Java's default settings (Minecraft's since `299a833`): 6 of 6 right, no hang, no wrong result.
  - iPhone 16 Pro, Minecraft bench (`default+repeat-world+120`, KosmicKrisp), against 223:
    - FEX compile share 8.0 % vs 7.6 %, code invalidations 57 vs 57.
    - Longest present wait 1143 ms vs 1709 ms; longest wait in the first still 38 ms vs 313 ms.
    - FPS 42.2 vs 43.7, lower in the second half. 224 started 4.2 °C warmer (31.5 °C vs 27.3 °C) and the OS throttled it from 70 s instead of 167 s, so the thermal and power figures do not compare.

### Build 223

- Optional KosmicKrisp Vulkan 1.4 Metal ICD alongside MoltenVK (`ios/tools/package.py`, `vk/host_vk.{h,c}`, `vk/guest_vulkan.c`, `ios/App/PinguinEngine.{h,m}`, `ios/App/main.m`).
  - Embeds `vulkan_kosmickrisp.framework` (Mesa's Vulkan 1.4.363 Metal ICD) and its `zstd.1.framework` dependency from the UTM cache.
  - `vk/host_vk.c` supports Vulkan ICD loading (`vk_icdNegotiateLoaderICDInterfaceVersion` v5, `vk_icdGetInstanceProcAddr`, post-instance/post-device function table resolution, and safe driver reload across sessions), plus universal zero-copy Metal presentation via `VK_EXT_external_memory_metal` (`vkGetMemoryMetalHandleEXT` aliasing the placement `MTLHeap` with `kk_image_layout_init`-matched descriptor) and `VK_EXT_metal_objects` (`vkExportMetalObjectsEXT`), alongside MoltenVK's `vkGetMTLTextureMVK`. Also ensures Vulkan exit lifetime reaping registers for ICDs whose `vkGetDeviceProcAddr` is resolved after `vkCreateInstance`, and releases cached `MTLTexture` handles on `vkDestroyImage` and device teardown.
  - `vk/guest_vulkan.c` bypasses MoltenVK-only workarounds when `MD_VK_DRIVER=kosmickrisp` (re-enabling `robustBufferAccess2`, `VK_EXT_host_image_copy`, and push descriptors, and skipping SPIR-V input-location merging), and always exposes guest-implemented loader entry points (`vkGetInstanceProcAddr`, `vkGetDeviceProcAddr`, `vkEnumerate{Instance,Device}LayerProperties`) even when the host is a raw Vulkan ICD. `selftest/vkprobe.c` validates driver-appropriate Zink features.
  - Test app Settings (`Scale` menu) and `BenchPlan.txt` (`kosmickrisp` option) allow switching between MoltenVK (default) and KosmicKrisp cleanly between sessions, with automatic fallback to MoltenVK if KosmicKrisp fails to load.
- Live window resize support for guest ANGLE/EGL window surfaces (`gl/guest_egl.c`, `gl/gen.py`, `gl/generated/egl_stubs.S`): returns opaque wrapper handles from `eglCreateWindowSurface` / `eglCreatePlatformWindowSurface*`, unwraps surfaces in `eglMakeCurrent`, `eglGetCurrentSurface`, `eglQuerySurface`, `eglSurfaceAttrib`, `eglCopyBuffers`, `eglBindTexImage`, `eglReleaseTexImage`, and `eglDestroySurface`, recreates the host pbuffer and `XImage` (freeing the old `XImage`/GC cleanly via `XDestroyImage`/`XFreeGC`) when `XGetGeometry` changes, and rebinds the current context so apps like `es2gears_x11` fill the full window after `matchbox` maximizes or RANDR resizes it.

### Build 222

- Live X11 screen resizing via RANDR (`md_native_x11_resize` in `include/mdnative.h`, `core/xinput.c`) and Vulkan swapchain resize handling (`vk/guest_wsi.c`, `vk/host_vk.c`).
  - `md_native_x11_input_open` negotiates RANDR 1.5; `md_native_x11_resize(width, height)` creates/attaches the requested mode on the primary output, shrinks/grows the X screen (`RRSetScreenSize`), and re-enables the CRTC. Tested on PC against the bundled `Xtigervnc` inside Pinguin (`1280x720 -> 800x450 -> 1920x1080 -> 1280x720`, all 0).
  - `host_present` sets bit 31 on the next return when a host resize occurs; `vk/guest_wsi.c` watches window geometry immediately (plus every 16 acquires for guest-initiated resizes) and returns `VK_ERROR_OUT_OF_DATE_KHR` from `vkAcquireNextImageKHR` when the window size changes, draining any queued `oldSwapchain` shower frames during `vkCreateSwapchainKHR`.
  - Test app HUD (`ios/App/main.m`): adds a live Render submenu and applies Render scale changes immediately during a running session via `md_native_x11_resize`.

### Build 221

- Full guest CPU + GPU pause when the app leaves the foreground (`md_native_set_paused` in `include/mdnative.h`, `core/procs.c`, `core/dispatch.c`, `vk/host_vk.c`, `ios/App/main.m`).
  - Before, backgrounding paused only Vulkan queue submissions (`md_native_set_gpu_paused`), while guest CPU threads kept running until iOS terminated the app for background CPU use (>80% over 60 s).
  - Guest threads now park cleanly at safe points (`md_run_thread` and wait slices via `md_proc_park`, holding no host locks), with `md_jit_kick_request` pulling threads out of native FEX code and `md_proc_deadlock_check` suppressed while paused. `SIGKILL` / process exit wakes parked threads so stopping a session never deadlocks.
  - PC check (`MD_TEST_PAUSE`): a busy-looping guest dropped to ~100 µs CPU over 600 ms paused (0.02%), resumed cleanly, and exited 137 when killed while paused.
- Per-thread JIT resume trampolines eliminate the intentional fault on `md_native_resume` (`core/jitpool.c`, `core/entry_darwin.S`, `core/entry_linux.S`, `core/dispatch.c`, `host/host_{darwin,linux}.c`).
  - Before, every exact re-entry into FEX's native code (after a fault, signal or kick) raised a second host exception at `md_native_resume_trap` to reload `x0-x30`, `sp`, `nzcv` and `pc`.
  - Dedicated 64 KiB trampoline chunks inside the existing JIT pool (spaced by 128 MiB + 1 chunk so two 128 MiB FEX buffers still fit contiguously while covering 100% of the 272 MiB pool within a direct branch's ±128 MiB reach) give each thread a 64-byte slot (`ldr x1, [x0, #8]; ldr x0, [x0, #0]; b target`). `md_host_kick` skips threads inside the 3-instruction trampoline; the trap path remains as a fallback.
  - `md_jit_report` splits resumes into fast vs trap counts.
  - PC check (`nativejit`, 272 MiB dual-mapped pool): 1010/1010 resumes fast (0 trap), all register, vector, flag, fault, signal and exit checks pass.

### Build 220

- Frame generation follows faster motion, and shows the game's frame where it cannot. The 219 run on the iPad (x2, the game at 30 frames a second) tore whenever the user moved fast. Build 219's search reached 128 px between two game frames (64 each way from the frame halfway), and a fast turn at 30 frames a second goes past that.
- Wide search (`ios/App/FrameGen.m`): a fifth luma level at a thirty-second of the size is searched first, every motion up to 256 px. The sixteenth's search then also tries that answer and the 3x3 around it, 16 px apart (one pixel at that size), so motion up to 288 px can be found. A motion past 219's reach pays a fixed cost (`FarCost`, 0.015 of mean luma difference), so it wins only where it matches clearly better. Without that cost the wide answer punched holes into a cloud in one of the iPad's frames.
- Hold: a made frame whose mean match along the motion found is worse than 0.026 is the later game frame, as a cut already was (`HoldCost`). That gives a short stop instead of a scrambled picture.
- Measured on a PC port of the shaders, which matches the iPad's made frames to 1-2.5 levels of 255:
  - A picture shifted 180 px: error 16.2 against 219's 21.9 (repeating the frame: 27.5).
  - Shifted 260 px: 7.9 against 24.4.
  - Shifts of 60 and 120 px: unchanged.
  - Shifts of 300 px and more match at 0.029-0.037 and are held. The six made frames saved on the iPad match at 0.018 or better and are not held.
  - On those six, 220 changes 0.7% of one frame's pixels (the cloud) and 6% of the near block's frame. The near block (build 219's worst frame) is as torn as before: its motion is parallax a single motion per cell cannot follow, and its match (0.018) is no worse than good frames'.
- Not in 220: a per-pixel fallback where the match is bad. A wrong motion still matches locally, so the per-cell match does not single it out. A test on cells whose motion disagrees with their neighbours' also flagged correct frames.
- HUD menu, Made frames: "Wide search" and "Hold when lost" come first, on by default (NSUserDefaults `frameGenerationWide`, `frameGenerationHold`). They take effect at the next made frame and for the next sessions. A change goes to the session log, and the session's first line gives both.
- Saved made frames are now the worst, not the first: up to the usual count, one at most every half second and only with motion of 3 px or more. A new one replaces the best-matched saved one when it matches worse. Each save logs its match, mean and largest motion, the share of coarse cells at 128 px or more, and whether it was held, wide and hold.
- Each 5 s frame generation report adds how many frames were held, the largest motion and the share of coarse cells that moved 128 px or more.
- The generator's check adds two tests that move the picture 200 px, past 219's reach. Without the wide search the result is reported only; with it, it is judged. The check also runs by itself, aside on its own GPU queue, at the first launch of each build that has no test to run, on the newest saved game frame at the play size (or device.py's `fgcheck`). Its result goes to the log and to `FrameGen-check.txt`.
- The wide search's GPU cost is not yet measured on a device; the check's timings will show it.
- Installed on the iPad (from 219) and the iPhone (from 218) on 2026-12-03; not yet run on either.

### Build 219

- Frame generation now works on every screen, not only on screens of 120 Hz or more. On a 60 Hz screen, such as the A16 iPad's:
  - x2 has the game draw 30 frames a second and the app make the other 30.
  - x3 and x4 draw 20 and 15.
  - The only limit left keeps the game at 10 frames a second or more (`PinguinFactor`).
- The 120 Hz rule dated from build 199, when the goal was a game at 60 under generation; nothing in the presenter depended on it. Its pacing counts refreshes at the rate the screen gives.
- Code: `PinguinFrameGeneration` (`ios/App/PinguinEngine.m`) no longer checks the screen's rate, and the Frame gen menu no longer greys out its multipliers and presets below 120 Hz (`ios/App/main.m`). On the iPhone nothing changes.
- First run on the iPad, 2026-12-03 (A16, Minecraft with OptiFine and Sildur's Vibrant Lite, Render 50% = 1180x820, x2 performance), about 4 minutes, heat nominal throughout:
  - Title screen: 30 game + 30 made = 60 shown, steady.
  - In the world:
    - The game drew 30 in light views and 22-28 in heavier ones, as the chunks loaded (400 to 2,400 draws a frame). That showed 44-60 a second.
    - The game's own passes took 27-33 ms a frame, against 33.3 for 30.
    - Made frames cost 1.6-3.3 ms each.
  - The largest passes in a heavy view (188 s):
    - Sildur's full-screen deferred pass: 14.9 ms of fragment work.
    - The shadow pass: 5.7 ms of vertex work, 899 draws, 2.0M vertices.
    - Terrain: 4.7 ms of vertex work.
  - In the six saved made frames, the worst fault is a dirt block right in front of the camera, seen from above in one game frame and from the side in the next: the made frame tore its top into the sky. The left edge and the distant scene barely change and the hotbar holds 10 dirt in both, so no block was placed; most likely the camera moved down beside it. (An earlier version of this entry called it a fast turn past the block.) At 30 game frames a second the motion between two frames is twice the iPhone's.
  - The user saw the picture tear whenever they moved fast. None of that was saved: the dumps are the first moving frames of a session.

### Build 218

- The camera turn (215's test) is removed: the 217 test showed no visible difference with it. `ios/App/FrameGen.m` and `FrameGen.h` are back to build 214's exactly (the shaders `FrameGenSource` were never changed by it), the HUD item and the turn's log lines are gone, and a saved `frameGenerationTurn` is no longer read.
- The game's passes now carry their draws (`ios/App/GPUPasses.m`). This tells apart a pass that costs because it has many draws from one that costs because of its geometry or its pixels.
  - The draw calls MoltenVK makes (the 8 `drawPrimitives`/`drawIndexedPrimitives` variants in its binary) are hooked on the class of the game's first render encoder. The hooks go in when the first game pass is recorded and stay until the app quits. A bench without `passes` in a freshly opened app never has them; after a play session they are there but count nothing, each draw then costing one check. Each hook counts the draw when its encoder is the game's pass that this thread is encoding, then calls the driver's own. A draw the driver makes from inside another is counted once.
  - Per kind of pass, per game frame: draws, vertices (index or vertex count times instances; indirect draws are counted apart because their counts are on the GPU), and passes that drew nothing. Timed, there is also the time per draw.
  - Render passes are ranked by vertex + fragment time, and their span is no longer shown. In 217 the span also took in the other passes the GPU ran at the same time, while vertex + fragment added up to the command buffers' own time.
  - Refused timestamps are counted by kind and by reason: none read, outside the command buffer's time, or ending before they start. A render pass that drew nothing is counted apart, since it has no vertex or fragment work to time. In 217, about 13 passes a game frame were refused under a single count.
- A bench profile can ask for the passes with `passes` (for example `default+repeat-world+120+no-pc-sampler+passes`). Its numbers then carry the hooks' cost, so it is not for comparing frame rates.
- Not changed:
  - Frame generation's own cost. In the 216 logs the game ran at 16 to 19.6 frames a second with it Off and 15 to 20 with x2 or x3: no difference that can be told apart, with the heat not held the same. The report's 2 to 6 ms of GPU for the made frames is probably time shared with the game's own work (an inference, not measured). Its check measured a made frame at 1.84 (performance) to 3.22 ms (quality) back to back at 1966x904; scaled to the play size's pixels (1310x602, 44% of them) that is about 0.8 to 1.4 ms.
  - OptiFine E7 reads the depth at the centre of the screen back to the CPU every frame, because its shader scan ignores the preprocessor. That is the game's own GL call, so the engine cannot remove it without breaking what GL promises. Its cost is small next to the GPU limit.
- Installed on the iPhone; not yet run there (a short bench with `passes` is next). The draw hooks did run on the iPad under build 219, which has the same `GPUPasses.m`:
  - "8 of 8 draw calls hooked on AGXG15FamilyRenderContext";
  - draws counted in every window, timed and not;
  - no crash in about 4 minutes of play.

### Build 217

- Where the game's GPU time goes, pass by pass (`ios/App/GPUPasses.m`). The 216 test (Minecraft with Sildur's Vibrant Lite, Render 50%) had the game's own frames at 13 to 51 ms of GPU each, about 23 render passes a frame, the GPU 85% busy without made frames and the phone at serious heat. To reach a steady 60 shown (x2), each game frame needs to cost about 28 ms or less, so the question is which passes cost what.
  - MoltenVK's Metal command buffers are hooked where their encoders are made, beside the existing `commit` hook. Each render pass gets GPU timestamps at the start and end of its vertex and fragment work, and each blit and compute pass at its start and end. These are `MTLCounterSampleBuffer` samples at stage boundaries, put on a copy of MoltenVK's own descriptor. No encoder is added and no pass is split.
  - Passes are grouped by what they draw into: size, colour attachments (count, first format, how many loaded, cleared and stored), and depth (format, load, store).
  - Each command buffer's own GPU time is reported too, with the passes it holds in order. This works even where the timestamps do not.
  - A line `MD NATIVE screen: GPU passes, 5 s, ...` follows each 5 s screen report, per game frame. Passes are timed in every other window; the windows between show what the timing itself costs. GPU ticks are calibrated against the host clock, and a timestamp outside its command buffer's time is counted as bad, not used.
  - Off on the bench. If the GPU cannot sample, the line says why and the per-buffer times remain.
- MetalFX temporal is removed. In the 216 test it showed no visible gain, and its pictures were softer in motion than the spatial scaler's: with no jitter from the game, it has no extra samples to work from. It also cost about as much: MetalFX of either kind took about 2 to 4 ms of GPU per frame shown at 2622x1206. A Scale of 3 saved by 215 or 216 now reads as MetalFX. `Play-scale-*.png` files are still deleted at session start.
- The HUD's "Follow the camera's turn (test)" is now first in Made frames. In landscape the menu is taller than the screen, and in the 216 test it was never found below the multipliers.
- Not yet run on the phone.

### Build 216

- The HUD menu has a Scale submenu (MetalFX, Linear, Sharp, MetalFX temporal), so the upscaler can be changed during a session; the home screen's Settings buttons are hidden while a game fills the screen. It takes effect at once and for the next sessions (NSUserDefaults `upscaler`), as the home screen's Scale button already did. The two menus show the same choice.
- A change of Scale goes to the session log (`MD NATIVE screen: Scale ... from now`), so the 5 s reports can be read against it.
- Nothing else changed: the drawable size and the scaler are already chosen frame by frame (`outputFor:`, `show:`), and MetalFX temporal starts with a fresh history when it is chosen. The bench is not affected: its HUD menu is disabled and its frames have their own output.
- Not yet run on the phone.

### Build 215

- Frame generation can follow the camera's turn, as a test. It is off by default; the switch is in the HUD menu (Made frames, "Follow the camera's turn (test)"), at once and for the next sessions (NSUserDefaults `frameGenerationTurn`).
  - Why: in a first-person view, a turn moves the sides much further than the middle. At Minecraft's 70 degrees up and down at 874x402 (a focal length of about 287 px, 113 degrees across), the sides move about 3.3 times as far as the middle and stretch by about 37% for a 6 degree turn. Fast turns in the 213 frames were 10 to 12 degrees a game frame: the sides move up to about 300 px between two game frames, beyond what the searches reach. That is the "mush" at the sides seen in 211.
  - How, with a preset (`ios/App/FrameGen.m`, `TurnSource`):
    - The middle of the frame is shifted every way at a sixteenth of the size (`turnShift`). The best shift gives a first turn, with the focal length kept from earlier frames.
    - The rotation (pitch, yaw, roll) and the focal length are then fitted by lining the two frames up at a sixteenth, an eighth and a quarter of the size. Pixels that match badly (things moving on their own) count little (`turnFit`, one threadgroup).
    - When 40% or more of the pixels match once turned, the turn's motion is offered to every cell of the eighth- and quarter-size searches (`searchTurn`) and, after select, to blocks of 4x4 pixels at half the size (`chooseTurn`, `takeTurn`).
    - The pixels that take it are made along the camera's exact turn, not along a straight line (`composeTurn`).
    - The focal length found is kept from frame to frame when the turn is 3 degrees or more.
  - The turn's shaders are built in a library of their own. If they do not build, the switch is disabled and gives the reason, and frames are made as in 214. The session's first line on frame generation says whether they built.
  - What was checked, on the PC only, with a Python copy of these shaders:
    - Frames turned synthetically (a pure rotation): the turn and the focal length are found exactly, and the sides are made far better.
    - The 213 play frames (real turns while walking): the turn is found (focal length 253 to 421 px for the large turns). Frames made from the turn alone ghost by near things, which move differently when the player walks. The turn was taken on 10 to 32% of the pixels.
    - Hence a test, off by default.
  - Logged:
    - The 5 s report adds how many searches offered the turn, how far the camera turned, the focal length and the share of pixels made along it.
    - Saved frames are named `Play-fg-<preset>-turn-x<n>-...`, with a log line giving the turn found for each.
- Scale has a fourth choice, MetalFX temporal, as a test. It applies while frames are made; otherwise MetalFX's spatial scaler is used.
  - MetalFX's temporal scaler needs, for each frame shown, how far each pixel moved since the frame shown before, and a depth. Games give it both. Here the motion comes from the generator: each frame shown moves by a share of the motion found between the two game frames (`encodeMotion:scale:in:`, -2/multiplier times select's motion). The depth is flat and there is no jitter.
  - Its history starts over whenever a frame is shown another way.
  - The drawable is no larger than the temporal scaler takes, as iOS 17 reports it (2x assumed before); the display stretches the rest.
  - If MetalFX will not make the scaler for these sizes, or will not encode it, that is logged once and the spatial scaler is used for the session.
  - Every 8 s or more, up to four times a session and while the game moves, a game frame is saved three ways: as the game drew it, as the spatial scaler makes it, and as the temporal scaler made it (`Play-scale-<n>-0-game.png`, `-1-spatial.png`, `-2-temporal.png`).
  - The 5 s report gives the frames a second made by the temporal scaler.
  - Known limits: no jitter (Minecraft does not move its samples), so less gain in detail than in games made for it; a flat depth; a cut sets the motion to zero but does not start the history over; the frames' sRGB values go in as they are.
- HUD menu: the multipliers (x2, x3, x4, Auto) are shown only while a preset makes frames, not with Off.
- The bench is unchanged; its check runs with the turn off.
- Not yet run: none of the new shaders has run on a GPU. Build 214's JIT at launch is not yet run either.

### Build 214

- The code memory is reserved and authorised as the app opens (`md_native_prepare`, called from `PinguinEngine` init while a debugger is attached), not at the first Play.
  - Until StikDebug has answered the `brk #0x69`, it runs a core flat out. In the 213 test it ran at 98% for 48 s while the home screen was open: about 7 W, battery from 25.3 to 28.9 C. iOS then killed it for its CPU use, and the first Play ended the app on a `brk #0x69` that nothing answered (crash reports at 05:08, 05:43 and 06:19; the 211 test's first session too).
  - StikDebug now answers within seconds of the app opening and leaves. A game started before that waits for it. Without a debugger nothing changes: the first run reports it.
  - `jitAttached` waits for that reservation, and counts it as JIT once the debugger has gone.
  - The app's log (NativeHost.log) says how long it took.
- 80 frames shown a second replaces 90: asked for 90, iOS gave 80 (213 test: the screen at 80-83 Hz, x3 holding the game at 26.7 with no frame over 25 ms for a minute). A saved 90 becomes 80.
  - The app asks iOS for exactly the rate wanted (80-80, preferring 80), not up to 120: in the 213 test the screen went to 120 after two minutes and stayed there.
  - The game's rate is the rate shown divided by the multiplier, rounded up (`PinguinGameRate`): x3 for 80 paces it to 27, and the screen holds it at 26.7.
- The multiplier is at most what keeps the game at 10 frames a second or more (`PinguinFactor`): x4 is not offered for 30 shown, auto stops at x3 there, and a change to 30 while at x4 goes to x3.
- Not yet run.

### Build 213

- The FPS button sets the frames shown a second for frame generation too: the screen's (120), 90, 60 or 30 (`PinguinShownRate`).
  - With frame generation, the game is paced to that rate divided by the multiplier: x3 for 90 shown draws 30, and two frames are made between each two of its frames.
  - It can be changed in game from the HUD menu (Made frames, "N shown a second") or from the home screen while a session makes frames. The change is logged like a multiplier change, with the rate shown and the screen's refresh.
  - The app asks iOS for that refresh, from the rate down to 80 and up to the screen's fastest. A rate that does not divide 120 (90) may not be given.
  - The display link measures the refresh iOS gives (`targetTimestamp - timestamp`). The made frames are spread over the refreshes there are: on a screen kept at 120 Hz, x3 for 90 shows its three frames over four refreshes, one held two.
  - Without frame generation, 90 on a screen kept at 120 Hz is paced by the game alone (each frame at the next refresh), not by a minimum of 1/90 s, which would have shown 60.
  - Guest pacing takes rates from 10 frames a second (was 24): x4 for 90 is 22, x4 for 60 is 15 (`vk/guest_wsi.c`, `vk/host_vk.c`).
  - The 5 s report ends with the rate wanted and the screen's refresh, and gives the shortest interval between two frames shown (11.1 ms means the screen ran at 90; 8.3 ms means 120).
- Made frames at the picture's edges: a point whose source lies outside one of the two game frames takes the other frame alone. Before, it was mixed with the edge pixel the sampler clamps to, which smeared what comes into the picture or leaves it at the sides. This applies to every game and to the bench (`compose` in `ios/App/FrameGen.m`).
- While playing with frame generation, up to six made frames per preset are saved with their two game frames: `Play-fg-<preset>-x<n>-<k>-1-before.png`, `-2-shown.png` and `-3-after.png` in the app's Pinguin folder, from the last session only.
  - They are taken at most every 3 s, only when the picture moved 3 px or more.
  - The saved made frame is the last one between the two game frames (2/3 of the way with x3).
- Known gap: 30 shown with x4 would pace the game at 7, under the guest's floor of 10. The guest then keeps its last rate, or 60 at the start. It is to be hidden or clamped in the next build.
- Not yet run, and neither is build 212's fix.

### Build 212

- The presenter no longer holds the game under its own rate. A game frame's frames are spread over half a refresh less than the game's recent interval, rounded down to whole refreshes (`presentGenerating:` in `ios/App/main.m`).
  - Before, they were spread over the interval as it was, which often comes to a refresh more than the game takes. The game then waits for the screen, because its images come back only once shown. Its interval grows to the presenter's and stays there until a break.
  - Seen in build 211 (`play211`, x4, Sildur's Vibrant Lite at 874x402):
    - The game drew 24.0 frames a second for ten 5 s windows in a row: five refreshes of 120 Hz.
    - Its main thread used 40% of a core, and the GPU was busy 48% of the time.
    - A game frame took 74 ms to reach the screen, against 50 ms in the menu.
  - A model of the pacing reproduces it: a game able to draw 25 to 27 frames a second is held at 24 after a dozen slower frames, and at x3 one able to draw 32 is held at 30. With the change it goes back to its own rate in every case tried.
  - The bench spreads its frames the same way. Paced to 60 with x2, nothing changes for it.
- The session log gives the setting in use at the game's first frame: "frame generation x4 (chosen) from the game's first frame: the game is paced to 30 frames a second, ...". The line on the home screen is written before the log file is open, so it never reached the log.
- The 5 s report adds two figures after the presenter's time:
  - how long it waited for the game's next frame (near 0 means the game is waiting for the screen);
  - how many refreshes each game frame's frames shared.

### Build 211

- Auto frame generation starts over from x2 after a break of half a second or more: loading a world, a pause, the app in the background.
  - Why: Minecraft caps its menus at exactly 30 frames a second (`play208`: "presented 151 frames, 30.0 per second"). That takes auto to x4 in the menu, and each failed try there doubled its wait.
  - Without this, the world could start at x4 and stay there up to two minutes. Loading the world has waits of 1 to 2.3 s (953 and 2301 ms in `play208`), so the world now starts at x2.
  - Logged as "frame generation x4 -> x2 (auto): the game stopped for N s (loading or a pause)".
- Home screen in landscape: no headers, tests six to a row and settings four, so the screen and the log keep some height. Portrait keeps the headers, tests four to a row and settings two.
- Shorter setting values on the buttons: Render shows the preset and its percent (the menu gives the pixel size), and FPS max says "Set by frame gen" while that is on.
- Run once on the phone (`play211`): Minecraft with Sildur's Vibrant Lite, Ultra Performance (874x402), Sharp, x4 chosen, performance preset, about 3 minutes.
  - Frames were made at each quarter, 72 a second, and the compose shader built.
  - composite1 now loads, with god rays and fog. `gbuffers_hand_water` still fails to compile ("#version must appear on the first line"), as it did in 208.
  - Heat stayed nominal: 3.8 to 5.3 W in the world, battery 34 to 35 °C.
  - The game was held at 24 frames a second (fixed in 212), so 96 frames a second were shown.
  - Player's verdict: barely playable. 33% is far too blurred even with Sharp. With x4, the sides of the screen turn to mush; the middle is acceptable.
  - Not seen in this run: auto, x2 and x3, a change of multiplier, and the home screen in the log.

### Build 210

- Render has DLSS's presets, by the same names and shares of the screen's width and height: Native 100%, Ultra Quality 77%, Quality 66.7%, Balanced 58%, Performance 50%, Ultra Performance 33.3%.
  - NSUserDefaults `renderScale` is now a percent that need not be whole (`PinguinRenderSizeAt`). A saved 75 still works and shows as "75%".
  - The bench's own render sizes are unchanged.
- Frame generation has a multiplier (NSUserDefaults `frameGenerationMultiplier`): x2 (the default, as before), x3, x4, or auto.
  - With xN the game is paced to the screen's rate divided by N (40 frames a second with x3 on 120 Hz, 30 with x4), and N-1 frames are made between each two of its frames.
  - The motion is found once per pair of game frames. Each made frame is then only composed, at a third and two thirds of the way with x3, at each quarter with x4 (`encode:at:in:` in `ios/App/FrameGen.m`).
  - The motion found for the frame halfway is read where each point is halfway before it is moved. At 0.5 the result is the same as before.
  - The frames of a game frame are spaced evenly over its interval, in whole refreshes (build 209's spacing, generalised).
  - The layer has three drawables. With x3 and x4, the thread that shows the game's frames waits a refresh or two for one, while the game draws its next frame.
- Auto starts at x2.
  - It adds a frame when the game draws under 90% of its rate for two windows of a second in a row: under 54 with x2, under 36 with x3.
  - After 15 s it tries one frame fewer. It keeps that if the game holds the higher rate for three windows, and goes back at the first window under it. Each failed try doubles the wait, up to 120 s.
  - It does not try fewer while iOS reports serious or critical heat.
  - Windows with a frame 150 ms or more after the one before (loading, a pause) do not count.
- The game's rate can change while it runs (`md_native_set_pace`).
  - `mdh_vk_present` answers with the rate to pace to, from 24 to 240, instead of 1. The guest's `pace()` in `vk/guest_wsi.c` uses it from the next frame.
  - Programs started without it keep `MD_DISPLAY_HZ`.
- Every multiplier change is logged as "frame generation x2 -> x3 (auto | chosen)". The line gives why, the game's measured rate, the new rate and the heat.
  - The 5 s screen report ends with "multiplier xN (auto), game paced to R". "their GPU" is now per game frame: the search plus every compose.
- The multiplier and the preset can be changed in game from the HUD menu (Made frames), or from the home screen while a session makes frames.
- The bench is unchanged: one frame between each two, presets in turn.
- The home screen is laid out again:
  - Minecraft, Steam and Bench on top.
  - The twelve tests in a grid of four.
  - The four settings (Render, Scale, FPS max, Frame gen) as buttons that show their value and open a menu to choose directly, instead of cycling through values with each tap.
  - The settings stay usable while a session runs.
- Not yet run on the phone.

### Build 208

- Minecraft outside the bench runs `mc1710/launch-play.json` when it is there, and `launch.json` otherwise; the session log says so. The bench always runs `launch.json`, Mojang's own jars, so its runs stay comparable.
- On the user's iPhone (not in the app or this repository; the user's own downloads):
  - `launch-play.json` names `client-optifine.jar`: Mojang's 1.7.10 client with OptiFine 1.7.10 HD_U_E7 merged in. That is OptiFine's patcher output put over the jar, with Mojang's signature files left out.
  - `game/shaderpacks` holds Sildur's Vibrant Shaders 2.02 Lite and Medium. They use GLSL 1.20 and no geometry shaders, which zink is not offered here.
  - `game/optionsshaders.txt` starts the game with Lite on.
  - The goal: a load that costs per pixel, to measure Render scale, Scale and frame generation where they matter.
- On the phone, 2026-12-03 at 04:57 (Render 50% at 1310x602, Scale linear, frame generation Performance):
  - OptiFine started on zink, as "OpenGL 3.1 Mesa 26.0.8", Shaders capabilities 2.0, 2.1 and 3.0, with 8 draw buffers.
  - Two of Sildur's Lite programs did not compile:
    - `composite1`, the lighting pass for bloom, god rays and fog: it calls `texture2DLod` in a GLSL 1.20 fragment shader without `ARB_shader_texture_lod`, which Mesa refuses (12 calls).
    - `gbuffers_hand_water`: an `#include` that OptiFine E7 does not know.
  - The other 14 programs loaded.
  - In the world's first 30 s, the game ran at 54-57 fps (plus as many made frames), the GPU at 10 ms per game frame (58-65% busy), and the whole phone drew 9.6-12.5 W. The battery went from 30.8 to 39.3 C in about a minute.
  - Heat was fair at 98 s and serious at 123 s. From then on the GPU took 18-24 ms per game frame for the same picture, the game ran at 27-36 fps, and the phone drew 5-6 W.
  - Below 60 game frames, generation was uneven: at 32 game fps a made frame stayed 8.3 ms on screen and the game's frame ~22 ms, with 96 gaps over 25 ms in 5 s.

### Build 209

- Every OpenGL session starts Mesa with `force_glsl_extensions_warn=true`, Mesa's own option (`GLSLExtensionsByDefault` in `ios/App/PinguinEngine.m`).
  - Every shader then starts as if it said `#extension all : warn`, so GLSL written against NVIDIA's and AMD's drivers, which do not ask for the extensions they use, compiles here too.
  - This is for all programs, not one game.
  - It is meant to fix Sildur's `composite1` (above).
- Frame generation spaces its frames by the game's own rate (`presentGenerating:` in `ios/App/main.m`).
  - After a made frame, the game's frame now waits about half the game's recent frame interval, in whole refreshes and at least one, before it is shown. Both then stay on screen about as long: at 32 game fps on 120 Hz, 2 refreshes each instead of 1 and ~3.
  - At 60 game fps, nothing changes (one refresh).
  - The cost is up to half a game frame of extra delay, only when the game is slower than half the screen's rate.
- Not yet run on the phone.

### Build 207

- The Scale button has a third choice, "Scale: sharp", for Render under 100%.
  - As with linear, the frame keeps its rendered size and the display stretches it. On its way into the drawable it is sharpened first (`sharpen:` in `ios/App/main.m`), so it looks less blurred once stretched.
  - Each pixel moves away from its four neighbours, by less where they already differ much (contrast adaptive, the idea of AMD's CAS). Flat areas and soft edges gain detail; hard edges get no halo or clipping.
  - It is one pass at the rendered size with five reads a pixel, for game frames and made frames alike, and never on the bench.
  - The 5 s screen report says "sharpened at WxH (N/s) and stretched by the display".
  - Why: on 2026-12-03 the user played Render 50% with Linear and with MetalFX and saw no difference, while MetalFX cost 3.1-3.5 ms of GPU per game frame against 0.36 ms for linear (`play206`, `play206b`). The user found 50% "un peu flou".
  - On a Bench frame halved then stretched 2x, the CPU version of the same pass raised the mean edge gradient from 0.0164 to 0.0225 (the full-size frame has 0.0272), with almost no more pixels at 0 or 1 (72801 against 72741).
- Not yet run on the phone.

### Build 206

- Guest returns use the host's return predictor again (`emit_call` and `md_lookup_ret` in `core/translate.c`). The app turned this off in build 167, after Minecraft froze 35 s in on build 166: one thread spun in FEX's code and another called `sched_yield` in a loop.
- What the PC hangs show, reread: 2 Java runs in 27 hung with prediction on, 0 in 15 with it off. With rates this low, the difference proves little.
  - In both hangs the threads that spin had last come back from FEX's `CompileBlock` (the dispatcher's call at +0x268). In one hang, four threads came back with the same block.
  - Their fault counts did not change between the two dumps.
  - This matches the HotSpot `jmp $` family: x86 code rewritten while threads run it, and FEX's code for it never retired. It does not point to the translated returns.
  - Read side by side, the translated code does the same with or without prediction: the host `bl` over a landing only sets x30 before the guest value replaces it, and `ret x17` jumps where `br x17` did.
- The dump (SIGUSR2 to `mdlinux`) now makes threads running FEX's code leave it (`md_jit_kick_request`). Before, the dump only asked, and FEX's code never looks at the request, so both dumps showed the place each thread last left guest code. The second dump now shows where they spin.
- For such a thread, the dump and the profiler's "spins in FEX's code" line add:
  - the x86 address in FEX's state at x28 (`rip`, at +0x18);
  - the 16 bytes there now;
  - what the host page holding them is made of.
  If the bytes there are no longer the `eb fe` the thread spins on, FEX missed the rewrite. On the phone the sampler reads x28 along with the pc (`md_host_sample_pc`).
- On the iPhone: three Bench sessions on 206 with no hang (two finished; one stopped on the Bench's camera check during the first walk, a known intermittent failure that also hit builds 195 and 197).
- Process CPU in cores, Bench profile `default+repeat-world+120+no-pc-sampler+framegen`; the 205 run is from the same evening, with the battery at 30.0 C at the start:

  | Phase | 206 (two runs) | 205 | 201, 203, 204 |
  |---|---|---|---|
  | First still | 0.88, 0.82 | 0.97 | 1.34 to 1.40 |
  | First walk | 1.53, 1.52 | 1.73 | 1.57 to 1.72 |
  | Second still | 1.15, 1.14 | 1.04 | 1.08 to 1.14 |
  | Second walk | 1.01, 1.06 | 1.02 | 1.04 to 1.08 |

  - The first walk is the lowest of all six runs.
  - The second still is at the top of the earlier range.
  - Over the whole 120 s, 206 uses about 5% less CPU than 205.
  - GPU time per frame varied by about 10% between runs, and the return predictor does not touch the GPU, so that is the noise between runs.
  - Whole-phone power (one reading every ~20 s) averaged 5.4 and 5.8 W on 206 against 5.7 W on 205: no difference shows.

### Build 205

- Balanced frame generation keeps the select check and drops the detail rule. In build 204 it had both and cost nearly as much as Quality, because the larger cells make only refine cheaper. The select check is the cheaper of the two checks: 0.27 ms back to back in build 204's check, against 0.53 ms for the detail maps. It also tries no motion, which suits things that stay put on the screen, such as the held item that Performance renders ragged.
- Quality and Performance are unchanged.
- Not yet measured on the phone.

### Build 204

- Frame generation has three presets, chosen like a game's upscaler quality setting.
  - Quality: build 203's sharp setting. Motion is found for each 8x8 pixels, with the detail rule and the select check.
  - Balanced: Quality's checks, with motion for each 16x16 pixels below the eighth size. That is a quarter of the cells, each four times larger, so the search costs the same; only refine got cheaper.
  - Performance: Balanced's cells without the two checks.
  - Builds 199's and 201's settings stay in the code, to compare with in the check.
- The home screen's frame generation button cycles off, Performance, Balanced and Quality. It takes effect from the next session. The preset is kept in NSUserDefaults `frameGenerationPreset`; the default is Performance.
- The HUD menu has a Made frames submenu: Performance, Balanced, Quality or Off. The choice applies at once and is kept for the next session. It is available only in sessions started with frame generation on.
- The motion fields are sized for the preset, and made again when the preset changes.
- The check before a session runs the three presets and 201's setting. It passes when every preset passes and Quality takes no more than the budget back to back. 201's result is reported but does not decide.
- All the work for a made frame is in one command buffer, as in play.
- The bench option `framegen` now cycles Performance, Balanced, Quality and off, 5 s each. Its report gives the made frame's time from start to end and the GPU busy time of the copy, the made frame and each shown frame.
- Up to two dumps a preset, all from a generator with at least 30 made frames of history and a pair that moved 3 px or more: `Bench-fg-<preset>-<n>-{1-before,2-shown,3-after}.png`.
- Build 204's check on an iPhone 16 Pro, at 1966x904, passed with a 4.0 ms budget.

  | Setting | Back to back | Errors (shift tests) | Patch edges | Bar and cross |
  |---|---|---|---|---|
  | Quality | 3.21 ms | 1.80 and 4.71 | 1.58 | 0.00 |
  | Balanced | 2.82 ms | 1.48 and 3.92 | 1.39 | 0.00 |
  | Performance | 1.98 ms | 1.57 and 4.25 | 2.97 | 0.00 to 0.02 |
  | 201 | 2.17 ms | 1.99 and 5.09 | 6.89 | 0.00 to 0.02 |

  - Quality's times and errors match build 203's sharp setting.
  - Balanced is only 12% cheaper than Quality: refine went from 0.86 to 0.48 ms, and fine and select did not change. Performance's saving comes from leaving out the two checks: coarse 0.72 to 0.19 ms (the detail maps) and select 0.54 to 0.27 ms.
  - The paced times (4.60, 5.34 and 4.79 ms) do not follow the work, so they are not used to rank the presets.
- The bench in Minecraft (run F6, 1966x904, nominal heat) could not rank the presets by cost.
  - The game held 59 to 60 frames/s under every preset, apart from the first walking pass (53.4 to 56.2), where every setting also dipped in build 203's run.
  - The two per-frame measures disagree. From start to end, Performance's made frame took 8.1 ms against 13.5 (Balanced) and 13.9 (Quality). By GPU busy time per part, Performance's made frame held the most: 3.75 ms against 1.27 and 1.05.
  - From about 90 s, Balanced and Quality ran at 85 to 89% GPU busy (71% in the last report), Performance at 68 to 86%, and off at 21 to 71%. The game's own load changes along the walk, so these do not rank the presets either.
  - The effect on heat was not measured.
- Played in hand at Render 100% (2622x1206), Minecraft, Performance from the start.
  - From 40 to 360 s, the game ran at a median of 59.8 frames/s (10th percentile 56.8), with 117.8 shown a second, GPU busy around 80% while moving and 1.1 to 1.4 frames over 25 ms per 5 s report.
  - Heat reached fair at 112 s and serious at 332 s, as in build 203's sessions (serious at about 295 s), but the starting heat and how much the player moved were not the same.
  - At serious heat, the HUD menu switched between the presets in the same session. Performance held 57 to 60 game frames/s, Quality then fell to 39 to 48 at 95 to 98% GPU busy, and Performance afterwards held 52 to 56. Reports that straddle a switch are left out.
  - The app's CPU use was 125% of a core (Java 93%), against 130% with generation off and 143% with Quality in build 203. Drawing half as many game frames did not lower Java's CPU use.
  - With generation off in build 203, the game ran 62 to 110 real frames/s even at serious heat.
- The dumps come from different frames for each preset, so only the held pickaxe compares like for like. In both Performance dumps its handle and edges are ragged. In the four Balanced and Quality dumps they are clean, apart from the smear where the pickaxe uncovers the ground, as in build 203.
- The report for off still carries the last made frame's time and motion. Ignore those fields on off rows.

### Builds 202 and 203

- Frame generation can be used while playing.
  - The home screen has a Frame gen button (NSUserDefaults `frameGeneration`). It takes effect from the next session, on screens of 120 Hz or more.
  - With it on, games draw at half the screen's rate (`MD_DISPLAY_HZ`) whatever the FPS max setting. A frame is made between each two of theirs with the sharp setting, all stages in one command buffer.
  - The HUD menu's Show made frames turns the made frames off and on during the session, for comparison.
  - This path was not run on the phone in these builds. The bench below ran instead.
- The sharp setting has two new checks against a defect seen in build 201. There, a leaf block moving against the sky lost a corner to sky, and leaves spilled into the sky.
  - The cause: at the coarse levels, a motion that takes both of its samples from flat sky matches almost perfectly, and wins over the true motion along a high-contrast edge.
  - Detail rule: a motion pays for the detail it removes. The penalty is `FlatCost` times the detail both frames show at the point, less that of the flatter of the two compared squares.
  - Select check: when the chosen motion still matches badly (above `VerifyCost`), select also tries no motion and cells two to three away.
  - Build 201's sharp setting stays as `FrameGenSetting201`. Both values were chosen on saved game frames with a numpy copy of the shaders, which reproduces the phone's frames to within 0.15/255.
- Build 202 kept the detail beside the luminance, in two-channel textures. Its check failed for being too slow: sharp took 4.46 ms back to back against a 4.0 ms budget. Build 201's setting also took 3.74 ms there, against 2.26 ms in build 201, so the two-channel format slowed every setting.
- Build 203 restores one-channel luminance.
  - The detail goes in its own textures, made only for the sharp setting and once per frame.
  - These are spread over each stage's window, so a motion's penalty is one sample per frame, not a sum over the window. By linearity this is the same away from the frame's edges. The numpy copy gives identical results on its known-answer tests, and differences only within 40 px of the edges on game frames.
- The bench option `framegen` now cycles through sharp, sharp-one (sharp with all stages in one command buffer, as when playing), 201 and off, 10 s each.
  - The 5 s report gains the one-buffer time.
  - The arithmetic timing runs on the bench only.
  - Up to six same-pair dumps are written: the two game frames, the made frame as shown, the frames made afresh from the same pair by sharp and by 201, and nothing when the pair moved less than 3 px.
- Build 203's check on an iPhone 16 Pro, at 1966x904, passed with a 4.0 ms budget.

  | Setting | Back to back | Paced | Errors (shift tests) | Patch edges | Bar and cross |
  |---|---|---|---|---|---|
  | Sharp | 3.21 ms | 5.04 ms | 1.80 and 4.70 | 1.58 | 0.00 |
  | 201 | 2.28 ms | 4.83 ms | 1.99 and 5.09 | 6.89 | 0.01 to 0.02 |
  | 199 | 1.81 ms | 4.22 ms | 6.58 and 9.26 | 7.27 | 0.11 to 0.26 |

  - The patch test moves part of the picture over the rest, a different way. Blending the two frames scores 25.91 at its edges.
  - 201's and 199's times and errors match build 201's check, so they are again true controls.
  - Sharp's coarse stage, which now includes the detail maps, took 0.72 ms against 0.17 ms for 201.
- Measured in Minecraft with build 203, on the saved-world replay, thermal state nominal. The means below are over the replay's two walking passes only, 3 or 4 reports of 5 s per setting. The settings take turns, so each ran on different parts of the walk and the game's own load differs between them. The reports outside the replay, while the world loads, are left out.

  | Setting | Made frame GPU time | Game frames/s | Shown frames/s | GPU busy |
  |---|---|---|---|---|
  | Sharp, separate buffers | 12.9 ms + 0.8 ms copy | 58.4 (56.2 to 60.0) | 116.2 | 80% |
  | Sharp, one buffer | 12.7 ms + 0.7 ms copy | 59.0 (56.4 to 60.0) | 117.6 | 77% |
  | 201 | 8.5 ms + 0.9 ms copy | 59.6 (58.8 to 60.0) | 119.0 | 88% |
  | Off | | 60.0 | 60.0 | 47% (19 to 67%) |

  - One buffer is no cheaper than separate ones: its reports range 11.1 to 13.9 ms, those with separate buffers 12.0 to 13.6 ms.
  - Sharp costs 1.15 to 1.5 times what 201 costs while walking. The made frame times above run from each stage's start to its end, so they include time the GPU spends on the game's work in between: 12.9 against 8.5 ms. The GPU time each stage holds is 9.4 against 8.2 ms a game frame. In the still windows, one-buffer sharp took 9.7 ms and 201 5.2 ms from start to end.
  - Sharp's stages took coarse 3.1, fine 2.3, refine 3.1, select 2.7 and compose 1.7 ms, about 4 times the check's back-to-back times. Select ranged from 1.7 to 3.4 ms between reports. Fine and refine cost the same as 201's. Sharp's extra time is in coarse, 2.4 ms more, which makes the detail maps, and select, 1.7 ms more.
  - The game dropped below 59 frames/s only in the first walking pass, between 69 and 89 s: 56.2 and 58.0 with sharp, 56.4 with sharp-one and 58.8 with 201. In the second pass every setting held 59.4 to 60. The first pass may still have been warming up, so these dips are not put down to a setting.
  - GPU busy follows the game's own load as much as the setting: off ranged from 19 to 67% across its walking reports.
  - A game frame reached the screen in about 41 ms with generation and 40 to 54 ms without.
- The six same-pair dumps, with the pair moving 10 to 16 px.
  - Frames made afresh by sharp and by 201 from the same pair differ by more than 16/255 on 1.5 to 6% of the pixels. Made afresh, neither has the history of the frames before (how many frames in a row each spot has stayed the same, and the motion found the frame before).
  - Where they differ most, sharp keeps the outline of leaf blocks against the sky, where 201 reshapes it, and has fewer dark blotches on the held pickaxe.
  - The generator starts again with no history whenever the setting changes and after a late game frame. Five dumps showed a sharp frame:
    - Dumps 3 and 6 fell on the first made frame after a setting change, so the shown frame is identical to the fresh one. Leaf blocks against the sky keep their outline, with one or two leaf specks in the sky near a corner. Inside the blocks the leaf pattern is scrambled in patches.
    - Dumps 1, 2 and 4 had history; their shown frames differ from the fresh ones by 1.4 to 2.0 on average.
    - Dump 2, a wall of leaves close up: fresh sharp and fresh 201 are both scrambled there in the same way as dumps 3 and 6, while the shown frame has only a few specks. With history, the scrambled leaves mostly go.
    - Dumps 1 and 4: the large blotches that the fresh sharp frame has on the pickaxe's flat faces are not in the shown frame. Small specks remain along its edges, and where the pickaxe uncovers ground, the ground's texture is smeared along the uncovered edge.
    - So scrambled leaves have been seen only on frames without history: after a setting change, which play does not do, and after a late game frame.

### Builds 200 and 201

- A sharper frame generation setting, used by default. Build 199's setting is kept as `FrameGenSetting199`.
  - It searches every motion up to 64 px at a sixteenth of the size, on tiles held in threadgroup memory.
  - It then narrows the motion at an eighth of the size in 16-px cells and at a quarter in 8-px cells, skipping candidates already tried.
  - It refines the motion at half size to a fraction of a pixel.
  - For each 2x2 pixels, it blends the motion of the neighbouring cells when they agree within 0.75 px. At edges, it takes the best of five. It keeps a pixel still only where its block has not changed for three game frames, and only where the pixel is identical in both frames.
- The bench option `framegen` now cycles through sharp, 199 and off, 10 s each. Each stage runs in its own labelled command buffer. The 5 s report splits GPU busy time by stage and by game. Every 60 made frames it also times a fixed chain of arithmetic, which was meant to show how fast the GPU runs. The results below show that this timing does not follow the generator's cost.
- The pre-game check now runs both settings, back to back and also paced at 60 frames a second.
  - Build 200's sharp setting took 3.17 ms back to back. That was over its 2.5 ms budget, so the check failed.
  - Build 201 makes refine, select and the eighth-size level cheaper. Sharp then took 2.26 ms back to back, under the new 3.0 ms budget, and the check passed.
  - Errors against the true frame:
    - Sharp: 2.0 and 4.8, with the still bar and cross at 0.00.
    - 199: 6.5 and 8.7, with the bar and cross at 0.07 to 0.09.
    - Repeating a frame: 15 to 20.
  - Paced, the same work took 5.12 ms for sharp and 3.99 ms for 199, about twice as long as back to back. Why is not established. The arithmetic timing stayed at 447 µs both ways.
- Measured in Minecraft with build 201, on an iPhone 16 Pro, thermal state nominal.
  - Each setting ran on a different 10 s of the replayed world. The game's own GPU time per frame ranged from 2.3 to 11.4 ms across the off windows, so comparisons between settings are rough.
  - The made-frame stages took 5.8 ms of GPU with sharp and 4.7 ms with 199. Copying the game frame and its luminance added 0.8 to 1.0 ms. Counted the same way as the check, that is 6.6 ms for sharp, against 5.1 paced and 2.3 back to back, and 5.6 ms for 199.
  - Sharp's stages split into refine 2.3, fine 1.7, compose 0.8, coarse 0.6 and select 0.5 ms.
  - In another run, build 199 measured 5.9 ms for the same stages in a single command buffer. So the separate buffers do not appear to add time.
  - The arithmetic timing ran at 1400 to 2100 µs in the game, against 447 in the check. It does not explain the generator's cost.
  - Per game frame, the game used 4.8 ms of GPU while sharp was on. Generation used about 6 ms, counting the copy and showing the made frame. GPU busy was 68% with sharp, 64% with 199 and 40% with generation off.
  - The screen showed 118 to 120 frames a second.
  - A game frame reached the screen 41 ms after the presenter got it, against 48 ms with generation off. A made frame is shown before each game frame, so the game frame should arrive later, not sooner. This difference is measured but not explained.
  - Four of the eight saved frame triples come from still scenes. That leaves two moving triples per setting, taken at different moments.
  - In those, sharp keeps a moving leaf canopy clean, where 199 leaves swirls.
  - In one, a leaf block moves about 10 px against the sky. Sharp's made frame loses the block's top-left corner, about 35x25 px, to sky. It also spills a leaf patch about 20 px into the sky lower down and leaves dark specks in the sky.

### Build 199

- Frame generation in the Metal presenter (`ios/App/FrameGen.m`). The game renders at half the screen rate. Between two game frames, the presenter shows a frame made from both. Motion is searched in both directions from the midpoint on a luma pyramid, a vector is chosen for every 2x2 pixels, and the two frames are averaged along it. When the two frames match badly, as at a cut, the newer game frame is shown instead. For now, generation runs only with the bench option `framegen`. That option needs 120 Hz and switches generation on and off every 10 s.
- Before Minecraft starts, the bench checks the generator on a shifted copy of a world screenshot and writes `FrameGen-check.txt`. On an iPhone 16 Pro at 1966x904, the full setting took 8.0 ms of GPU a frame, which is too slow. The cheap setting searches three levels down to quarter size and has no per-pixel window. It took 1.8 ms. Its errors were 6.3 and 8.7, against 15 to 20 for repeating a frame.
- Measured in Minecraft, in the player's world on an iPhone 16 Pro, with the cheap setting (thermal state nominal throughout). With generation on, the game drew 59.7 frames a second and the screen showed 119.1, 8.3 ms apart. Intervals over 25 ms fell from 1.4 to 0.8 per 5 s. A game frame reached the screen in 41 ms, against 48 ms with generation off. Each made frame took 5.9 ms of GPU in the game, against 1.8 ms in the check; the difference is not explained yet. GPU busy rose from 39% to 69%. Slow scenes look clean. A fast turn over leaves blurs their texture and roughens their edge against the sky.

### Build 198

- Zink keeps descriptor sets in pools and updates them with templates instead of pushing descriptors: guest Vulkan no longer offers it `VK_KHR_push_descriptor` (`MD_ZINK_PUSH_DESCRIPTORS=1` does, bench option `push`). On an iPhone 16 Pro in the player's world, MoltenVK spent 1,864 ms of every 10 s in 994,000 `vkCmdPushDescriptorSetWithTemplateKHR` calls in build 196. In build 197 with pools, it spent 102 ms in 1,047,000 `vkUpdateDescriptorSetWithTemplate` calls for the same scenes. That is MoltenVK's time alone. The pools runs held 118.7 to 120 FPS in their second pass at 10.1 to 11.9 ms of process CPU a frame, against 12.9 to 16.1 ms in build 196's runs without them. Those runs differ in build, heat state and FEX code memory, so this is not a same-build comparison.
- Every 10 s the log tells what happened next to what render passes stored: loaded by a later pass, read (a copy, a barrier making it readable, presenting it) or overwritten unused (`md_vk_store_report`), and the Vulkan line counts depth clears. The bench option `pass-trace` records the commands around passes twice in a session; `zs-predict` turns depth stores that have always been overwritten unused into `DONT_CARE` every other 10 s window, to measure what they cost the GPU. A wrong guess leaves one frame with a stale depth buffer, so this option is for measurement only.
- Measured in Minecraft, in the player's world on an iPhone 16 Pro (thermal state nominal throughout). A frame has three passes. The first clears the window and its depth buffer without drawing. The second clears Minecraft's framebuffer and draws the world into it. The third loads the window's colour and depth, draws Minecraft's framebuffer onto it, and is copied for presentation. Every colour store is read later. Of three depth stores a frame, the first pass's is loaded by the third pass, and the other two are overwritten unused at the next frame's clears (about 420 Mpx/s at 118 FPS). The prediction removed them without a wrong guess. In one run, the GPU time per frame showed no difference beyond the noise of about 0.5 ms. The last four 5 s readings averaged 5.5 ms with the stores removed and 5.6 ms with them. Removing them does not justify the risk of a wrong guess, so they stay. Not yet measured: the first pass only clears the window, then stores what the third pass loads.

### Build 191

- The X11 and direct GPU presenters now check the Metal layer's drawable size before acquiring a frame. The X11 reader releases temporary Metal objects after each frame. On the iPhone 16 Pro, two consecutive clear-weather runs displayed 103.6 and 101.1 FPS on the quay with 75% linear scaling at 120 Hz. The second clear-weather run on build 190 displayed 47.8 FPS.

### Build 190

- Bench follows the current render scale, filter and FPS limit. It presents at the device's landscape resolution and checks that the image covers the whole display during each scene. The fixed 720p profiles remain available for earlier comparisons.
- The default route now measures each scene for 12 seconds. Add `long` to a bench plan to use the original 30-second scenes.

### Build 189

- On a 60 Hz screen at its maximum rate, the direct Metal presenter requests the next refresh. The Vulkan swapchain already paces the producer. On the A16 iPad the bilinear benchmark had been showing one image every two refreshes with the additional minimum display duration.

### Build 188

- The paced benchmark can present at 1280 × 720 using a native copy (`native720`), bilinear scaling (`linear75`) or MetalFX spatial scaling (`metalfx75`). Both scalers take a 960 × 540 input. Each scene records the GPU time spent presenting and checks which filter completed. The benchmark captures the final output for image comparisons.

### Build 187

- The engine releases the Vulkan objects a guest leaves behind at exit. It drains pending work for that guest independently of other running programs. On an A16 iPad, three runs of Pinguin Port in one app process used 893, 788 and 788 MiB after Stop. Build 185 used 1,220, 1,922 and 2,447 MiB on the same route.
- Guest exit also releases process descriptors, host thread state and POSIX timers. Failed program loads free their partial mappings. GLX programs now share the bundled Mesa driver and its asynchronous presentation setting across ARM64 and FEX.

### FEX
- FEX's loader looks for room for the guest's stack and vDSO in large steps (the stack's 128 MiB, 1 MiB for the vDSO) rather than a page at a time (fork commit 30342e953): where iOS gives no address space up to the top FEX computes (58 GiB short of 2^39 for an app without the increased memory limit), each search took 15 million tries, 18 and 20 s at every start of an x86 program.
- The app builds FEX's OpenGL and Vulkan thunks and its x86 vDSO itself (`tools/fex/build-fex.sh`), from the fork, whose thunk sources are Steam's (FEX-2607-76-g37265b1): the guest libraries' code is identical to Steam's, the host libraries' functions are the same with the same sizes, in another order. FEX's generator (thunkgen), which writes their code at build time, is built for the PC and given to the ARM64 build (fork commit 2a88c30a9). No x86 program needs Steam's FEX-Emu any more.
- System calls return through FEX's dispatcher instead of into the block that made them (fork commit d23358d2c): a thread asleep in a system call no longer holds a code buffer, and an old buffer that only such threads hold goes back to Pinguin at once. In Minecraft (build 163) the first full buffer stayed in use all session, so 17 minutes in the second found no room and FEX fell back to its own memory, which Pinguin translates: 24 frames a second instead of 46.

### Linux layer
- Programs see an address space whose top is a power of two, as on every Linux kernel, at or above the host's real top (`linux_va_top` in `core/sys_mm.c`): between the two a fixed mapping finds the place taken. On an iPad whose LiveContainer lacks the increased memory limit, iOS's top is 0x7180000000; FEX, which sizes the address space by asking for the top page of each power of two, settled on 36 bits, under which iOS's shared cache and guard fill almost everything. It then looked for room for its stack and its vDSO one 4 KiB page at a time from 64 GiB down (14 million tries each, 18 and 20 s), and kept Java's memory under 64 GiB until none was left: Minecraft crashed there.
- The root has an `/etc/hosts` naming localhost and the machine (uname's name): it was empty, so nothing resolved them.
- Every 10 s the log gives the free address space (in all and the largest range) and how much more memory iOS lets the app use.

### Translator
- Guest calls and returns use the host's return predictor: a `bl` or `blr` is translated with a host `bl` over a landing (the return's way in: a block prologue, then a chained branch to the return address), and a `ret` goes through `md_lookup_ret`, which enters the landing with a `ret`. md_lookup's table maps a return address to its landing (`landing_for` in `core/translate.c`). Before, every return went through one indirect branch in `md_lookup`, shared by all of them and mispredicted most of the time; translated C++ (FEX's compiler, the cause of the freezes in a game's first minutes) returns from a function every few dozen instructions.

### Host calls
- Calls the host marks fast are made from translated code (`md_fast_hostcall` in `core/entry_*.S`, `emit_fast_hostcall` in `core/translate.c`): the translator recognises a generated stub's `mov x8, #0x4d44; svc #0` and calls the host function on the host's stack, with no exit to the dispatcher, which saves and restores every register, vector registers included. The Vulkan table marks command recording (`vkCmd*`) and descriptor updates (`md_vk_fast_hostcalls`); a call is made so only when its arguments travel the same way on Linux and Darwin (all in registers, none narrower than 32 bits), otherwise, or for any other call, the block exits as before. Minecraft made about 200,000 host calls a second through the dispatcher. Each fast call is counted with the time it took, so the host call report still shows them. `MD_TEST_SLOW_HOSTCALLS=1` turns them off in `mdlinux`.

### GPU work
- Minecraft uses a bundled build of Mesa with one Vulkan presentation semaphore per swapchain image. Zink can submit the next frame while Pinguin waits for the previous one. The benchmark can toggle this path with the same Mesa binary.
- Vulkan allocates CPU-readable pixel buffers the first time a swapchain image needs X11 presentation. Two 1280 × 720 images shown directly by Metal avoid 7.03 MiB of buffer allocations.
- zink's render pass tracking is on for every zink session (`ZINK_DEBUG=rp`): Mesa turns it on for tiled GPUs (Qualcomm, ARM, Imagination, Apple's with its Mesa driver Honeykrisp) but not for MoltenVK, though Apple's GPUs are tiled too. It chooses each attachment's load and store from what the program did, so a pass does not read the image and the depth buffer into the tiles, or write them back, for nothing.
- An FPS button caps the next session's frame rate (60 or 30; by default the screen's highest): guest Vulkan presentation paces itself to it (`MD_DISPLAY_HZ`) and the screen refreshes at it, so a game that could draw more does not, and the GPU heats less.
- Every 10 s the log gives the Vulkan calls of each kind a second (submits, command buffers, render passes, barriers, draws, pipeline binds, push descriptors, clears, copies, blits) and what dynamic render passes loaded, cleared and stored, in megapixels a second (`md_vk_call_report`).

### Games
- Java and Minecraft run with Pinguin's own x86 root (`/opt/pinguin/x86root`, built by `tools/x86root/build-x86root.sh`): Debian trixie's glibc, X11 client libraries, ALSA and FreeType, 14 MB in the app with each package's copyright notice, checked against Java's and LWJGL's libraries when built. Minecraft no longer needs Steam installed (Steam's FEX-Emu and its Linux runtime came with Steam's first PC game). Steam's games keep the root made from Steam's runtime.

### App
- Bench ships **Pinguin Port**, a Minecraft 1.7.10 map constructed in `tools/bench-world/bench_world.py`. Each run starts from a fresh copy and measures 30 seconds each on the quay, from the lookout, and over the freight district. The entire route and its render-distance buffer are saved in the map. The benchmark checks its waypoints and includes the map revision and device model in `Bench.log`.
- Bench fixes the rendering size at 1280 × 720, disables MetalFX, and runs unpaced so the iPad and iPhone use the same workload. Per phase it logs FPS, waits over 100 ms, GPU time and busy share, CPU time, FEX compilation and syscalls when available.
- The HUD menu controls an in-game overlay with displayed FPS, frame intervals, process RAM, GPU time and thermal state. Frame-time and RAM history graphs cover the latest 30 seconds. Metric selections are saved and the HUD is disabled during Bench runs.
- While frames come straight from the GPU, the log gives the screen's real refresh rate every 5 seconds, with the phone's heat state and Low Power Mode (both lower the refresh rate and the processors' speed), the frame size, and the GPU's real time per frame: every Metal command buffer the app commits, MoltenVK's for guest Vulkan included, gets a completion handler reading `GPUStartTime`/`GPUEndTime` (overlapping buffers count once), with the app's own copy apart.
- A session in landscape takes the whole display, past the safe area: the X screen has the display's size, and inside the safe area it was shown smaller than it was drawn (2250 pixels wide of 2622 on an iPhone 16 Pro).
- On a wide display (an iPad in landscape) the home screen's Linux screen gets shorter instead of covering the buttons, and the log keeps a few lines.
- A frame rendered smaller than the screen is enlarged by MetalFX's spatial scaler, which keeps edges sharp, instead of the display's smooth stretching; a Scale button switches between the two at once (MetalFX by default). Guest swapchain images are made sampled so MetalFX can read them. The screen line gives the size shown, and the bench's summary the scaler.
- The bench saves the game's frame after each of its clicks into the world (`Bench-<try>-<step>.png` next to `Bench.log`), and double-clicks the world if Minecraft has not started its integrated server 10 s after Play: in build 170 the world list opened and the world never started. Build 171's frames showed why: Minecraft 1.7.10 centres a list shorter than its room, so the bench world, alone in its list, is in the middle of the screen, not at the top where the bench clicked; it clicks there now.
- A Render button sets the next session's render scale (100, 75 or 50% of the screen's width and height, kept in the app's settings): the X screen and Minecraft's window take that size and the display scales it up, to tell a game limited by its pixels from one limited by its draw calls.
- The profile names the host function of a sample when the image exports it (the kernel's traps), and gives the share of translated code from files (FEX's C++, libraries) spent on words the translator added.

## 0.3.0 (2026-12-01)

### FEX's x86 code run as it is
- FEX's JIT output no longer goes through Pinguin's translator: the CPU runs it directly (`core/jitpool.c`, on with `MD_NATIVE_FEX_JIT=native`, which the iOS app sets). Pinguin gives FEX its code memory through a private system call (`0x4d46`): op 0 queries the mode and the distance to the writable view, 1 allocates, 2 frees, 3 makes a thunk for a call from FEX's code to FEX's own (translated) C++, 4 registers FEX's compiler counters. Only FEX's C++ is still translated.
- The code memory is the end of the region the debugger authorises at start (on iOS StikDebug answers a single `brk #0x69` per launch): 112 MiB for the translator and 272 MiB for FEX in the app, the same 384 MiB as before.
- Ways between translated and native code: md_lookup's table maps a native return site to itself; FEX's calls out go through thunks; every other entry into FEX's code is exact (`md_native_resume` restores every register, x16/x17 included, where FEX keeps x86 registers), and a jump out of FEX's code that no thunk covers leaves through the fault handlers. A guest `br`/`blr` goes through `md_lookup_br`, which never jumps into FEX's code with x16/x17 overwritten.
- `fork` saves and restores FEX's code memory (it is private, as FEX maps it on Linux): a child had compiled into its parent's buffers and patched links there (bash's `$(uname)`, Java after LWJGL starts `xrandr`). The restore leaves the memory's protection alone and cleans the instruction cache; so does handing out memory that held other code.
- Threads are made to leave FEX's code when asked (signals, exit, cache resets): a kicker thread moves them out (`SIGPWR` on Linux, `thread_set_state` on Darwin).
- The PC can test iOS's two views of code memory: `MD_NATIVE_JIT_DUAL=1` writes code through one view and runs it from another, never writable.

### FEX (fork at github.com/raph559/FEX, branch `pinguin`)
- Code buffers come from the host (`FEXCore/Utils/JITMemory.h`); every write to code goes through the writable view, at each buffer's own distance (0 for memory FEX allocates itself once the host has none left).
- Calls from FEX's code to FEX's functions and to host thunk libraries (OpenGL) go through the host's thunks: Minecraft left FEX's code by a fault some 30,000 times a second before.
- On host memory the code buffer starts at its largest (128 MiB), takes a smaller one before falling back to FEX's own memory, and every thread leaves older buffers when a new one starts, so they can go back to the host.
- Compiler counters for the host's report: blocks compiled, the time and code they took, dropped blocks reused unchanged, writes to pages with code, full buffers thrown away.

### Games and display
- FEX compiles blocks of at most 100 x86 instructions (`FEX_MAXINST=100`) in every program: a program that rewrites its own code (Java's compilers) made FEX compile whole functions again, 18 to 40 MiB of code every 10 s in Minecraft.
- Guest Vulkan presentation follows the screen's refresh rate (`MD_DISPLAY_HZ`, 120 on ProMotion iPhones) instead of 60 Hz.
- A Vulkan window that fills the X screen is shown straight from the GPU (`md_native_set_presenter`): MoltenVK gives the image's Metal texture and the app copies it into its display on the GPU, instead of four copies through the CPU and the X server.
- The X screen takes the phone's shape and full resolution (2622x1206 on an iPhone 16 Pro) unless a session chooses one.
- Minecraft: Java Edition 1.7.10 on an iPhone 16 Pro (build 157, before 120 Hz and full resolution): 60 frames a second presented (the old cap) against 27 to 31, 9 waits over 100 ms a minute against about 100, FEX compiling 1 to 6% of a core against 23 to 69%, and no crash in 6 minutes.

## Unreleased

### Core Translator and Host Runtime
- AArch64 instruction decoder and block JIT translator rewriting `svc`, `tpidr_el0`, EL1 ID registers (`mrs`), `x18`, PC-relative addressing (`adr`, `adrp`, `ldr` literal), and branches with direct block chaining and a 4096-entry indirect lookup table.
- Darwin (iOS) host backend (`host/host_darwin.c`) with dual-mapped RW/RX JIT via `mach_vm_remap`, StikDebug TXM authorization (`brk #0x69`) on iOS 26+, `TPIDRRO_EL0` TSD context lookup, and Mach exception handling.
- Linux host backend (`host/host_linux.c`) with configurable page size (`MD_NATIVE_PAGE_SIZE=16384`) to reproduce iOS 16 KiB page behavior on Linux test machines.
- 4 KiB guest memory mapping granularity on 16 KiB hosts, with code-write detection and per-page block invalidation.
- Fault handling that transitions out of guest code without touching misaligned guest stacks, logging the faulting library and offset.
- Translated code never accesses memory through `sp`: guest x16/x17 travel between blocks in the context, and scratch registers are freed by swapping them with `sp` (ADD/SUB extended register). Guest code may run with a misaligned `sp`, as pixman's NEON functions do, and real hardware faults on such an access (qemu-user does not).
- Guest crash logs add the host's exception code and the faulting word's offset in its translated block.

### Linux Kernel Interface
- 180 Linux AArch64 syscalls covering filesystem, virtual memory, processes, threads, futexes, signals, sockets (AF_UNIX, AF_INET, AF_INET6, SEQPACKET emulation), epoll/poll/select, eventfd, timerfd, POSIX timers, SysV IPC (semaphores and shared memory), and `memfd_create`.
- In-process multi-process `fork` (frozen parent with opt-in `MD_NATIVE_LAZY_FORK=1` copy-on-write snapshot) and `execve` / `execveat`.
- Virtual filesystem with symlink resolution and synthesized `/proc` (including `/proc/PID/fd`, `/proc/PID/task`, `/proc/self/maps`, `/proc/cpuinfo`, `/proc/meminfo`) and `/dev` nodes.
- Hostcall ABI (`x8 = 0x4d44`) with Darwin/Linux argument marshalling and 945 auto-generated OpenGL ES / EGL forwarding stubs (`gl/`).
- A guest `libvulkan.so.1` forwarding to the host's Vulkan (`vk/`), with X11 windows (XCB and Xlib surfaces and swapchains).
- A fork that would need more memory than the app has left fails with `ENOMEM` (iOS).

### Tooling and Repository
- Standalone extraction from Pinguin into the `pinguin` repository under the Apache-2.0 license.
- `ios/`: a test app for iPhone and iPad (self-test, Mines, GL gears over ANGLE) packaged from this repository.
- Documentation (`docs/architecture.md`, `docs/syscalls.md`, `docs/embedding.md`), GitHub Actions CI, issue/PR templates, and project site source (`site/`, not published).
