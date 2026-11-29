# Pinguin roadmap

State on 2026-11-29, build 99.

## Goal

Run ARM64 Linux programs natively on iPhone, without a virtual machine, as an engine an app can embed. The product it serves is a SteamOS-like iPhone app: a Steam library on the phone, with games that run.

## Where it is

Verified on an iPhone 16 Pro (iOS 27.2.1, LiveContainer with StikDebug JIT):

- Valve's ARM64 Linux Steam client signs in, shows its interface, downloads and installs games.
- Pressing Play runs Steam's launcher, which stops in the first compatibility tool (below).
- FEX, as installed by Steam, runs x86-64 programs inside Pinguin with the Steam Linux Runtime assembled on the phone: its `uname`, bash, a program started by bash and OpenSSL, and small programs of ours (app button "FEX test", build 54).
- Mojang's x86 Java 8 runs under FEX, its compiler included, and starts programs (build 95, a probe of ours).
- Memory use reaches about 3.5 GB before any game.
- The Linux screen fills the display in landscape (build 45; not yet confirmed in detail).

The first game tried is a Unity title with a Linux x86-64 build. Steam launches it as:

```
FEX-Emu/fex-compat-tool  ->  SteamLinuxRuntime_4/_v2-entry-point  ->  game.x86_64
```

FEX-Emu (installed by Steam itself) translates x86-64 to ARM64. The runtime is Valve's container of PC Linux libraries.

## What blocks a game, in order

| # | Blocker | Size | Confidence that it can be solved |
|---|---------|------|----------------------------------|
| 0 | `fex-compat-tool` runs `/usr/bin/printenv` (added in build 46) | Done | |
| 1 | FEX inside Pinguin runs a position-independent x86-64 program with PC libraries (build 51, verified) | Done | |
| 1b | Steam's runtime is stored unassembled; the app now builds it from its manifest (build 52, verified) | Done | |
| 2 | FEX expects a PC Linux root with graphics drivers in `/usr/share/guestos/fex-mesa` (part of SteamOS) | Medium | Probable |
| 3 | Programs that must load below 4 GiB cannot (see below) | Large | Plausible, unproven |
| 4 | The runtime container needs namespaces and mounts, which Pinguin does not provide | Medium | Probable |
| 5 | Games need OpenGL or Vulkan: Vulkan runs a game; OpenGL (through zink) draws on the iPhone with a working depth test; no game uses it yet | Large | Probable |
| 6 | Speed (two translators stacked), memory, audio, controller input | Ongoing | Unknown until a game runs |

### The low-address limit

iOS reserves the low 4 GiB of every app's address space. Verified: Pinguin refuses ARM64 programs linked at a fixed low address, and this game's executable is a fixed-address (non-PIE) x86-64 image loaded at `0x200000`.

FEX-2607 maps a fixed-address program at its linked address, with no offset and no option for one (its ELF loader and configuration; its memory layer was not read). So it cannot load such a program as is. 32-bit games need low addresses throughout. Windows games through Wine are expected to hit the same limit, because Windows programs expect memory below 4 GiB.

For the first game the limit is narrow: its `x86_64` executable is Unity's launcher, 369 bytes of code that call `PlayerMain` in the position-independent `UnityPlayer.so`. Build 55's FEX test starts the game without graphics through a position-independent copy of that launcher (`selftest/unity_launcher.c`), from a folder of links beside the game, leaving the game's files unchanged. It also checks whether iOS maps anything below 4 GiB by any method, and what an x86 program asking for `MAP_32BIT` memory gets (the game's scripts run on Mono). This would cover Unity games of this launcher shape only.

Build 55 on the iPhone: iOS maps nothing below 4 GiB (`vm_allocate` and a fixed `mmap` are refused at every address tried; the first region starts above 4 GiB). The `MAP_32BIT` check froze: since build 54 the layer answered `EEXIST` in that range, and FEX looks for low memory one page at a time while told so. Build 56 answers `ENOMEM` there, which ends FEX's search at once; the freeze also skipped the game check.

