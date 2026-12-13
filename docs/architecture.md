# Pinguin architecture

Pinguin runs AArch64 Linux programs on Apple Silicon iOS devices, and on an AArch64 Linux test host, without a hypervisor or a full-system CPU emulator. Guest and host are both AArch64, so most guest instructions are copied into JIT memory and run as they are. Pinguin rewrites only the instructions that conflict with Darwin and iOS, and implements the Linux kernel interface in userspace.

## Running guest code

Guest code pages are mapped readable and writable in the host address space (`PROT_READ | PROT_WRITE`), never `PROT_EXEC`. Code always runs from a separate translation cache (`core/translate.c`, 256 MiB by default).

### Decoding

The translator decodes blocks of up to 128 instructions, ending a block at control flow, and `core/a64.c` sorts each instruction into one of 18 kinds (`core/a64.h`):

- Arithmetic, SIMD and FP, loads and stores, atomics and crypto instructions that don't touch `x18` or the PC are copied as they are (`A64_COPY`).
- `svc` (`A64_SVC`) saves the guest state and exits to the C dispatcher (`core/dispatch.c`), which sends it to the Linux syscall table (`core/syscall.c`), or to the hostcall bridge (`core/hostcall.c`) when `x8 == 0x4d44`. A hostcall stub's `svc` first tries `pinguin_fast_hostcall`, which makes calls marked fast without the exit (see [fast host calls](#fast-host-calls)).
- Reads and writes of the thread pointer (`A64_MRS_TPIDR`, `A64_MSR_TPIDR`) go to a field of the per-thread `pinguin_ctx`. Linux keeps TLS in `TPIDR_EL0`, and Darwin uses `TPIDR_EL0` and `TPIDRRO_EL0` for its own libpthread TSD.
- Reads of EL1 ID registers (`A64_MRS_ID`) are answered by `pinguin_host_idreg()` (`DCZID_EL0`, the feature registers and so on), so guest libraries don't fault on Darwin.
- `a64_uses_x18()` finds every instruction that names `x18`. Darwin reserves `x18` for the platform, and a value written there from userspace corrupts iOS state or is lost on a context switch. The translator picks a scratch register the instruction doesn't use, loads the guest's `x18` into it from `pinguin_ctx`, runs the rewritten instruction and stores `x18` back. The `x18_raw` option exists only to probe what the host does.
- PC-relative instructions (`A64_ADR`, `A64_ADRP`, `A64_LDR_LIT`) get the guest address they refer to as a constant, because translated code runs at a different address from the guest's text.
- Direct branches (`B`, `BL`, `B.cond`, `CBZ`/`CBNZ`, `TBZ`/`TBNZ`) end in an exit stub that patches itself on first use (`pinguin_chain()`) to branch straight to the target's translated block.
- Indirect branches (`BR`, `BLR`, `RET`) look the target up in assembly (`core/entry_darwin.S`, `core/entry_linux.S`), in a lock-free direct-mapped table of 2^20 slots (`pinguin_lookup_table`), and fall back to translating in C on a miss.
- Calls (`BL`, `BLR`) become a host `bl` over a landing: a block prologue followed by a chained branch to the return address. The table maps each return address to its landing (`landing_for`). A `RET` looks up through `pinguin_lookup_ret`, which enters the landing with a host `ret`, so the CPU's return predictor expects it.

### Self-modifying code and cache resets

The C dispatcher looks up a guest PC in a table of 2^21 slots. Each slot contains zero, a retirement marker or a one-based index into the records already kept in translation order for host PC lookups. A release store publishes the initialized record. Readers hold the cache lock or participate in the reset barrier, so the record stays valid even if another thread retires the block and reuses the slot. The assembly lookup tables are separate. Run `make build/linux/translation-index` to build a memory and lookup test with 315,000 blocks.

`core/codewatch.c` write-protects guest pages that have translated blocks. When the guest writes to one (a JIT compiler, or the dynamic linker applying relocations), the host fault handler catches the write, retires the page's blocks with `pinguin_cache_invalidate_page()`, makes the page writable again and retries the store.

