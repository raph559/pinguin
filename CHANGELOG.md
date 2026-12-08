# Changelog

The build-by-build notes up to 1.0.0 are in [`CHANGELOG.md` at the `v1.0.0` tag](https://github.com/raph559/pinguin/blob/v1.0.0/CHANGELOG.md).

## Unreleased

- Removed the test app `ios/App` (the home screen, its menus and the bench). Its code is at commit e914138.
- The shared iOS code is now in `ios/Engine/` (`PinguinEngine`, `Screen`, `FrameGen`, `KeepUp`, `AudioOut`, `Gamepad` and the rest), with no behaviour change. `Screen` has its own header, and `ScreenInstall()` makes a `Screen` the engine's Vulkan presenter.
- `ios/tools/package.py` keeps the helpers an app's packager calls (`apple_sdk()`, `ios_compiler()`, `guest_root()`, `embed_graphics()`, `mesa_digest()`) and `--check`, which compiles `ios/Engine` and the engine for iOS and writes nothing. `--version`, `--build`, `--mesa` and `--stock-mesa` are gone.
- `tools/session.py` builds the RFB client from `ios/Engine/RFB.c` instead of a path outside the repository.
- Pinguin's files in the guest root are under `/opt/pinguin`, and Mesa is built with that prefix. The guest's host name is `pinguin` and `uname` reports `6.6.0-pinguin`.
- The build cache is `~/.cache/pinguin` (`PINGUIN_NATIVE_CACHE`), with downloaded packages and images in its `downloads/`.
- `tools/host-toolchain.sh` skips the guest root when its image is missing, and `tools/bench-world/bench_world.py` writes to the cache by default.
- `tools/mesa/build-mesa.sh --release` builds the Mesa the app ships, as `mesa-pinguin-release.tar`. Its `Mesa-source.txt` lists each zink patch applied from `tools/mesa/patches/`.
- The x86 tests run as soon as the app is installed. Until Steam installs its Linux runtime, the x86 cube, the x86 halves of the Vulkan and OpenGL tests and the FEX test use Pinguin's own x86 root, which now has Debian's `bash`, `uname`, `openssl`, `python3`, `vkcube` and `vulkaninfo` in `/opt/tests` with the libraries only they use (38 MB instead of 14 MB). With Steam's runtime installed they run as before.
- The FEX test says when it skips the Unity game, and the OpenGL test says whether FEX or the x86 root is missing.
- Logs start with the app's name and version from its `Info.plist`, then the Pinguin commit (`Pinguin.version`, written by `guest_root()`). The JIT message names the app.
- Renamed the API and its tools. The header is `include/pinguin.h`. Functions and types take `pinguin_` instead of `md_` (`pinguin_native_run`, `pinguin_rfb_new`), macros and environment variables `PINGUIN_` instead of `MD_` (`PINGUIN_NATIVE_CACHE`, `PINGUIN_NATIVE_TRACE_ERRORS`, `PINGUIN_ZINK_EAGER_FLUSH`, `PINGUIN_KK_NO_ARCHIVE`), and the guest stubs' host entry points `hostcall_` instead of `mdh_`. `MDRFB` and `MDFrame` are `PinguinRFB` and `PinguinFrame`. The Linux runner is `pinguin-linux`, and log lines start with `PINGUIN` instead of `MD NATIVE`.
- The Mesa the app ships carries Mesa's per-program defaults (`share/drirc.d`) and an empty `etc/drirc`, which Mesa had reported missing.
- `steamDeckInterface` starts Steam with its Deck interface (`-gamepadui -steamdeck`) instead of the desktop one, and `steamArguments` adds arguments to the client. The session log says which interface it started.
- `steamWebHelperGPU` has Steam's web helper draw with OpenGL on zink instead of on the CPU (`-cef-disable-gpu`). The session log's Steam line says which it uses.
- Paths are resolved with one host lookup when none of their components is a symbolic link (`AT_SYMLINK_NOFOLLOW_ANY` on iOS, `openat2` with `RESOLVE_NO_SYMLINKS` on Linux, or a check per component where `openat2` is missing). The walk that reads each component and follows links runs only for paths with a link, a `..`, `/proc` or `/dev`. It had made one host `fstatat` per component for every `openat`, `faccessat` and `stat`: on iOS, Steam spent 0.4–0.8 ms in each of 3,000 such calls a second.
- The Mesa the app ships no longer offers `GLX_EXT_swap_control`, `GLX_EXT_buffer_age` and the other swap and sync extensions on a zink screen without kopper (`LIBGL_KOPPER_DISABLE`), which has none of their hooks (`tools/mesa/patches/0011`). `glXQueryDrawable(GLX_SWAP_INTERVAL_EXT)` had called a NULL function. SDL3 asks for it when it creates an OpenGL renderer, and Steam's `steamwebhelper.sh` sets `LIBGL_KOPPER_DISABLE=true`, so the web helper crashed in a loop with `steamWebHelperGPU` on.
- The program break grows, as on Linux: `brk` maps memory in the room held after the program image until it meets a mapping the guest made there. That room is 1/1024 of the host's address space, between 64 KiB and 512 MiB: 512 MiB on an iPhone that gives 512 GiB, where it was 64 KiB. Pages freed inside it stay reserved, like the low 4 GiB, so no other mapping lands there. `brk` never grew before, so glibc built its main heap from 1 MiB `mmap` islands that each ended at a hole. Steam's client gives its 48x48 window icon to `XChangeProperty` as 4-byte pixels, and libX11 reads format-32 data as 8-byte longs, twice the buffer. Near an island's end that read faulted, and the client crashed in `_XData32`. On Linux it reads on into the heap.
- `/proc/version` exists and matches `uname`. Steam read it 100 times a second while it was missing.
- A Vulkan window shown straight from the GPU also gets its last frame put into its X window once the program has drawn nothing new for 250 ms. The app shows the X screen again half a second after the last GPU frame, for the windows drawn there, and that window was empty behind them: Steam's web helper draws only when something changes, so the screen went black whenever its interface sat still. `gldepth rest` checks it on the PC.
- FEX (`tools/fex/build-fex.sh`, fork commits c3db88f47 and 3f9aa82af): the Vulkan and OpenGL thunks open the host X display from the guest's display name after translating its address below 4 GiB. Godot's exports are linked at a fixed low address and keep that name in their heap there, so the host libX11 faulted on it as the game created its Vulkan surface. FEX also stops taking a fault where nothing is mapped for a write to x86 code: it had made the page writable and retried, forever, and the game sat at 66% of a core with no window instead of crashing.
- The engine reserves one low 4 GiB aperture as it starts, for the first process that maps below 4 GiB, and an aperture a process gives up becomes that spare again. The aperture has to sit on a 4 GiB boundary: with Steam and its web helpers running, the largest hole was 7.5 GiB but held no aligned 4 GiB, so FEX could not map Upload Labs (a Godot game linked at 0x400000) and exited with 248. A process that finds no room now says so in the log.
- KosmicKrisp (`tools/kosmickrisp/patches/0015`) gives an image view whose texels are another size than its image's, which Vulkan forbids, the image's own format, with a log line naming both formats. It had passed it on to Metal, which aborted the whole app on an RGBA8 view of an R8 image. Refusing the view instead was worse: zink, which asks for such views of small R8 images in Steam's web helper, kept a null view and crashed every 30 seconds.
- `ios/Engine/Gamepad.m` asks iOS for a controller's Home, Share/View and Menu buttons each time the controller connects. iOS opened its games overlay on the PS button, so programs never saw `BTN_MODE`.
- `PinguinEngine` has `openSteamURL:` and `showSteamWindow`, for an app to drive the running Steam client. They write to `~/.steam/steam.pipe` the line a second `steam <url>`, or a bare `steam`, writes on Linux: the client's path and its arguments in single quotes, or `-foreground` alone. They return NO when no client has the pipe open. The format comes from the ARM64 client's code.
- The minute's `memory:` line counts FEX's code memory once, as its own item after the translation cache, with the size of each; it had gone to `other` (552 MB in an idle Steam session). It also names the address of the largest region left in `other`.
- `PinguinEngine` has `steamWebHelperFlags`, Chromium switches added to the web helper's, and `steamWebHelperOff` and `stopSteamWebHelper` to run Steam without its web helper: `steam/taskset` then stands in for it, started but silent, until Steam stops it.
- `PinguinEngine` has `shutdownSteam`, which asks the running client to quit through its pipe, as `steam -shutdown` does. `shutdownSteamWaiting:done:` also waits for it to quit, and `steamClientRunning` says whether a client has its pipe open.
- `startSteam` keeps Steam on a Deck update channel. The desktop interface had cleared `package/beta`, and the next start downloaded the plain `linuxarm64` client (514 MB) over the Deck one and failed to install it. A missing or other channel becomes the Deck channel whose files are installed, else `steamdeck_publicbeta`.
- `PinguinEngine` has `launchSteamGame:installDir:executable:arguments:directory:exit:`, which starts an installed game itself while the client runs, without the client's interface or its launch steps. The game gets the client's environment and display, `SteamAppId`, `SteamGameId`, `SteamOverlayGameId`, `SteamClientLaunch=1`, `SteamEnv=1` and the `STEAM_COMPAT_` paths, and runs through `compat-exec` (FEX for an x86 program). `exit` gets the game's wait status. The session log says what it started, why it refused, and when the game exited.
- `stopSteamGameWithDone:` ends the games `launchSteamGame` started, with everything they started: SIGTERM, then SIGKILL after 5 s. `steamGameRunning` says whether one runs. `pinguin_native_config` has `pid`, which gets the first process's guest pid, and `pinguin_native_signal_session()` signals every process of that session.
- `steamSignedIn` and `steamSignInChanged` follow the client's sign-in from its `connection_log.txt`. With `steamWebHelperUntilSignedIn`, the web helper runs from the start and is ended once the client is signed in and `steamui_login.txt` says the interface has finished, or 15 s after the client signed in. Started without its helper, the client never signed in: the interface starts the sign-in (`User.StartLogin`).
- `restoreSteamWebHelper` brings Steam's interface back after `stopSteamWebHelper`: the stand-in in `steam/taskset` checks its file every second, and once the file is gone it ends with status 137, as a killed helper does. The client then starts the real helper, as it does after a crash.
- `pinguin_gamepad_set_guest_input()` lets go of the guest's controller and the keys mapped to X, and keeps them still while an app's own screens use the controller. `pinguin_gamepad_set_guide_handler()` gives the Home button to the app instead of the guest's `BTN_MODE`. `pinguin_gamepad_set_listener()` reports each change of the controller, since the engine keeps its `valueChangedHandler`.
- `runSteamConsoleCommand:arguments:` passes a console command to the running client through its pipe, as `steam +<command>` does: the client hands each `+command` part of a command line it reads to its console, which runs the commands a user may type there. `installSteamApp:` uses it for `app_install`, which starts a download without the web helper. Arguments that start with `+` or `-` are refused, as the client would cut the line there.
- `installSteamApp:done:` checks that the client took the command (`ExecCommandLine` with `app_install` in `console_log.txt`). The client runs command lines from its pipe only while its interface runs: with the stand-in it read them and did nothing. When it does not take the command within 8 s and the helper is left out, the helper comes back until `steamui_login.txt` says the interface signed in, the command goes again, and the helper is left out again. The download itself runs without the helper.
- The web helper's stand-in waits by reading a pipe nothing writes to, instead of starting `sleep` every second.
- `startSteamGameSessionWithLine:attach:` starts a session for `launchSteamGame:` without the Steam client: the X server, matchbox, FEXServer and the redirects of Steam's x86 launch chain, set up as `startSteam` does. Nothing serves Steamworks in it, so a game that needs `SteamAPI_Init` to succeed quits.
- Guest Vulkan offers `VK_KHR_swapchain_mutable_format`, which the WSI already handled. zink had drawn sRGB framebuffers as linear without it (`SRGB framebuffer unsupported without KHR_swapchain_mutable_format`).
- Sessions write the device's time zone to the root's `/etc/localtime`, from the TZif data iOS keeps. Programs had run in UTC, and Unity looked for the file 37 times a second.
- OpenGL on zink over KosmicKrisp reaches 4.x. zink has every extension of 4.0 to 4.6 there but `ARB_texture_buffer_object_rgb32` (texture buffers of 3 x 32-bit texels, which Apple's GPUs read only from family 11), so Mesa stopped at 3.3 and games had no compute shaders: Unity's post-processing threw an exception every frame. `steam/x86-exec` claims the extension with `MESA_EXTENSION_OVERRIDE`; such a texture buffer fails to make, and zink logs it. The Mesa the app ships applies the override to the screen's maximum version too (`tools/mesa/patches/0012`), which `glXCreateContextAttribsARB` checks requests against: a context could not ask for more than 3.3 before.
- Guest programs run with `TZ=:/etc/localtime`, so glibc reads the time zone once. Without `TZ` it checks `/etc/localtime` on every `localtime()` call: Unity made 2,400 such checks a second, which FEX doubles with a lookup in its x86 root (7.4 s of `newfstatat` in 10 s while People Playground loaded).
- `Screen.gpuFrames` counts the frames that came straight from the GPU, and `whenNextGPUFrame:` runs a block on the main queue when the next one comes. A program drawing with Vulkan or OpenGL shows its frames there and not in X, so an app can keep its own screen up until the game draws.
- The session's `x86 code writes` line also gives the stores done in place next to protected code, the host exceptions handled each second with the exception thread's time on each, and the faults whose handler returned with the time from the fault to that return. People Playground's main thread spent half its time stopped on one store while Mono wrote its compiled methods to pages FEX protects (about 290 faults a second); these say what each costs.
- Past 32 stores within 50 ms on one host page beside x86 code FEX protects, the stores are reported to FEX as writes to that code again instead of being done in place. Each store done in place costs a host exception (about 80 us on an iPhone), and Mono writes each compiled method a byte at a time: People Playground made 6,000 such stores a second while it loaded, and its main thread spent half its time on them. FEX now releases the protected pages after one fault each, and the rest of the method is written at full speed. A few stores, as Java makes when it patches a call, are still done in place.
- `stat`, `newfstatat`, `statx` and `access(F_OK)` on a path without links use the status the path's resolution already got from its one host lookup, instead of looking the path up a second time. Unity checked its asset files about 1,000 times a second while People Playground loaded, at about 190 us each on an iPhone.
- FEX (`tools/fex/build-fex.sh`, fork commit 179e70d0a) reads the names at the top of its x86 root once, and no longer looks up there an absolute path whose first component it lacks. It tried every path in the x86 root first, so each access a game made to its own files under `/home` began with a failed lookup: People Playground's `home` lookups all failed there while it loaded. On the PC, a program that checks a missing file under `/home` 2,000 times now makes 2,200 path system calls instead of 4,222, with the same results.
- KosmicKrisp (`tools/kosmickrisp/patches/0016`) keeps the Metal pipeline archives programs use. It loads at most 64 archives and deleted the oldest written beyond that, even one a game used every session. Now the first pipeline a session takes from an archive moves that file's date to now. The archives deleted are the ones unused for longest, and the most recently used are searched first. Metal 4 has no way to merge archives or list what one holds, and a pipeline taken from an archive is not written again, so each archive keeps the pipelines first compiled in it. The log says how many archives were loaded, their size, how long loading took and how many were deleted. Each archive saved also gives the pipelines compiled and taken from archives since the last one, and the time spent searching the archives for the ones compiled.
- `launchSteamGame` gives each game low input lag as it is set when the game starts (`PINGUIN_LOW_INPUT_LAG` and zink's `flushsync`). It had taken them from the session's environment, kept from when the session started, so a change reached games only after the session was started again.
- Frame generation applies the chosen multiplier again when the rate shown changes. It had kept the factor of the moment, which a lower rate may have held under the multiplier: x4 chosen at 120 Hz, held at x3 by a 30 cap, stayed at x3 once the cap was back at 120, the game at 40 frames a second while the menu said x4.
- Without frame generation, the screen keeps refreshing at the rate a game was paced for when it started, as long as it runs (`PinguinGameShownRate`). It read the FPS cap again each time it restarted its display link (at the first GPU frame, after a second without one, and on coming back to the app), so a cap changed mid-game reached the screen but not the game: a game paced to 120 could be shown at 60 for the rest of the run.
- Translated code enters each block with two loads of guest x16 and x17 instead of one load pair. The code leaving a block stores the two registers one at a time, and a load pair that reads both spans two stores, which the store buffer cannot forward: it waited for both stores to reach the cache. That happened on every return, indirect branch and loop check, and in the profile it took 40-47% of the time in translated code from files, which covers FEX's compiler, glibc and Mesa. The check of a block that watches its own code reloads the same way.
- The session log says where startup time goes. Each sampled thread's time in FEX's code run as it is now counts as x86 code (it was "other host code"), and a line splits it by the x86 file FEX last looked up (`UnityPlayer.so`, code written at run time, ...). The engine's own code counts as Pinguin whatever the app's image is called. A `path lookups, 10 s` line gives the paths resolved with one host lookup and those walked one name at a time, with their cost and how many went through links. The fault line adds how much of the time from a fault to its handler's return went to futex waits and to other system calls.
- `pinguin_native_serve_unix()` serves a guest Unix socket path from the host: each guest `connect()` there gets a connected socket, and a host callback receives the other end. `pinguin_native_stop_unix()` stops it. No file appears at the path, so it works where an iOS container path would not fit in `sun_path`. `PinguinEngine` has `listenGuestUnixPath:accept:` and `stopGuestUnixPath:` around them, and `pinguin-linux` has `--serve-unix GUEST=HOST`, which relays each connection to a host socket.
- `steamClientDirectory` gives the session without the Steam client a guest folder for `~/.steam/sdk64`, and while its X server runs, `~/.steam/steam.pid` holds that server's guest pid, where Steamworks looks for a running client. The file goes when the session ends. A client session puts back Steam's own `sdk64` link.
- With `PINGUIN_VK_STATS`, the Vulkan WSI logs each swapchain's first acquire and first present (when the frame was rendered, and whether the app showed it), acquires that wait over a second, a window resize that puts a swapchain out of date, and a frame not rendered within 5 s.
- `jitAvailable` says without waiting whether the app can run guest programs (a debugger attached, the code memory authorised, or a program already ran). `checkJIT:` answers once the code memory reserved as the app opened is authorised or refused.
- `nanosleep` and `clock_nanosleep` hold a deadline too far to count at the largest time instead of overflowing, and refuse a negative time as Linux does. `sleep infinity` asks for the largest `time_t` of seconds and had returned at once.
- `socket(AF_NETLINK, ..., NETLINK_KOBJECT_UEVENT)` works: the socket binds, reports its netlink address and never has an event, as nothing is plugged in. Other netlink protocols still fail with `EAFNOSUPPORT`. libudev could not make a monitor without it, so SDL's HIDAPI and libusb failed to start and were started again many times a second: Steam's controller thread used 14% of a core and logged `Using udev for HIDAPI joystick device discovery` 47,000 times.
- The app root has `libusb-1.0.so.0` (`ios/tools/native_root.py`). Steam loads it with `dlopen`, not as a dependency, so the root had left it out, and Steam tried again 600 times a second.
- On iOS 26 the code memory is checked as it is reserved: a two-instruction stub runs in it. When the kernel refuses it (the debugger answered `brk #0x69` without authorising the pages), the debugger is asked once more if it is still attached, then the log says `code memory not executable: the debugger did not authorise it` and the reservation fails. Before, the first program died on its first block (host exception code 0x32) and the screen stayed black for 60 s.
- Steam's web helper launcher (`steam/taskset`) logs the environment that picks the helper's OpenGL library and driver: `LD_PRELOAD`, `LD_LIBRARY_PATH` and the `SDL_`, `LIBGL_`, `MESA_` and `__GLX_` variables.
- Steam finds Pinguin's `libvulkan` first on its library path. Its GPU topology query had found no Vulkan driver (`CVulkanTopology: failed create vulkan instance: -9`).
- Every 10 s the session log lists the six Linux system calls made most often, with the time spent in them, waiting included (`system calls, 10 s: futex 41230 x, 812 ms; ...`). `pinguin_native_syscall_report()` writes that list.
- The session log also lists the four paths opened or checked most every 10 s (`openat`, `faccessat`, `newfstatat`), with how many of those calls failed, so a program polling files shows. `pinguin_native_path_report()` writes that list.
- Files the app owns are reported as the guest user's (uid and gid 1000, what `getuid()` returns). On iOS `stat` had passed on the app's own user, 501, so PulseAudio refused the home directory ("Home directory not accessible: Permission denied") and Steam recreated `/tmp/dumps` as "not owned by us".
- Each X session logs every window title the window manager lists when it appears (`window: Steam`), so the log shows when a program's window came up. `pinguin_native_x11_window_titles()` reads those titles.
- `tools/guest-root/build-guest-root.sh` builds the AArch64 Ubuntu root from Ubuntu 26.04's packages (`packages.txt`) in Docker, and `tools/host-toolchain.sh` unpacks it. The root, and the libraries `NativeRoot.tar` takes from it, now come from stock Ubuntu: its Mesa is Ubuntu's 26.2.4, with LLVM 22.
- The guest's `libvulkan` no longer offers extensions its Vulkan header does not declare. It has no entry points for their commands: Mesa 26.2's lavapipe offers `VK_KHR_device_address_commands`, and zink 26.2 enabled it and stopped on a command it could not load. `vk/gen.py` lists the header's extensions in `vk_functions.h`.
- The guest root is unpacked again when `NativeRoot.tar` or `NativeExtras.tar` changed, which `guest_root()` records in `NativeRoot.digest`, instead of at every new `CFBundleVersion`. When only `NativeExtras.tar` changed, it alone is unpacked over the root. Apps without `NativeRoot.digest` keep the old behaviour; the first launch with it unpacks the whole root once.
- The x86 crash reporter is preloaded through FEX's `Env` option, so only x86 programs load it. ARM64 programs in an x86 session, FEX among them, had each printed that they could not preload it.

## 1.0.0 (2026-12-06)

### Linux layer

- Added `futex_waitv` (449), with cross-process futex keys on file-backed `MAP_SHARED` mappings, for Wine's `fsync`.
- `pinguin_eventfd` handles survive being passed with `SCM_RIGHTS` over `AF_UNIX` sockets, for Wine's `esync`.
- Added `process_vm_readv`, `process_vm_writev`, `preadv`, `pwritev`, `preadv2`, `pwritev2`, `rt_sigqueueinfo`, `rt_tgsigqueueinfo`, `kcmp` (`KCMP_FILE`) and the `prctl` options `PR_SET_TIMERSLACK`, `PR_GET_TIMERSLACK` and `PR_SET_VMA`. Pinguin now has 209 Linux AArch64 syscalls.
- `PINGUIN_MAX_FDS` and the guest's `RLIMIT_NOFILE` are 4096. The host's `RLIMIT_NOFILE` is raised up to 10240.
- On hosts that forbid mappings below 4 GiB (iOS, or Linux with `PINGUIN_NATIVE_EMULATE_LOW4G=1`), Pinguin backs low `MAP_FIXED` and `MAP_32BIT` mappings with a 4 GiB-aligned region, and both Pinguin and FEX translate those addresses. Non-PIE x86 programs and Mono's JIT run this way.
- Non-fixed `mmap` hints below 4 GiB are honoured inside that region.
- The address space a program sees has a power-of-two top, as on Linux, at or above the host's real top (`linux_va_top`). On an iPad without the increased memory limit, FEX had settled on 36 bits and Minecraft crashed when Java ran out of room.
- `pinguin_native_set_paused` parks every guest thread when the app leaves the foreground. Before, only Vulkan submissions stopped and iOS killed the app for using CPU in the background.
- `pinguin_native_prepare` reserves and authorises the code memory as the app opens, while a debugger is attached. Before, StikDebug could run a core flat out until iOS killed it, and the first Play then crashed.
- `setpriority` and `getpriority` map nice values to QoS classes (`QOS_CLASS_BACKGROUND` on the efficiency cores from nice 10). Added `/proc/<pid>/comm`, the nice value in `/proc/<pid>/stat`, and `/proc/stat`.
- The root has an `/etc/hosts` naming localhost and the machine.

### ARM64 translator

- Guest calls and returns use the host's return predictor: `bl` and `blr` become a host `bl` over a landing, and `ret` goes through `pinguin_lookup_ret`. Every return used to share one mostly mispredicted indirect branch.
- Host calls marked fast (`vkCmd*` and descriptor updates) are made straight from translated code (`pinguin_fast_hostcall`) instead of through the dispatcher, which Minecraft went through about 200,000 times a second. `PINGUIN_TEST_SLOW_HOSTCALLS=1` turns this off in `pinguin-linux`.
- Blocks carry fewer added words: the context arrives in `x16`, check entries take 4 words instead of 16 on 73% of the Minecraft bench's blocks, and addresses within 4 GiB use `adrp`. `PINGUIN_NATIVE_FAST_CHECKS=0` and `PINGUIN_NATIVE_FAR_ADDRESSES=1` turn the last two off.
- Fixed a literal load into `xzr`, which was translated to `ldr xzr, [sp]`.
- The profiler splits the translator's added words by kind and samples threads from 5% of a core, so Mesa's threads show up.

### x86 and FEX

- `tools/fex/build-fex.sh` builds FEX's OpenGL and Vulkan thunks and its x86 vDSO from the fork, so no x86 program needs Steam's FEX-Emu. It also builds the 32-bit `i386` thunks (`libGL-host.so`, `libGL-guest.so`, `libVDSO-guest.so`).
- Java and Minecraft run on Pinguin's own x86 root (`/opt/pinguin/x86root`, built by `tools/x86root/build-x86root.sh`): Debian trixie's glibc, X11 client libraries, ALSA and FreeType, 14 MB in all. Minecraft no longer needs Steam installed.
- FEX's loader looks for room for the stack and vDSO in large steps. Searching a page at a time took 18 and 20 s at every x86 program start in an app without the increased memory limit.
- Syscalls return through FEX's dispatcher, so a thread asleep in one no longer holds a code buffer. In Minecraft that had pushed FEX onto its own memory after 17 minutes, at 24 fps instead of 46.
- Resuming into FEX's code goes through a per-thread trampoline instead of a second host exception.
- FEX's 192 MiB code buffer fits in the JIT pool. It used to fall back to 96 MiB, fill it every few minutes and freeze for 209 to 423 ms while it recompiled.
- FEX compiles without holding its code invalidation lock, so a write to x86 code no longer waits for every compile in flight.
- `FEX_DISABLEL2CACHE=1` drops the 256 MiB L2 lookup tables (16 MiB per thread is left), and smaller `rpmalloc` spans keep 16 MiB instead of 512 MiB. x86-64 programs with 26 or more threads now fit beside Steam in iOS's 64 GiB address space.
- The Vulkan and OpenGL host thunks translate guest pointers below 4 GiB.

### Graphics

- KosmicKrisp, built from Mesa in `tools/kosmickrisp/`, is the only Vulkan driver, and MoltenVK is removed. In the Minecraft bench at 120 Hz on an iPhone 16 Pro, KosmicKrisp averaged 117.8 fps against 118.1 on MoltenVK.
- On KosmicKrisp, zink converts quads and triangle fans on the CPU and uses the first vertex as the provoking vertex, so it no longer breaks Metal render passes with compute work. As with MoltenVK, a flat-shaded face can take another vertex's value.
- Zink uses descriptor pools instead of push descriptors (`PINGUIN_ZINK_PUSH_DESCRIPTORS=1` brings them back). It no longer sets the image usage bits that turned off Apple's lossless framebuffer compression.
- KosmicKrisp keeps a Metal 4 binary archive and Mesa's disk shader cache between runs. On a warm start of Upload Labs (Godot 4.7.2), 190 `vkCreateComputePipelines` calls took 43 ms, against 375 ms on MoltenVK.
- KosmicKrisp's permanent scratch heap is 8 MiB instead of 128 MiB (`KK_HEAP_SIZE_MB` overrides it). It also caches up to 256 `MTLLibrary` objects and keeps 64 archive slots instead of 12.
- KosmicKrisp batches command buffers per `vkQueueSubmit`. Under zink at 120 fps that cut Metal 4 commits from 719 to 240 a second.
- Added `VK_EXT_transform_feedback` to KosmicKrisp, which lifts zink to OpenGL 3.3 core on the iPhone 16 Pro (Apple9) and 4.6 core on Apple11 and later. It also covers D3D10/11 stream output in DXVK.
- An unsupported `VkFormat` returns `VK_ERROR_FORMAT_NOT_SUPPORTED` instead of crashing the app.
- Swapchains offer `VK_FORMAT_B8G8R8A8_SRGB` as well as `VK_FORMAT_B8G8R8A8_UNORM`, which Unity, Godot, DXVK and vkd3d-proton look for when they render in linear colour. The presenter reads sRGB images through a texture view, with no copy.
- Every OpenGL session starts Mesa with `force_glsl_extensions_warn=true`, so GLSL that uses extensions without asking for them compiles.
- Zink's render pass tracking (`ZINK_DEBUG=rp`) is on in every session, so passes don't load or store attachments for nothing.
- Mesa uses one presentation semaphore per swapchain image, so zink can submit the next frame while Pinguin waits for the previous one.
- The engine releases the Vulkan objects a guest leaves behind at exit. Three runs in one app process on an A16 iPad used 893, 788 and 788 MiB after Stop, against 1,220, 1,922 and 2,447 MiB before.

### Display and frame generation

- Windows can be resized during a session. `pinguin_native_x11_resize` resizes the X screen through RANDR, Vulkan swapchains return `VK_ERROR_OUT_OF_DATE_KHR` when the window changes size, EGL window surfaces follow the window, and the RFB client handles `DesktopSize`.
- A session in landscape uses the whole display, past the safe area.
- Render scale has presets named after DLSS's: Native 100%, Ultra Quality 77%, Quality 66.7%, Balanced 58%, Performance 50% and Ultra Performance 33.3%.
- A frame rendered smaller than the screen is scaled with MetalFX (spatial), FSR 1.0 (EASU and RCAS in one compute dispatch), a contrast-adaptive sharpen pass before the display's stretch, or the display's stretch alone. MetalFX and FSR write at most 75% of the display's width and height (1966x904 on an iPhone 16 Pro).
- The Metal presenter generates frames between the game's frames from the motion it finds between them (`FrameGen`), with x2, x3, x4 and auto multipliers and three presets (Performance, Balanced, Quality). It works on 60 Hz screens too, and the multiplier never takes the game under 10 fps (`PinguinFactor`).
- The motion search reaches 288 px. A made frame that matches badly is replaced by the later game frame.
- Balanced takes 1.35 ms per made frame, back to back, at 1310x602 on an iPhone 16 Pro.
- The shown rate can be the screen's, 80, 60 or 30 a second, and with frame generation the game is paced to that rate divided by the multiplier (`pinguin_native_set_pace` changes the pace while it runs). With made frames off, the game is paced to the shown rate.
- Frame pacing spaces frames evenly when the rate divides the screen's refresh (60 on 120 Hz is 16.7 ms each), and the presenter no longer holds a game under its own rate.
- Zink presents on the game's thread (`ZINK_DEBUG=rp,flushsync`), and the app asks the game to start a frame later when shown frames queue up (`pinguin_native_delay_pace`). With x2, a game frame now reaches the screen in 43.9 to 54.6 ms instead of 51 to 68 ms.
- `KeepUp` fills idle GPU time with small spin work so iOS keeps the GPU clock up, aiming at about 92% busy and filling more while the game misses its pace.
- The HUD overlay shows FPS, frame intervals, process RAM, GPU time and thermal state, with 30 s graphs.

### Sound and controller

- ALSA mixes up to 16 streams in software into the 48 kHz stereo output. A second open of `/dev/snd/pcmC0D0p` used to fail with `EBUSY`.
- Fixed a deadlock on iOS where the ALSA readiness socket blocked in `send(..., MSG_DONTWAIT)` and the program could not exit. The internal socketpairs (sound, gamepad, eventfd, timerfd) stay `O_NONBLOCK`.
- The controller switches faster between menu (pointer free) and game (pointer captured), and needs two probes in a row before it leaves captured mode, so a jump no longer turns into a click.
- Fixed stuck mouse buttons on those switches and on focus loss, and added `pinguin_native_x11_pointer_buttons`, a stuck-button watchdog and trigger rest calibration. Controller state is released when a session stops.

### Steam

- Steam's Play button starts x86 games. `core/loader.c` dispatches x86-64 and i386 ELF files to an interpreter as `binfmt_misc` does (`pinguin_native_set_x86_interp`, `PINGUIN_NATIVE_X86_INTERP`) and redirects `execve` by path suffix (`pinguin_native_add_exec_redirect`, `PINGUIN_NATIVE_EXEC_REDIRECT`).
- `steam/compat-exec` unwraps Valve's `fex-compat-tool`, the Steam Linux Runtime entry points and `pressure-vessel-wrap` without changing Steam's files on disk. `steam/x86-exec` sets up Pinguin's FEX, the thunks, Mesa, ALSA and the virtual Xbox 360 pad.
- `steam/x86-exec` links `$STEAM_COMPAT_DATA_PATH/fex-emu/Server` to Pinguin's `FEXServer` directory and removes Valve's stale `Config.json` there.
- A Steam session assembles `SteamLinuxRuntime_4` into `/home/deck/.fexroot` when it is installed, and falls back to `/opt/pinguin/x86root`. `FEXServer` stays up for 24 hours of idle time instead of 60 s.
- The ARM64 translation cache is 288 MiB instead of 112 MiB on devices with 6 GiB or more, so Steam and `steamwebhelper` stop thrashing it.
- While a game runs, a small `renice` binary demotes `steamwebhelper` (nice 19) and `steam` (nice 5), and restores them when it exits.

### Minecraft and the bench

- Outside the bench, Minecraft runs `mc1710/launch-play.json` when it exists (OptiFine and shader packs), and `launch.json` otherwise.
- The JVM uses G1GC, with a heap that scales with the device (2048 MiB on 8 GB devices, 1536 MiB on 6 GB, 768 MiB otherwise) and a Minecraft RAM picker that goes up to the app's Jetsam limit. `launch.json` and `launch-play.json` can set `memoryMB` and `jvmArgs`.
- The bench plays Pinguin Port, a Minecraft 1.7.10 map built by `tools/bench-world/bench_world.py`, and logs FPS, waits over 100 ms, GPU and CPU time, FEX compiles and syscalls for each scene.

## 0.3.0 (2026-12-01)

- The CPU runs FEX's generated code directly instead of through Pinguin's translator (`PINGUIN_NATIVE_FEX_JIT=native`). Only FEX's own C++ is still translated. In Minecraft, FEX's compiling went from 23 to 69% of a core to 1 to 6%.
- Pinguin hands FEX its code memory through a private syscall (`0x4d46`). The region the debugger authorises at start is split into 112 MiB for the translator and 272 MiB for FEX.
- `fork` saves and restores FEX's code memory. A child used to compile into its parent's buffers.
- Threads can be made to leave FEX's code (`SIGPWR` on Linux, `thread_set_state` on Darwin).
- `PINGUIN_NATIVE_JIT_DUAL=1` reproduces iOS's separate write and execute views of code memory on a PC.
- In the FEX fork, code buffers come from the host, start at 128 MiB, and calls from FEX's code to FEX's functions and to host thunks go through thunks. Minecraft used to leave FEX's code by a fault some 30,000 times a second.
- FEX compiles blocks of at most 100 x86 instructions (`FEX_MAXINST=100`). Java's compilers had FEX recompiling 18 to 40 MiB of code every 10 s.
- Guest Vulkan presentation follows the screen's refresh rate (`PINGUIN_DISPLAY_HZ`, 120 on ProMotion iPhones).
- A Vulkan window that fills the X screen goes straight from the GPU to the display (`pinguin_native_set_presenter`) instead of through four CPU copies.
- The X screen takes the phone's shape and full resolution (2622x1206 on an iPhone 16 Pro).

## Before 0.3.0

- Pinguin became its own repository, under the Apache-2.0 license.
- AArch64 block translator that rewrites `svc`, `tpidr_el0`, `mrs` of EL1 ID registers, `x18` and PC-relative addressing, with direct block chaining and a 4096-entry indirect lookup table.
- Darwin host backend with dual-mapped RW/RX JIT memory (`mach_vm_remap`), StikDebug's `brk #0x69` authorization on iOS 26 and later, and Mach exception handling.
- Linux host backend with `PINGUIN_NATIVE_PAGE_SIZE=16384` to reproduce iOS's 16 KiB pages.
- 4 KiB guest mappings on 16 KiB hosts, with code-write detection and per-page block invalidation.
- Translated code never accesses memory through `sp`, so guest code can run with a misaligned `sp`, as pixman's NEON functions do.
- 180 Linux AArch64 syscalls, in-process `fork` (`PINGUIN_NATIVE_LAZY_FORK=1` for a copy-on-write snapshot) and `execve`.
- A virtual filesystem with a synthesized `/proc` and `/dev`.
- Hostcall ABI (`x8 = 0x4d44`) with 945 generated OpenGL ES and EGL stubs (`gl/`), and a guest `libvulkan.so.1` forwarding to the host's Vulkan (`vk/`).
- A test app in `ios/` (self-test, Mines, GL gears over ANGLE).
- Docs in `docs/` and CI on GitHub Actions.