Build 56 on the iPhone: x86's `MAP_32BIT` request is refused at once, and the game starts. Through the replacement launcher, `UnityPlayer.so` loads and begins starting Mono, then crashes on a null address 0.4 s in, right after two refused mappings below 2 GiB with execute permission: FEX's emulation of Mono's `MAP_32BIT` code memory. Build 57 preloads a small x86 library that drops the flag (`selftest/no_map32.c`); Mono runs with code anywhere on macOS, which has no such flag. Checked natively on a PC; not yet run on the iPhone. That this was the only cause of the crash is not verified.

Build 57 on the iPhone: with that library preloaded, Mono starts, the game preloads `libsteam_api.so` and then stops without a word, until the 120 s limit kills it. Its last call was `futex(FUTEX_UNLOCK_PI)`, which is how glibc asks whether priority-inheritance locks exist; the layer answered `ENOSYS`. Build 58 adds those futex operations and `sched_get_priority_max`/`min` (tested on the PC; not yet run on the iPhone). That the missing lock was why it stopped is not verified.

Build 58 on the iPhone: the game's engine starts. Unity 2020.3.1f1 initialises with its null graphics device, writes its preferences folder, finds no sound card and continues without sound, then logs `Begin MonoManager ReloadAssembly` (loading the game's C# code) and nothing more until the 120 s limit. Whether it is slow or stuck there is not known; build 59 records activity every 10 s, what each thread waits on, and allows 240 s.

Build 59's activity reports showed it stuck, not slow: 3 to 5% of a core, no new code, and the main thread in `rt_sigsuspend`. The cause found in the code: `tgkill`, which `pthread_kill` uses, sent its signal to the whole process, so another thread could take the pause meant for one, as Mono's garbage collector does to each thread (that this was what the game waited on is not verified). Build 60 delivers it to the named thread.