When the translation cache is full, or its open-addressed block map is more than half full, `safepoint_reset()` sets an atomic barrier and asks every guest thread to leave translated code at its next block boundary check (`pinguin_request_all_exits`). Once `pinguin_in_guest` reaches 0 it clears the cache, and the threads carry on.

## Host backends

Platform code sits behind the small interface in `host/host.h`.

### Darwin and iOS

In `host/host_darwin.c`:

- JIT memory is mapped twice. `mmap` reserves it and `mach_vm_remap` makes a second view, so the translator writes through an `rw` view while the CPU runs from an `rx` view (W^X).
- On iOS 26 and later, Apple's Trusted Execution Monitor has to authorize executable pages. Under a debugger (`P_TRACED`), `prepare_jit_region()` runs `brk #0x69` with the `rx` address and size in `x0` and `x1`, and StikDebug catches it and authorizes the pages. Its page writes carry only 36 address bits, so the region is placed below 64 GiB. `code_runs()` then runs a two-instruction stub in the region on a thread with its own exception port. If the kernel refuses it, the debugger is asked once more while it is still attached; otherwise the reservation fails with `code memory not executable: the debugger did not authorise it`.
- Assembly finds `pinguin_ctx` without a function call. A `pthread_key_t` is created once, and its slot is read straight from Darwin's TSD array through `TPIDRRO_EL0` (`pinguin_host_ctx_offset = key * sizeof(void *)`).
- Per-thread Mach exception ports catch memory faults in guest code. When `pinguin_fault_from_host()` resolves one (a write to watched code, or copy-on-write), the instruction is retried. For any other fault the handler sends the host thread to an exit trampoline without touching the guest's stack pointer, so a guest that crashes with a misaligned `sp` doesn't cause a double fault.

### Linux test host

`host/host_linux.c` uses `mmap` and POSIX `SIGSEGV`/`SIGBUS` handlers on an alternate signal stack, and reads `pinguin_ctx` through `TPIDR_EL0`. With `PINGUIN_NATIVE_PAGE_SIZE=16384`, a machine with 4 KiB pages runs the same 16 KiB host page code as iOS.

## Loading programs

`core/loader.c` loads static, static-PIE and dynamically linked (`PT_INTERP`) AArch64 binaries, and fills in `AT_PHDR`, `AT_ENTRY`, `AT_PAGESZ`, `AT_HWCAP`, `AT_RANDOM` and the initial stack.

### 4 KiB guest pages on 16 KiB host pages

iOS uses 16 KiB pages, while AArch64 Linux binaries and glibc often map segments and `mmap` regions on 4 KiB boundaries. Pinguin tracks guest memory areas (`struct pinguin_mapping`, managed in `core/sys_mm.c`) at 4 KiB granularity, and the host pages under them at `pinguin_host_page_size()`.

### Addresses below 4 GiB

iOS reserves the low 4 GiB of every app's address space (`__PAGEZERO`). Position-independent ARM64 executables (`ET_DYN`) load above it as they are. When a guest or FEX asks for an address below 4 GiB (`MAP_FIXED`, `MAP_32BIT`, a non-fixed hint below 4 GiB, or op 5 of `0x4d46`), Pinguin reserves a 4 GiB-aligned backing region (`p->low_base`) and translates guest pointers in `[64 KiB, 4 GiB)` in syscalls, signals, futexes, FEX's JIT code and FEX's host thunks. The region's first 64 KiB stay `PROT_NONE`, so null pointers still fault. Non-PIE x86-64 programs, Mono's JIT, 32-bit `i386` programs and the PE images that Wine and Proton load all need these addresses.

For an i386 mapping without a fixed address, FEX tries successive addresses with `MAP_FIXED_NOREPLACE`. Inside the low aperture a shared file needs an address congruent with its offset modulo the host page size. Its edge pages also need to be free of other mappings. Pinguin returns `EEXIST` for an unsuitable slot so FEX can try the next guest page. This preserves updates through read-only views and keeps private mappings out of the padding of live shared file pages. Explicit `MAP_FIXED` requests keep their existing rules.

