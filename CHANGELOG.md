# Changelog

All notable changes to Pinguin are documented in this file.

## 0.3.0, later builds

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
- zink's render pass tracking is on for every zink session (`ZINK_DEBUG=rp`): Mesa turns it on for tiled GPUs (Qualcomm, ARM, Imagination, Apple's with its Mesa driver Honeykrisp) but not for MoltenVK, though Apple's GPUs are tiled too. It chooses each attachment's load and store from what the program did, so a pass does not read the image and the depth buffer into the tiles, or write them back, for nothing.
- An FPS button caps the next session's frame rate (60 or 30; by default the screen's highest): guest Vulkan presentation paces itself to it (`MD_DISPLAY_HZ`) and the screen refreshes at it, so a game that could draw more does not, and the GPU heats less.
- Every 10 s the log gives the Vulkan calls of each kind a second (submits, command buffers, render passes, barriers, draws, pipeline binds, push descriptors, clears, copies, blits) and what dynamic render passes loaded, cleared and stored, in megapixels a second (`md_vk_call_report`).

### Games
- Java and Minecraft run with Pinguin's own x86 root (`/opt/pinguin/x86root`, built by `tools/x86root/build-x86root.sh`): Debian trixie's glibc, X11 client libraries, ALSA and FreeType, 14 MB in the app with each package's copyright notice, checked against Java's and LWJGL's libraries when built. Minecraft no longer needs Steam installed (Steam's FEX-Emu and its Linux runtime came with Steam's first PC game). Steam's games keep the root made from Steam's runtime.

### App
- The bench runs on Pinguin's own world, the same on every device, instead of a copy of the player's newest one: `tools/bench-world/bench_world.py` has Mojang's 1.7.10 server make it from a fixed seed (20261202), with the area around the spawn, noon and no daylight cycle, clear weather, no mobs spawning, creative mode and commands, and the player standing at the spawn looking north; the app ships it (`/opt/pinguin/bench-world`) and copies it fresh for each run, so no setup is typed in the chat. The game runs at 1280x720 whatever the screen or the Render button, with frames not paced to the screen (the display drops those it cannot take at once, and MetalFX is off), so a 60 Hz iPad and a 120 Hz iPhone compare; the summary starts with the device (`hw.machine`).
- A Bench button plays Minecraft by itself for numbers that compare from one build or setting to the next (`ios/App/Bench.m`): Minecraft starts on a fresh copy of the bench world (the newest world the first time, kept in `mc1710/bench-template`) in its own game folder with fixed options, the bench clicks Singleplayer, the world and Play once the menu is up, waits 20 s in the world, types its setup in the chat (creative mode, noon, clear weather, no daylight cycle, no mobs spawning; the copy's `level.dat` allows commands), then plays three parts measured 30 s each: a walk (forward, jumping, turning a full circle every 15 s), a panorama for the GPU (on a glass block 40 above the ground, looking 25 degrees down, turning slowly) and new land for the CPU (flying straight at a sprint, so the game generates and builds terrain all the time). Keys and mouse motion go through the X server as the game controller's do. Per part: frames a second (median and range of 5 s windows), waits over 100 ms, GPU time per frame and busy share, heat, the game's CPU, FEX compiling, syscalls and the Vulkan calls a second, plus how long the menu and the world took to come. The summary goes to the log and to `Bench.log`, shown under the earlier ones.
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