Build 60 on the iPhone: the game's C# assemblies load (`Completed reload, in 1.123 seconds`), then Mono stops on `(((guint64)(addr)) >> 32) == 0` in `tramp-amd64.c`. Mono's Linux build expects its code below 4 GiB (`MONO_ARCH_NOMAP32BIT` is only defined elsewhere), so dropping `MAP_32BIT` was not enough. It fails where calls between its code pieces do not fit a 32-bit displacement (`mono_arch_patch_callsite`, Unity's `unity-2020.3-mbe` source). Build 61 places that code within 512 MiB of Mono itself and the layer uses a preferred address for small mappings, as Linux does (tested on the PC).

Build 61 on the iPhone: past the assertion, the assemblies reload and the game runs at a full core for about 40 s (1.2 GB footprint), then Mono gets `SIGILL` at x86 address `0x7cc59910`, which matches the low 32 bits of an address in the mapped ranges near `0x77c0000000`: Mono truncates code addresses in more places than calls (an inference from the address). So Unity's Linux Mono needs real low addresses; keeping its code close is not enough. The app then died without a crash report, right after Mono's crash handler printed its stack, where it forks to run a debugger: the layer's fork copies all the parent's writable memory. That the fork killed the app is not verified. The dump also showed a thread in the dispatcher's linear search of the memory map (`code_readable`), a likely cost at a million lookups a second.

A general answer would be in the layer: back addresses below 4 GiB with memory elsewhere, translating them in system calls and in each instruction that faults on one. That is a large job, not started.

## FEX findings

What FEX (FEX-2607) needed from the layer, each found on the iPhone or the PC:

- `personality`, and the area past a program's break held free (iOS places mappings upward; FEX claims that page).
- Its helper `FEXServer` started first. FEX would start it by forking without exec, which the layer cannot do.
- Faults reported as Linux reports them. FEX uses acquire/release accesses for x86 memory ordering, repairs the misaligned ones from a `SIGBUS` (`BUS_ADRALN`) handler, and needs the faulting instruction's address. iOS delivers these as Mach code `0x101`.
- `openat2` with `RESOLVE_IN_ROOT`, which it uses for every file of its x86 root. That flag keeps symbolic links inside the root, so a root cannot be made of links to files elsewhere.

The Steam Linux Runtime on the phone is stored unassembled (verified against its manifest, `usr-mtree.txt.gz`): none of its 944 symbolic links exist, the loader's `lib64/ld-linux-x86-64.so.2` among them, and 608 files with names the store cannot hold sit under hashed directories. A program that needs a library through a link (`bash` needs `libtinfo.so.6`) requires the manifest to be applied first. It is believed, not verified, that Steam's own tools do this when a game starts.

Build 52 assembles the whole runtime from its manifest into the FEX test's x86 root (`ios/App/RuntimeRoot.c`): real directories, APFS clones of the files and the links as listed. Verified on the iPhone: 874 directories, 944 links and 6756 files, all cloned, in 1.9 s, and the runtime's bash runs from it.

Build 52 also showed two gaps, fixed in build 53: a program could not start another, because FEX does so by running `/proc/self/exe`, which the layer could not execute; and iOS answers `EPERM` when asked whether a file in the app's data may be executed, so the layer now answers from the file's mode.

On build 53 the second program started and its FEX then failed while sizing the address space. Every guest process shares the host's address space, so it found its parent's x86 stack at the top and was told `ENOMEM`, where Linux says `EEXIST` for something in the way. Build 54 answers `EEXIST`, and all six FEX checks pass on the iPhone. The shared address space may surface again: a fixed mapping cannot replace another process's memory, and a FEX started by another looks for its x86 stack below its parent's one page at a time (the check that starts a program from bash took 7.4 s on build 54, against 0.2 s for bash alone). Build 55 no longer reports each refused page and takes 1.1 s, of which 0.33 s saves the parent's 1.9 GB of writable memory and 0.45 s compares it back.

Of the 237 programs in the runtime's `bin`, one loads at a fixed low address: `python3.13`.

## Graphics (current work, chosen on 2026-11-29)

Found before starting:

- Steam's FEX ships thunks (`HostThunks`, `GuestThunks`, `ThunksDB.json`) for Vulkan, OpenGL, EGL, DRM and Wayland: x86 graphics calls can run as ARM64 calls. The Vulkan one works inside the layer (step 3); the others have not been run.
- The UTM release already downloaded for ANGLE also contains `MoltenVK.framework` (Vulkan on Metal), the Vulkan loader and KosmicKrisp (Mesa's Vulkan on Metal).
- The Steam Linux Runtime contains `vulkaninfo` and `vkcube`, so graphics can be tested without a game.
- The app's Linux system has Mesa's OpenGL and LLVM but no Vulkan loader.
- MoltenVK (1.4.2 in that release) exports every function itself, so the app links it without a loader.

Steps, each checked on the iPhone:

1. An ARM64 Vulkan driver in the layer that passes calls to MoltenVK through hostcalls, as `gl/` does for OpenGL ES; guest pointers are valid host pointers in the shared address space. Check: list the iPhone's GPU. **Done in build 62** (`vk/`): `vkprobe` lists "Apple A18 Pro GPU" (125 device extensions, 2D images up to 16384) and the GPU fills a 64 KiB buffer that the guest reads back. It asked for Vulkan 1.1 and the device reported 1.1; nothing newer has been tried.
2. Presenting: window surfaces and swapchains for the X screen, copying frames as `eglSwapBuffers` does. Check: an ARM64 spinning cube on screen. **Done in build 63** (`vk/guest_wsi.c`): Ubuntu's `vkcube` spins in a 360x360 window, looking right to the user, at a steady 53 frames a second over about 35 s (presentation is capped at 60). Not handled: window resizes, Wayland, other formats and present modes. Submitting on one thread while acquiring on another, also unhandled then, is since build 74. Whether MoltenVK's calls leak memory on guest threads over a long session has not been measured.
3. x86 through FEX's Vulkan thunk. Check: the runtime's `vkcube` on screen. **Done in build 67**: Steam's x86 `vkcube` under FEX spins on screen, looking right to the user, at about 53 frames a second for about 15 s, and an x86 build of our `vkprobe` lists the GPU and has it fill a buffer. FEX's host side opens its own ARM64 X connection and loads our `libvulkan` from `LD_LIBRARY_PATH`; it is switched on with `FEX_THUNKCONFIG`, `FEX_THUNKHOSTLIBS` and `FEX_THUNKGUESTLIBS`. Steam's `vulkaninfo` crashed until build 68: right after creating its instance it calls `vkCreateDebugReportCallbackEXT` without checking that it got it, since a Linux loader always provides it; the guest library refused it. Since build 68 the debug extensions are the library's own and `vulkaninfo` reports "Apple A18 Pro GPU", Vulkan 1.4.334, driver MoltenVK (our check had asked for 1.1, which is probably why it reported 1.1). Programs Steam starts do not get the thunk yet. Build 69 has the 1.4 headers (`vulkaninfo` and our checks still pass) and preloads `selftest/x86crash.c` into the x86 programs it runs: on the iPhone a program that calls address 0 on purpose reports its caller by module and offset.
4. A native Linux game that uses Vulkan, without Mono (to be chosen). **First game running in build 70**: Upload Labs, installed by the user through Steam on the iPhone, a Godot 4.7.2 game. Its program is the official engine linked at 0x400000, which iOS never gives, with the game's data appended, so `tools/build-godot.sh` builds the same engine position independent and the "Godot game" session runs the game's own data on it under FEX, through the Vulkan thunk. It starts without Steam (Steam calls fail, as on a PC without Steam), shows its tutorial on screen, and after loading draws about 44 to 57 frames a second at 854x480 (about 1.2 ms a frame to copy and send). The app's footprint rose to about 3.5 GB and levelled there over this short run. This is a Godot workaround, not a fix for fixed-address programs. Not yet: sound, launching from Steam, Steam features, a longer session.
5. OpenGL games: Mesa's zink (OpenGL on Vulkan) over the same driver. **On the PC only**: ARM64 `glxgears` draws on lavapipe and `glxinfo` reports OpenGL 4.6 and OpenGL ES 3.2. Two fixes were needed in `vk/`: functions a Linux loader does not export, and `vkGetDeviceProcAddr` handing out functions of extensions the device had not enabled, which crashed zink. Without DRI3 in the X server, GLX also needs `LIBGL_KOPPER_DRI2=1`. That was found by running the app's own Linux system with the PC's GPU reported as a real one, since `LIBGL_ALWAYS_SOFTWARE` takes another path. Build 74 adds an "OpenGL" session that tries it on MoltenVK, as ARM64 programs and then as x86 programs through FEX's OpenGL thunk. On the iPhone (build 74), ARM64 `glxinfo` names zink on the Apple A18 Pro GPU with OpenGL 3.1 and OpenGL ES 3.1; `glxgears` then had a pipeline refused, and binding the empty handle crashed the whole app inside MoltenVK. From build 75 only that program stops, and MoltenVK's reason is kept in `NativeHost.log`. Build 75 found why: the MoltenVK taken from UTM's release (not the official one; it adds `nullDescriptor`, transform feedback and geometry shaders over mesh shaders) writes a shader that does not compile when `robustBufferAccess2` is enabled and a list of uniform buffers is indexed, as zink does. The same run showed x86 `glxgears` getting as far as the ARM64 one through FEX's thunk; x86 `glxinfo` failed with `GLXBadFBConfig`, unexplained. From build 76 zink is not offered the feature, and **ARM64 `glxgears` draws on the iPhone at 60 frames a second** (302 frames in 5 s) without the driver's geometry shaders. With them it still draws nothing: the driver writes a second shader that does not compile (an undeclared identifier). From build 77 zink is not offered geometry shaders, and **on the iPhone both `glxgears` draw: the ARM64 one at 58 to 60 frames a second and the x86 one, under FEX through its OpenGL thunk, at 60** (presentation is capped at 60), with no error from the driver. x86 `glxinfo` failed with `GLXBadFBConfig` up to build 79: FEX's OpenGL bridge talks to the X server over a connection of its own, which never hears the program's error handler, so a refused request (here, presumably, asking for a newer OpenGL than 3.1) ended the program. From build 80 such a refusal is logged and the program carries on; checked on the PC with an ARM64 stand-in only. OpenGL is 3.1 at most there, which many games are too new for. Not yet: any game, or programs Steam starts, which get neither thunk.

**The depth test did not work on the iPhone up to build 78**: a screenshot of `glxgears` showed far surfaces drawn over near ones. Build 78's log showed why: zink drew with no depth attachment, and creating an offscreen depth buffer reported `GL_OUT_OF_MEMORY`. The phone's MoltenVK offers host image copies, zink then asks for them on depth images too, and MoltenVK cannot make those; Mesa says so in its own source and works around it only when built for Apple systems, which our Linux Mesa is not. From build 79 zink is not offered host image copies. **On build 79 the iPhone passes `selftest/gldepth.c`** (on screen and offscreen; a 32-bit float depth buffer), ARM64 and x86 `glxgears` draw at 60 frames a second, and the user says they look right. Vulkan programs that ask for host copies on a depth image themselves would meet the same limit; none is known to.

Also seen: iOS killed LiveContainer for using 95% of a core over 51 s (its limit is 80% over 60 s), at a time a gears session was running and was probably in the background. Nothing pauses the guest when the app is left. 

Found on the way and not fixed: a Rust program cannot start another on the iPhone (Ubuntu's `timeout` panics). Darwin has no `SOCK_SEQPACKET`, and the datagram socket standing in for it gives no end-of-file when the other end closes, which Rust waits for.

Also since build 70, checked on the PC only:

- Sound and a game controller. Programs play through ALSA into a device of the engine's, which the app feeds to the iPhone; a controller paired with the iPhone drives a virtual Xbox 360 pad (`/dev/input/event0`). With the app's own Linux system on the PC, a tone played through ALSA arrives whole, and SDL2 and SDL3 (which Godot builds in) open the pad as an Xbox 360 controller and read a button and a stick. **Sound works on the iPhone** (build 79, the user, playing Upload Labs, an x86 program under FEX). The controller has not been tried there.
- In that session, opening the notifications left the screen black: iOS refused the game's next graphics work as coming from the background, MoltenVK declared the device lost, and Godot crashed. From build 81 guest queue submissions wait while Pinguin is not in front (`md_native_set_gpu_paused`), and on build 82 the user confirms that the notifications no longer crash the game. Nothing else of the guest is paused, and OpenGL ES through ANGLE is not held.
- **Upload Labs' start (build 82, timed on the iPhone): about 95 s** to a smooth picture: 7 s before the game runs (4.5 s of it reserving the translation cache), 18 s loading the engine under FEX on one core, then loading, with the 384 MB cache filling twice and at least 10 s nearly idle late on (waiting for something unknown). Translating took 1 to 3% of a core; writes into pages holding translations cost 13 microseconds each (`tests/guest/churncost.c`), up to 12,000 a second. The dispatcher also took the process's lock and scanned its mappings on every exit, up to 1.1 million a second across threads; from build 83 it does so only for a pc without a translation, and pages that lose read and execute access have theirs retired. On build 83 the same start reached the end of mod loading at 70 s (88 s on build 82) and the first frames at 71 s (90 s), and full speed at about 89 s (95 s); the idle stretch did not come back. One run of each, so the gain is likely but not established. The first 24 s did not change. Build 84 tried FEX without its imitation of x86's memory ordering (`FEX_TSOENABLED=0`): no crash, loading no faster (engine 20 s against 17, the rest 46 s against 46) and play at the 60 frame cap either way, so it was taken out again. That run also spent 18.5 s reserving the translation cache, against 4.4 s before (1.7 s on build 79); why it varies so is not known.
- Three translator faults around programs that patch their own code, as FEX does. They were found while looking into a freeze of Upload Labs on build 72: two crashes inside FEX's memory allocator, whose free list held code bytes, then a deadlock. **The cause of the freeze is not known**; these fixes may not be it.

Later: the low-address limit for Mono and fixed-address games, and FEXServer's daemonizing fork.

Since build 62 a fork that would need more memory than iOS still allows the app fails with `ENOMEM`. On the iPhone the limit is reported: FEX's fork of 1879 MiB went through with 5632 MiB left, and the x86 test's stages 1 to 7 still pass. A refusal has only been seen on the PC, and that such a fork is what killed the app after Mono's crash is a guess. In that run the Unity game was cut off at 45 s without reaching Mono's `SIGILL`, and the app stayed up.

Watch the address space: FEX alone reserved about 1 GiB for the hello program, and Steam's web helper already holds most of the roughly 64 GiB the iPhone leaves.

**Minecraft: Java Edition 1.7.10** is the next game to try (the user owns it), as a Linux PC runs it: Mojang's x86 Java 8 and the game's own x86 libraries under FEX, no community ARM builds. It draws with OpenGL 2.1, which zink offers there. Build 85's Java check failed before Java started: Mojang's `java` program is linked at 0x400000, which iOS never maps (FEX: `MapFile ... failed, 12`). From build 87 a position-independent copy of that launcher runs instead (`selftest/java_launcher.c`; everything is in the JRE's `libjli`/`libjvm`, which are untouched); it runs the probe on an x86 PC. On the iPhone (build 87) the JVM then started and stopped at mapping the directory of `rt.jar`: shared and read-only at a 4 KiB offset, which Pinguin refused on 16 KiB pages. Build 88 serves such mappings with a copy, and ran `java -version` and the probe interpreted. Compiled Java rewrites its own code; FEX sees that through 4 KiB write protection, which Pinguin could not give on 16 KiB pages (build 88 spun; build 90 ran it only with FEX's full code checks, far too slowly: 4.8 s for a step that took 0.3 s interpreted). A started program was refused (fork would have copied 23 GiB); build 89 tried `MD_NATIVE_LAZY_FORK=1`, which broke Java's memory and was taken out. Build 91 made the protection exact and let fork skip memory never written, but crashed LiveContainer at the first program start (fork asked the host about 4 KiB-aligned ranges). **On build 92 the compiled probe passed on the iPhone with FEX's normal checks, and fork worked** (144 to 188 MiB copied in about 0.4 s). The program it started, `/usr/bin/true`, still died with a SIGSEGV: a write was refused in memory it may write, and FEX's handler then crashed because the child had no signal stack. Build 93 gives a fork child its parent's signal stack: on the iPhone FEX's handler then runs, and the log shows the refused host page has no access at all although the program's map makes part of it writable, so the child faults forever. The PC does not reproduce it. Build 94 recorded the changes that take access away: only the heap's first reservation did. The cause: the child grows its heap with `mprotect`, and Pinguin noted that without opening the shared host page, to spare the parent. Build 95 opens such pages for the child, keeping what they held, and gives the parent its contents and protection back. **On build 95 the whole Java check passed on the iPhone**: `java -version`, then the probe interpreted and compiled (FEX's normal code checks), with threads, garbage collection and starting a program (exit 0; 1.2 s interpreted, 3.8 s compiled). Minecraft's first run (build 95) stopped 7 s in: SIGILL in Java's compiled code, without Java's own report because the preloaded x86 crash helper took the signal over; build 96 leaves the helper out of that session. Java then reported a SIGSEGV at a plain `ret` in its compiled code: FEX's shadow return stack has a 4 KiB wall at each end, neither of which held on 16 KiB pages, so FEX ran past it. Build 97 places that stack so the walls hold: **on the iPhone Minecraft then started** (player set, OpenGL 2.1 on zink, Vulkan swapchain) and stopped while loading resources: MoltenVK refused a fragment shader whose texture coordinate zink had split into two inputs at one location. Build 98 merges such inputs before MoltenVK sees them (`vk/merge_inputs.c`, checked on the PC with spirv-val). Its two runs crashed earlier, in different methods Java had compiled. Found by reading: an instruction using x18 runs with two registers borrowed, and a fault in it never gave them back (`selftest/borrowed.c` reproduces it on the PC). Build 99 fixes that; it has not run on the iPhone yet, so neither has the graphics change. FEX's 4 KiB guard at the end of its own code buffers has the same weakness. Starting a program matters to Minecraft (LWJGL 2 runs `xrandr`). Known ahead: three translators stacked (Java's, FEX's, Pinguin's), and looking around in the game needs relative pointer motion, which the input path does not send.

## Device tooling

`ios/tools/device.py` installs a build over the app in LiveContainer, asks the app to run a test as it opens and fetches the log. Pinguin still has to be tapped on the phone: starting it from the PC with JIT has not worked, because LiveContainer patches and signs a changed app only on a tap.

## Open problems in the engine and app

- A crashed Steam web helper cannot restart: its 32 GiB reservation no longer fits. Holding freed ranges caused out-of-memory and was reverted (commit 349027c).
- The Steam updater's progress window does not draw.
- One thread translates at a time; lookups of translated code no longer take the lock.
- A fault inside an instruction the translator expands into several leaves some registers holding the translation's own values.
- Pinguin does not sandbox guest programs.