### x86 programs and Steam's launchers

`pinguin_native_set_x86_interp()` catches `execve` of `EM_X86_64` and `EM_386` binaries, as `binfmt_misc` does on Linux, and runs them through `steam/x86-exec`. Pinguin has no user or mount namespaces, so `pinguin_native_add_exec_redirect()` sends Steam's container wrappers (`FEX-Emu/fex-compat-tool`, `SteamLinuxRuntime_*/_v2-entry-point`, `scout-on-soldier-entry-point-v2`, `pressure-vessel-wrap`) through `steam/compat-exec` instead.

For a `*.x86_64` executable with both `lib64/libFNA3D.so.0` and `lib64/libSDL3.so.0` beside it, the launcher sets `SDL3_DYNAMIC_API` to the bundled `sdl-upload.so` if the variable is unset. An explicit empty value disables the adapter. The game still loads its own SDL. The adapter asks that library to initialize its own table and checks the table size, required exports and SDL version (3.4.11 or 3.4.12) before changing any entries.

With a window claimed, the SDL Vulkan backend can keep references to submitted transfer buffers until presentation or a fence wait. FNA3D cycles a 16 MiB buffer several times per copy pass. During long loads without presentation those cycles keep allocating storage. For each texture upload starting at offset zero the adapter counts the capacity of an upload buffer of at least 16 MiB. This estimates staging space, not texture size. At 64 MiB or more in one ordinary submission, it requests a fence and waits for that batch. The caller retains control of submissions that already request a fence. The wait can add loading time. It cannot reclaim textures still in use or split a large upload before the caller submits it.

SDL also submits a layout transition when it creates a Vulkan texture. That reference can cause a request to cycle storage on the first upload to allocate a second image. The adapter remembers at most one newly created 2D sampler-only RGBA8 or BGRA8 UNORM texture with one level, one layer, one sample and no properties. It clears the cycle flag only for a complete first upload to that texture. Uploads, copies, downloads, blits, sampler bindings, texture releases and device destruction discard the candidate before forwarding the call. Later writes keep the caller's cycling policy.

To reproduce, build `selftest/sdl_upload.c` with public SDL 3.4 headers and run with a Vulkan-capable X server. Pass the library path as the first argument to test direct loading, or omit it to use the executable's RPATH. Set `SDL3_DYNAMIC_API` to the adapter from `4074800e` and then to the new adapter to keep upload fences identical. The test requests cycling on each initial upload and checks every byte after submission. On the Linux host, `PINGUIN_TEST_VK_MEMORY=1` logs live allocations and buffer requirements at device idle. The Vulkan report counts buffers with only source, only destination or both transfer flags separately from other uses. Both flags together reveal no direction of transfer.

## Processes, threads and signals

iOS doesn't let an app start child processes with `fork()` and `execve()`, so every Linux process lives inside the one host process (`core/procs.c`, `core/threads.c`, `core/signal.c`, `core/futex.c`).

Each Linux thread (`clone` or `clone3` with `CLONE_THREAD`) runs on a host `pthread` with its own `pinguin_ctx`, guest stack and signal mask. Futexes (`core/futex.c`) map onto the host's wait primitives: `__ulock_wait` on Darwin, `FUTEX_WAIT` on Linux.

On `fork`, Pinguin saves the parent's writable private mappings and freezes its threads. The child borrows the address space until it calls `execve` or exits. By default the snapshot copies populated pages at once. With `PINGUIN_NATIVE_LAZY_FORK=1`, larger mappings turn read-only and each page is saved on its first write (`pinguin_snapshot_fault`).

A child waiting for a reply before `exec` can give its parent a turn to answer. A blocking read, `recvmsg`, `poll`, `select` or `epoll` checks for the other end of a pipe or Unix socket in the parent's file table. The child retains the readers and exchanges private pages with the saved image, including pages first written since the fork. The exchange retires stale translations and flushes FEX's changed instructions. All the parent's threads run in the turn, those from before the fork (a GL driver's, say) and those started in it, and park again before the child switches the pages back. The turn lasts until a reader becomes ready or the forking thread blocks while no other thread can still run; a thread outside a wait, or in one for less than 20 ms, can. Busy threads keep the turn 100 ms at a time, then the child takes it and hands it back as soon as it waits for the parent again. A thread parked in a wait on another process, a sleep or a timed poll gets the turn back when the other process answers or the time comes. A thread inside a host call parks when the call returns, so the end of the turn waits for it. Shared mappings remain in place throughout.

The first turn requires an eager snapshot, a single child thread and no extra inherited pages opened by the child. Subsequent turns can park the child's other threads too. Mapping changes in a turn keep away from what the child holds (`core/sys_mm.c`). Host calls run in the turn: they read and write the parent's image, and the host memory they allocate is not part of it. A second child forked in a turn stops the parent's other threads until it execs or exits. `exec`, `exit`, `shmat`, `shmdt`, code memory given back, and protecting or replacing pages the child holds still wait until the child releases the address space; a thread other than the forking one leaves the turn there and waits.

A child blocked in a direct read gives the parent one turn per request. Before replying, the parent may need a server round trip, such as `XSync`. If the parent still holds the child's writer and polls a single tracked reader on a different Unix connection, it can keep its turn while a third running process holds the opposite end. The parent checks the child's readiness and pending signals on each wait slice and rechecks the writer at the usual two-second deadline. A server closing its connection also wakes the poll. A child waiting in a poll of its own keeps its previous scheduling and timeout rules.

After a reply, an untimed child poll can keep waiting while a running process holds an opposite endpoint. That process might never send anything. A packet arriving at the frozen parent's own socket does not by itself schedule another turn.

### Tracing Unix socket waits and X11 requests

Set `PINGUIN_NATIVE_IPC_TRACE=1` in the host before the first engine initialization. The first run logs `ipc trace: enabled`. The option is off by default. On Linux, also set `PINGUIN_NATIVE_PROFILE=1` to run the same ten-second thread reporter as the app.

- `ipc wait` samples up to four threads per process in each of four reports containing socket waits. For epoll, `fd` is the epoll descriptor and `watch` identifies an interest with its hexadecimal mask. A shared socket number with sides `/0` and `/1` identifies opposite ends even when the descriptor numbers differ. The reporter skips busy locks, stale interests and interests past the first 128. Long sets can be truncated. For a direct ppoll, `nfds` is the input count. Before switching guest memory the polling thread records up to eight Unix sockets among the first 128 entries. The reporter checks each file serial and skips reused descriptors.
- `ready` is the host poll result mask for a read and `queued` is FIONREAD in bytes, or -1 on failure. Packet sockets may report the next packet's length. `rx` and `tx` are cumulative bytes on the endpoint. The peer totals include the last reader or writer PID after `@`, zero if unobserved. These are independent samples. Compare successive reports. A frozen thread in `recvmsg` can be parked inside the fork exchange even with data queued.
- `ipc exec` recognizes four explicit Chromium roles without printing the command line. `ipc kill` reports up to eight positive-PID SIGKILL calls per sender, distinguishing absent and zombie targets from signal submissions.
- `ipc shared` reports up to 16 low-address `MAP_SHARED` file placements of at least 128 KiB per process using `MAP_FIXED_NOREPLACE`. It skips occupied slots and records the PID, thread, byte count, protection and final result. Matching sizes alone cannot establish that two mappings refer to the same file.
- `x11 rx` counts complete core requests received by the guest display server on the first eight local X0 connections per client. Up to 26 samples per connection name the destination XID, with dimensions for image transfers. Match it against `x11 listed` (up to 16 changes in window title order), or a child window's parent. Copies include pixmap destinations. The known-window count uses the last 16 creations on the same connection. Setup authentication, pixel payloads and unrelated request bodies are skipped. The parser supports little-endian requests including BIG-REQUESTS. Extension drawing and direct GPU presentation are outside its scope. A received request does not establish that it succeeded, reached the display or produced visible content.
- `x11 shutdown`, `x11 release` and `x11 io` identify the socket side and first shutdown, file release or terminal I/O result seen there. Another duplicate may remain open. The observer never reads the socket itself.

The order in `x11 listed` applies only to the array returned by `pinguin_native_x11_window_titles`. The iOS wrapper collects titles in a set and logs only new ones. When several windows are listed, the position of a `window:` line cannot identify its XID.

Run `python3 -m unittest discover -s tests -p test_ipc_trace.py` with the Linux guest root to check that two processes can exchange data while a packet waits on the frozen parent's socket. The test verifies that the parent still receives the packet after sampling and that the trace omits its contents.

### Signals

Guest signal handlers (`rt_sigaction`), masks (`rt_sigprocmask`), alternate stacks (`sigaltstack`) and return frames (`rt_sigreturn`) are handled in userspace. Pinguin checks for signals at block exits and around blocking syscalls. A hardware fault the guest can't recover from becomes a guest `SIGSEGV`, `SIGBUS`, `SIGILL` or `SIGTRAP`, logged with the faulting library and offset.

## Files, `/dev` and `/proc`

The file syscalls are in `core/sys_fs.c`. Guest paths resolve under `cfg.root` one component at a time, following symlinks and guarding against loops and `..` escapes (`pinguin_vfs_resolve` in `core/vfs.c`). Each process has its own descriptor table (`core/fdtable.c`) that tells apart host descriptors, in-process pipes (`core/pipe.c`), virtual `/proc` files, sockets, `epoll`, `eventfd`, `timerfd` and `memfd` objects.

`core/vfs.c` also serves `/dev` (`null`, `zero`, `urandom`, `random`, `tty`, `stdin`, `stdout`, `stderr`, `fd/*`) and `/proc` (`/proc/self/*`, `/proc/<pid>/{exe,cwd,fd,task,maps,stat,status,cmdline,environ,limits,mountinfo}`, `/proc/cpuinfo`, `/proc/meminfo`, `/proc/uptime`, `/proc/loadavg`, `/proc/mounts`, `/proc/filesystems`, `/proc/sys/kernel/*`) and `/sys/devices/system/cpu` (the online list and one `cpuN` with its topology per host core, which FEX counts). Opening `/proc/self/fd/N` reopens the host file with the access mode asked for, which Chromium's shared memory needs.

## Devices

`core/devices.c` serves two devices of Pinguin's own:

- `/dev/input/event0` is a virtual Xbox 360 controller that up to 16 readers can have open at once. It answers the evdev ioctls that SDL2, SDL3, Godot, Unity, Steam Input and Wine use, and the embedding app feeds it with `pinguin_native_set_gamepad()`.
- `/dev/snd/controlC0` and `/dev/snd/pcmC0D0p` make up a real-time ALSA sound card (`core/sound.c`). Up to 16 playback streams are resampled and mixed in software into the app's 48 kHz stereo sink (`pinguin_native_set_audio_sink()`). `/dev/pinguin-audio` takes raw PCM.

## Host calls

Guest code calls native host functions registered with `pinguin_native_set_hostcalls()`:

```asm
mov x16, #<index>
mov x8, #0x4d44
svc #0
```

`pinguin_hostcall_frame()` moves the arguments from the Linux AAPCS64 convention to Darwin's, which packs arguments narrower than 8 bytes tightly on the stack, or to Linux's 8-byte stack slots, and calls the target through `core/hostcall_darwin.S` or `core/hostcall_linux.S`.

### Fast host calls

Calls the host marks fast with `pinguin_native_set_fast_hostcalls()` skip the dispatcher. They have to be short, never block and never call back, like Vulkan command recording. The translator turns a stub's `mov x8, #0x4d44; svc #0` into a call to `pinguin_fast_hostcall` (`core/entry_*.S`), which checks the call's mark, switches to the host's stack (and on Linux to the host's thread pointer) and calls the function with the guest's argument registers as they are. Only calls whose arguments all travel in registers, none narrower than 32 bits, are made this way, since Linux and Darwin pass those alike. Any other call returns a refusal and the block exits as it does for any `svc`.

## OpenGL ES and EGL

`gl/gen.py` reads the Khronos EGL and GLES 2.0, 3.0, 3.1 and 3.2 headers and generates `gl/generated/gl_functions.h`, with the hostcall signatures of 945 EGL and GLES functions, and `gl/generated/gles_stubs.S` and `gl/generated/egl_stubs.S`, the guest's `libGLESv2.so.2` and `libEGL.so.1`, whose entry points trap into hostcalls.

`gl/guest_egl.c` maps guest X11 window surfaces to host pbuffers and copies each frame back to the window with `XPutImage` on `eglSwapBuffers`. `gl/host_gl.c` resolves the functions in the host's EGL and GLES: ANGLE on Metal on iOS, Mesa on the Linux test host.

## Vulkan

Vulkan is forwarded the same way (`vk/`). `vk/gen.py` reads `vulkan_core.h` and generates the entry points of a guest `libvulkan.so.1` that acts as both the loader and the driver. `vk/host_vk.c` resolves them in the host's Vulkan: KosmicKrisp on Metal 4 on iOS, built with the patches in `tools/kosmickrisp/patches/`, or the Linux loader with lavapipe on the Linux test host.

Structures, handles and mapped memory pass through unchanged, since guest pointers are host pointers. Allocation callbacks are dropped (`vk/guest_vulkan.c`). `VK_EXT_debug_report` and `VK_EXT_debug_utils` belong to the guest library (`vk/guest_debug.c`), as a Linux loader provides them; callbacks are accepted and never called. `pinguin_vk_host_table()` returns one table with both the GLES and the Vulkan hostcalls.

`vkGetDeviceProcAddr` asks the host what the device has, and doesn't hand out functions of extensions the device didn't enable, since a Linux loader's entry point for one of those jumps to nothing. A Linux loader also exports only some functions, so the host table takes the others from `vkGetInstanceProcAddr` once an instance exists.

### Window system

`vk/guest_wsi.c` implements `VK_KHR_surface`, `VK_KHR_xcb_surface`, `VK_KHR_xlib_surface` and `VK_KHR_swapchain` in the guest library. Swapchains offer both `VK_FORMAT_B8G8R8A8_UNORM` and `VK_FORMAT_B8G8R8A8_SRGB` and handle window resizes (`VK_ERROR_OUT_OF_DATE_KHR`). Presenting through X11 copies each image into host-visible memory and sends it to the window with `xcb_put_image`. The guest library serialises queue submissions, because acquiring an image submits to the queue and a program may acquire on one thread while another submits (zink does).

### Presenting straight to the screen

A swapchain whose window fills the X screen skips the X server. Once the queue is past the present's semaphores, `hostcall_vk_present` hands the image to the host, which takes its Metal texture from KosmicKrisp (`vkGetMemoryMetalHandleEXT`) and passes it to the app's presenter (`pinguin_native_set_presenter`). On iOS the presenter is `Screen` (`ios/Engine/Screen.m`): the GPU copies the texture into its `CAMetalLayer` drawable, and the call returns once the copy is done, so the guest may draw into the image again. An sRGB swapchain texture is read through a `BGRA8Unorm` view of itself, so it takes the same path. Without a presenter (`pinguin-linux`), or for a texture the presenter can't take, the swapchain puts its frames into the X window. Presentation is paced to the screen's refresh rate (`PINGUIN_DISPLAY_HZ`, up to 120 Hz with ProMotion), with optional FSR 1.0 or MetalFX spatial scaling and frame generation.

## Desktop OpenGL

Guest Mesa draws desktop OpenGL on the Vulkan above with its zink driver, so it isn't forwarded call by call like GLES. It runs with `MESA_LOADER_DRIVER_OVERRIDE=zink`, `GALLIUM_DRIVER=zink`, and `LIBGL_KOPPER_DRI2=1` because the X server has no DRI3, and zink presents through the window system above. With `VK_EXT_transform_feedback` implemented in KosmicKrisp, zink reports OpenGL 3.3 Core on Apple9 GPUs (iPhone 16 Pro) and 4.6 Core on Apple11 and later.

## Graphics for x86 programs

64-bit (`x86-64`) and 32-bit (`i386`) programs reach the same Mesa and Vulkan libraries through FEX's thunks (`HostThunks`, `HostThunks_32`, `GuestThunks`, `GuestThunks_32`), which `tools/fex/build-fex.sh` builds with pointer translation below 4 GiB. x86 programs that don't come from Steam (Java, Minecraft) load their libraries from Pinguin's own x86 root (`/opt/pinguin/x86root`, made from Debian's packages by `tools/x86root`). Steam games use the root assembled from Steam Linux Runtime 4 once `appmanifest_4183110.acf` says it is fully installed, with the libraries of Pinguin's root it lacks added, and Pinguin's root until then. The OpenGL thunk answers for `libGL.so.1` and for GLVND's `libGLX.so.0` and `libOpenGL.so.0`, and the Vulkan thunk for `libvulkan.so.1`, whatever the root has under those names.

## Running FEX's code natively

x86-64 programs run under FEX, an AArch64 Linux program that compiles x86 code into AArch64 code at run time. Translating FEX's output again would send every indirect branch and return through `pinguin_lookup`, so with `PINGUIN_NATIVE_FEX_JIT=native` the CPU runs it directly (`core/jitpool.c`). Pinguin's FEX ([github.com/raph559/FEX](https://github.com/raph559/FEX), branch `pinguin`) asks for its code memory through a private system call, `0x4d46` (`FEXCore/Utils/JITMemory.h` in the fork):

| Op | Meaning |
| --- | --- |
| 0 | The mode, and the distance from where code runs to where it is written (iOS: a second view; Linux: 0) |
| 1 | Code memory of a given size: its address, where the code runs |
| 2 | Gives memory back |
| 3 | A thunk through which FEX's code calls one of FEX's functions, which Pinguin still translates |
| 4 | Registers FEX's compiler counters for the periodic report |
| 5 | Queries or lazily reserves the process's 4 GiB-aligned backing region for addresses below 4 GiB (`p->low_base`) |

The memory is the end of the translator's region (`pinguin_cache_init`), because iOS's debugger authorises one region per launch.

Translated code enters FEX's code through pinguin_lookup's table, which maps a place in FEX's code to itself, but only a place right after a `bl` or `blr`: a return lands there, and x16/x17 hold nothing across it. Every other entry comes from the dispatch loop and is exact. `pinguin_native_resume` loads every register from the context (on Darwin through an exception at a trap load), because FEX keeps x86 registers in x16/x17. A guest `br` or `blr` looks up through `pinguin_lookup_br`, which goes back to the loop instead of jumping into FEX's code.

FEX's code calls out through thunks (op 3), which enter `pinguin_lookup` like an indirect branch of translated code. Any other jump out of FEX's code faults on fetch, since its targets are never executable on the host, and leaves with every register saved.

A fault in FEX's code leaves through the fault handlers with the raw pc, so the guest's handler sees exactly the state FEX's code had. A thread asked to leave guest code while it is in FEX's code is moved out by a kicker thread.

`fork` saves and restores FEX's code memory with the rest of the parent's memory, and cleans the instruction cache over what it puts back. Memory handed out again is cleaned too: Linux does that for new executable memory, and FEX relies on it.

When FEX's buffer fills, it starts a new one and sends every thread out of the older ones, which go back to Pinguin once no thread holds them (a thread asleep in a system call still does). With no room left, FEX takes a smaller buffer, then memory of its own, which Pinguin translates. `PINGUIN_NATIVE_JIT_DUAL=1` gives the Linux test host iOS's two views of JIT memory, and `tests/test_native_jit.py` with `tests/guest/nativejit.c` checks the contract.
